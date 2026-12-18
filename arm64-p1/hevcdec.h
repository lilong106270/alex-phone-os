/* hevcdec.h - HEVC/H.265 video decoder, VIDEO-S6/S7.
 *
 * Written from ISO/IEC 23008-2.  Scope, stated:
 * Main / Main 10 / Main Still / RExt profiles,
 * 8/10/12-bit 4:2:0 / 4:2:2 / 4:4:4 (no separate
 * colour plane, no monochrome), frame pictures only,
 * I/P/B slices, CTU 16..64, quadtree CU/TU, intra
 * 35 modes + chroma DM, inter partitions incl. AMP,
 * merge / AMVP / temporal MVP, weighted prediction,
 * scaling lists, transform skip, tiles, WPP
 * (entropy coding sync), multiple slice segments,
 * deblocking filter and SAO.  HDR10 metadata
 * (VUI BT.2020/PQ + mastering-display / content-
 * light-level / alternative-transfer SEI) is
 * parsed and PQ frames are tone-mapped to SDR
 * RGB565 on output (stated approximation, see
 * hevcdec_output).  Refused explicitly (never
 * misdecoded): monochrome, separate colour plane,
 * bit depth over 12, PCM mode, range-extension
 * tools when enabled (cross-component prediction,
 * RDPCM, persistent Rice, transform-skip rotation/
 * context, extended precision, high-precision
 * offsets, CABAC bypass alignment, chroma QP
 * offset list); disabled RExt flags are accepted.
 * Dependent slice segments are supported by
 * state inheritance.
 *
 * Normative constant tables (CABAC context init,
 * diagonal scans, integer transform, deblock
 * beta/tc, default scaling lists, intra angles) live
 * in hevctab.h, mechanically extracted from deb-src
 * packages by state/video-s6/gen-hevc-tables.py -
 * constants only, no decoder code taken (the
 * MEDIA-S1 / VIDEO-S2 precedent).
 *
 * Integer-only, no malloc, no libc: all state lives
 * in struct hevcdec (DPB included), allocated
 * statically by the caller.  Include exactly once.
 *
 * Input is one access unit (one MP4 sample) of
 * length-prefixed NAL units (length_size 1/2/4), or
 * Annex B when length_size is 0.  Output is one
 * RGB565 frame in presentation order per call when
 * the reorder buffer releases one.  Call with len 0
 * to drain.  Errors: -1 malformed, -2 unsupported
 * (profile/format), -4 dimensions over cap.
 */
#ifndef HEVCDEC_H
#define HEVCDEC_H

#include "hevctab.h"
#ifdef HEVC_DEBUG
#include <stdio.h>
#define HEVC_FAIL1 do { fprintf(stderr, \
    "fail %s:%d\n", __FILE__, __LINE__); \
    return -1; } while (0)
#else
#define HEVC_FAIL1 return -1
#endif

#define HEVCDEC_MAXW 640
#define HEVCDEC_MAXH 480
#define HEVC_MINPU 4
#define HEVC_GW (HEVCDEC_MAXW / 4)   /* 4x4 grid w */
#define HEVC_GH (HEVCDEC_MAXH / 4)
#define HEVC_MAXCTU_W (HEVCDEC_MAXW / 16)
#define HEVC_MAXCTU_H (HEVCDEC_MAXH / 16)
#define HEVC_DPB 10          /* stored pictures */
#define HEVC_MAXREF 15
#define HEVC_RBSP_CAP (512 * 1024)
#define HEVC_MAX_SPS 4
#define HEVC_MAX_PPS 8
#define HEVC_MAX_RPS 64

typedef unsigned char hevc_u8;
typedef unsigned short hevc_u16;
typedef unsigned int hevc_u32;

typedef unsigned long long hevc_u64;
typedef short hevc_i16;
typedef signed char hevc_i8;

static int hevc_clip3(int lo, int hi, int v)
{
    return v < lo ? lo : v > hi ? hi : v;
}
static int hevc_abs(int v) { return v < 0 ? -v : v; }
static int hevc_min(int a, int b) { return a < b ? a : b; }
static int hevc_max(int a, int b) { return a > b ? a : b; }
static int hevc_log2(int v)
{
    int n = 0;
    while ((1 << (n + 1)) <= v)
        n++;
    return n;
}

/* ---------- bit reader over one RBSP ---------- */
struct hevc_br {
    const hevc_u8 *p;
    const hevc_u8 *end;
    hevc_u32 cache;
    int bits;
    int over;
    long total;     /* bits consumed */
};
static void hevc_br_init(struct hevc_br *b,
                         const hevc_u8 *p, int len)
{
    b->p = p;
    b->end = p + len;
    b->cache = 0;
    b->bits = 0;
    b->over = 0;
    b->total = 0;
}
static int hevc_br_bit(struct hevc_br *b)
{
    if (b->bits == 0) {
        if (b->p >= b->end) {
            b->over = 1;
            return 0;
        }
        b->cache = *b->p++;
        b->bits = 8;
    }
    b->bits--;
    b->total++;
    return (int)((b->cache >> b->bits) & 1);
}
static hevc_u32 hevc_br_bits(struct hevc_br *b, int n)
{
    hevc_u32 v = 0;
    while (n-- > 0)
        v = (v << 1) | (hevc_u32)hevc_br_bit(b);
    return v;
}
static int hevc_br_ue(struct hevc_br *b)
{
    int zeros = 0;
    while (zeros < 31 && hevc_br_bit(b) == 0)
        zeros++;
    if (zeros >= 31) {
        b->over = 1;
        return 0;
    }
    if (zeros == 0)
        return 0;
    return (1 << zeros) - 1 +
           (int)hevc_br_bits(b, zeros);
}
static int hevc_br_se(struct hevc_br *b)
{
    int v = hevc_br_ue(b);
    return (v & 1) ? (v + 1) / 2 : -(v / 2);
}
static void hevc_br_align(struct hevc_br *b)
{
    /* byte_alignment(): alignment_bit_equal_to_one
       then zeros to byte boundary */
    (void)hevc_br_bit(b);
    while (b->bits != 0)
        (void)hevc_br_bit(b);
}

/* ---------- CABAC ---------- */
struct hevc_cabac {
    const hevc_u8 *p;
    const hevc_u8 *end;
    hevc_u32 range;
    hevc_u32 offset;
    int over;
    unsigned char state[HEVC_NCTX]; /* pStateIdx */
    unsigned char mps[HEVC_NCTX];
    hevc_u32 bitbuf;
    int bitcnt;
};
static int hevc_cabac_nextbit(struct hevc_cabac *c)
{
    if (c->bitcnt == 0) {
        if (c->p >= c->end) {
            c->over = 1;
            return 0;
        }
        c->bitbuf = *c->p++;
        c->bitcnt = 8;
    }
    c->bitcnt--;
    return (int)((c->bitbuf >> c->bitcnt) & 1);
}
/* init_type: 0 = I slice, 1 = P/B with
   cabac_init_flag 0, 2 = P/B with flag 1 (the
   init_values table order). */
static void hevc_cabac_init_ctx(struct hevc_cabac *c,
                                int init_type, int qp)
{
    int i;
    qp = hevc_clip3(0, 51, qp);
    for (i = 0; i < HEVC_NCTX; i++) {
        int iv = hevc_cabac_init[init_type * HEVC_NCTX + i];
        int m = ((iv >> 4) * 5) - 45;
        int n = ((iv & 15) << 3) - 16;
        int pre = hevc_clip3(1, 126,
                             ((m * qp) >> 4) + n);
        if (pre <= 63) {
            c->state[i] = (unsigned char)(63 - pre);
            c->mps[i] = 0;
        } else {
            c->state[i] = (unsigned char)(pre - 64);
            c->mps[i] = 1;
        }
    }
}
static void hevc_cabac_start(struct hevc_cabac *c,
                             const hevc_u8 *p, int len)
{
    int i;
    c->p = p;
    c->end = p + len;
    c->range = 510;
    c->offset = 0;
    c->over = 0;
    c->bitbuf = 0;
    c->bitcnt = 0;
    for (i = 0; i < 9; i++)
        c->offset = (c->offset << 1) |
                    (hevc_u32)hevc_cabac_nextbit(c);
}
static void hevc_cabac_renorm(struct hevc_cabac *c)
{
    while (c->range < 256) {
        c->range <<= 1;
        c->offset = ((c->offset << 1) |
                     (hevc_u32)hevc_cabac_nextbit(c)) &
                    0x1FF;
    }
}
static int hevc_cabac_bin(struct hevc_cabac *c, int ctx)
{
#ifdef HEVC_DEBUG
    static int bin_no;
    int dbg_ctx = ctx;
    unsigned dbg_range = c->range, dbg_off = c->offset;
#endif
    int pstate = c->state[ctx];
    int mps = c->mps[ctx];
    int qidx = (int)(c->range >> 6) - 4;
    int range_lps, bin;
    if (qidx < 0)
        qidx = 0;
    if (qidx > 3)
        qidx = 3;
    range_lps =
        hevc_cabac_range_lps[pstate * 4 + qidx];
    c->range -= (hevc_u32)range_lps;
    if (c->offset >= c->range) {
        bin = !mps;
        c->offset -= c->range;
        c->range = (hevc_u32)range_lps;
        if (pstate == 0)
            c->mps[ctx] = (unsigned char)!mps;
        c->state[ctx] = hevc_cabac_trans_lps[pstate];
    } else {
        bin = mps;
        c->state[ctx] = hevc_cabac_trans_mps[pstate];
    }
    hevc_cabac_renorm(c);
#ifdef HEVC_DEBUG
    if (bin_no < 2000000)
        fprintf(stderr, "bin %d ctx %d = %d "
                "(range %u off %u)\n", bin_no, dbg_ctx,
                bin, dbg_range, dbg_off);
    bin_no++;
#endif
    return bin;
}
static int hevc_cabac_bypass(struct hevc_cabac *c)
{
    int bin;
    c->offset = (c->offset << 1) |
                (hevc_u32)hevc_cabac_nextbit(c);
    if (c->offset >= c->range) {
        bin = 1;
        c->offset -= c->range;
    } else {
        bin = 0;
    }
#ifdef HEVC_DEBUG
    fprintf(stderr, "  bypass %d range %u\n", bin,
            c->range);
#endif
    return bin;
}
static int hevc_cabac_bypass_bits(struct hevc_cabac *c,
                                  int n)
{
    int v = 0;
    while (n-- > 0)
        v = (v << 1) | hevc_cabac_bypass(c);
    return v;
}
/* terminate bin: returns 1 at end of slice */
static int hevc_cabac_terminate(struct hevc_cabac *c)
{
    c->range -= 2;
    if (c->offset >= c->range) {
        return 1;
    }
    hevc_cabac_renorm(c);
    return 0;
}

/* ---------- parameter sets ---------- */
struct hevc_rps {
    int num_negative;
    int num_positive;
    int delta_poc[32]; /* S0 then S1, spec order */
    unsigned char used[32];
};
struct hevc_scaling {
    unsigned char list[4][6][64];
    unsigned char dc[2][6]; /* 16x16, 32x32 */
};
struct hevc_sps {
    int valid, id, vps_id;
    int max_sub_layers;
    int profile_idc, level_idc;
    int chroma_format;
    int separate_colour;
    int bit_depth_luma, bit_depth_chroma;
    int intra_smoothing_disabled;
    /* VUI colour description (defaults: unspecified) */
    int vui_full_range;
    int colour_primaries, transfer_char, matrix_coeffs;
    int width, height;
    int conf_left, conf_right, conf_top, conf_bottom;
    int log2_max_poc_lsb;
    int max_dpb, max_reorder;
    int log2_min_cb, log2_ctb;
    int log2_min_tb, log2_max_tb;
    int max_tu_depth_inter, max_tu_depth_intra;
    int scaling_list_enabled;
    int amp_enabled;
    int sao_enabled;
    int pcm_enabled;
    int pcm_log2_min, pcm_log2_max;
    int num_short_rps;
    struct hevc_rps rps[HEVC_MAX_RPS];
    int long_term_present;
    int num_long_term_sps;
    int lt_poc_lsb[32];
    unsigned char lt_used[32];
    int temporal_mvp;
    int strong_intra_smoothing;
    struct hevc_scaling scaling;
};
struct hevc_pps {
    int valid, id, sps_id;
    int dependent_slice;
    int output_flag_present;
    int num_extra_slice_header_bits;
    int sign_data_hiding;
    int cabac_init_present;
    int num_ref_l0_default, num_ref_l1_default;
    int init_qp;
    int constrained_intra;
    int transform_skip;
    int cu_qp_delta;
    int diff_cu_qp_delta_depth;
    int cb_qp_offset, cr_qp_offset;
    int slice_chroma_qp_offsets_present;
    int weighted_pred, weighted_bipred;
    int transquant_bypass;
    int tiles_enabled, entropy_sync;
    int num_tile_cols, num_tile_rows;
    int tile_col_width[32];  /* in CTU, explicit */
    int tile_row_height[32];
    int uniform_spacing;
    int loop_filter_across_tiles;
    int loop_filter_across_slices;
    int deblock_control_present;
    int deblock_override_enabled;
    int deblock_disabled;
    int beta_offset_div2, tc_offset_div2;
    int scaling_list_data_present;
    struct hevc_scaling scaling;
    int lists_modification_present;
    int log2_max_tskip;      /* PPS range ext, def 2 */
    int sao_scale_luma, sao_scale_chroma;
    int log2_parallel_merge_level;
    int slice_header_extension_present;
};

/* one DPB picture */
struct hevc_frame {
    /* sample planes, stride HEVCDEC_MAXW for all
       components (chroma coded size is
       pic_w/SubWidthC x pic_h/SubHeightC) */
    hevc_u16 y[HEVCDEC_MAXW * HEVCDEC_MAXH];
    hevc_u16 u[HEVCDEC_MAXW * HEVCDEC_MAXH];
    hevc_u16 v[HEVCDEC_MAXW * HEVCDEC_MAXH];
    int bit_depth, chroma_format;
    int full_range, primaries, transfer, matrix;
    int mastering_max;  /* 0.0001 cd/m2, 0 = absent */
    int max_cll, max_fall, alt_transfer;
    int poc;
    int pts_ms;
    int w, h;          /* display size */
    int used;          /* slot occupied */
    int ref;           /* used for reference */
    int long_term;
    int output_needed;
    int output_done;
    /* motion field at 4x4 for temporal MVP */
    hevc_i16 mv[2][HEVC_GW * HEVC_GH][2];
    hevc_i8 ref_idx[2][HEVC_GW * HEVC_GH];
    hevc_i16 ref_poc[2][HEVC_GW * HEVC_GH];
    unsigned char inter[HEVC_GW * HEVC_GH];
};

/* ---------- decoder ---------- */
#define HEVC_SLICE_B 0
#define HEVC_SLICE_P 1
#define HEVC_SLICE_I 2

struct hevc_slice {
    int type;
    int pps_id;
    int segment_address;
    int dependent;
    int poc;
    int poc_lsb;
    int temporal_id;
    int nal_type;
    int no_output_of_prior_pics;
    int sao_luma, sao_chroma;
    int num_ref_l0, num_ref_l1;
    int ref_list[2][HEVC_MAXREF]; /* DPB indices */
    int ref_poc[2][HEVC_MAXREF];
    int num_refs_total; /* RPS entries (neg+pos+lt) */
    int mvd_l1_zero;
    int slice_temporal_mvp;
    int cabac_init_flag;
    int collocated_from_l0;
    int collocated_ref_idx;
    int five_minus_max_num_merge_cand;
    int slice_qp;
    int cb_qp_offset, cr_qp_offset;
    int deblock_disabled;
    int beta_offset_div2, tc_offset_div2;
    int loop_filter_across_slices;
    /* weighted prediction */
    int luma_log2_weight_denom;
    int chroma_log2_weight_denom;
    int luma_weight[2][HEVC_MAXREF];
    int luma_offset[2][HEVC_MAXREF];
    int chroma_weight[2][HEVC_MAXREF][2];
    int chroma_offset[2][HEVC_MAXREF][2];
    struct hevc_rps rps;
    int num_lt;
    int lt_poc[32];
    unsigned char lt_used[32];
    int mod_l0_flag, mod_l1_flag;
    int mod_l0[HEVC_MAXREF], mod_l1[HEVC_MAXREF];
    int num_entry_points;
    int entry_offset[256]; /* byte offsets in RBSP */
    int header_bits;       /* slice header length */
};

struct hevcdec {
    struct hevc_sps sps[HEVC_MAX_SPS];
    struct hevc_pps pps[HEVC_MAX_PPS];
    int vps_profile;
    struct hevc_frame frames[HEVC_DPB];
    int cur;               /* DPB index decoding */
    int last_out_slot;
    int last_out_poc;
    /* POC tracking */
    int prev_poc_lsb, prev_poc_msb;
    int have_prev_poc;
    int prev_tid0_poc;
    /* current picture / slice */
    const struct hevc_sps *sps_cur;
    const struct hevc_pps *pps_cur;
    struct hevc_slice slice;
    int pic_started;
    int pic_poc;
    int pic_pts;
    int pic_w, pic_h;      /* coded */
    int out_w, out_h;      /* display */
    int ctb_size, ctb_w, ctb_h, num_ctu;
    int min_cb, log2_min_cb;
    int tile_col_bd[33], tile_row_bd[33];
    int num_tile_cols, num_tile_rows;
    int ctb_tile[HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    int ctb_slice[HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    signed char ctb_deblock_off[HEVC_MAXCTU_W *
                                HEVC_MAXCTU_H];
    signed char ctb_beta_off[HEVC_MAXCTU_W *
                             HEVC_MAXCTU_H];
    signed char ctb_tc_off[HEVC_MAXCTU_W *
                           HEVC_MAXCTU_H];
    signed char ctb_lf_slices[HEVC_MAXCTU_W *
                              HEVC_MAXCTU_H];
    signed char ctb_sao_luma[HEVC_MAXCTU_W *
                             HEVC_MAXCTU_H];
    signed char ctb_sao_chroma[HEVC_MAXCTU_W *
                               HEVC_MAXCTU_H];
    int ctb_rs_to_ts[HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    int ctb_ts_to_rs[HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    /* SAO params per CTU */
    hevc_i8 sao_type[2][HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    hevc_i16 sao_offset[3][HEVC_MAXCTU_W * HEVC_MAXCTU_H][4];
    hevc_i8 sao_eo[2][HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    hevc_i8 sao_band[3][HEVC_MAXCTU_W * HEVC_MAXCTU_H];
    /* per-4x4 block info for current picture */
    hevc_i8 blk_pred[HEVC_GW * HEVC_GH]; /*0 I,1 inter*/
    hevc_i8 blk_intra[HEVC_GW * HEVC_GH];
    hevc_i8 blk_qp[HEVC_GW * HEVC_GH];
    hevc_i8 blk_depth[HEVC_GW * HEVC_GH]; /* CU depth */
    hevc_i16 blk_mv[2][HEVC_GW * HEVC_GH][2];
    hevc_i8 blk_ref[2][HEVC_GW * HEVC_GH];
    hevc_i16 blk_ref_poc[2][HEVC_GW * HEVC_GH];
    hevc_i16 blk_pu_x[HEVC_GW * HEVC_GH];
    hevc_i16 blk_pu_y[HEVC_GW * HEVC_GH];
    hevc_i8 blk_pu_w[HEVC_GW * HEVC_GH]; /* in 4x4 */
    hevc_i8 blk_pu_h[HEVC_GW * HEVC_GH];
    unsigned char blk_flags[HEVC_GW * HEVC_GH];
    unsigned char blk_decoded[HEVC_GW * HEVC_GH];
    hevc_i8 blk_intra_mode[HEVC_GW * HEVC_GH];
    hevc_i8 blk_chroma_mode[HEVC_GW * HEVC_GH];
    hevc_i16 blk_x[HEVC_GW * HEVC_GH]; /* CU rect */
    hevc_i16 blk_y[HEVC_GW * HEVC_GH];
    unsigned char blk_w[HEVC_GW * HEVC_GH];
    unsigned char blk_h[HEVC_GW * HEVC_GH];
    int cu_x, cu_y, cu_log2; /* CU being decoded */
    int cu_merge_flag;
    int slice_id;            /* current segment id */
#define HEVC_BF_CBF 1
#define HEVC_BF_PCM 2
#define HEVC_BF_TRANSQUANT 4
#define HEVC_BF_TU_LEFT 8
#define HEVC_BF_TU_TOP 16
#define HEVC_BF_SKIP 32
#define HEVC_BLK_CBF HEVC_BF_CBF
#define HEVC_BLK_PCM HEVC_BF_PCM
#define HEVC_BLK_TRANSQUANT HEVC_BF_TRANSQUANT
#define HEVC_BLK_TU_LEFT HEVC_BF_TU_LEFT
#define HEVC_BLK_TU_TOP HEVC_BF_TU_TOP
#define HEVC_BLK_SKIP HEVC_BF_SKIP
    /* CABAC */
    struct hevc_cabac cabac;
    unsigned char cabac_saved_state[HEVC_NCTX];
    unsigned char cabac_saved_mps[HEVC_NCTX];
    int cabac_saved_valid;
    /* CU decode state */
    int cu_qp;
    int cu_qp_delta;
    int is_cu_qp_delta_coded;
    int cu_transquant_bypass;
    int last_qp;         /* QP of last QG */
    int qp_y;            /* current TU QP */
    int err;
    /* RBSP scratch */
    hevc_u8 rbsp[HEVC_RBSP_CAP];
    int ep_pos[8192]; /* RBSP index of each removed
                         emulation-prevention byte */
    int ep_count;
    /* residual scratch */
    int coeff[1024];
    int coeff_tmp[1024];
    int residual_tmp[1024];
    const struct hevc_scaling *scaling_cur;
    int cur_intra;
    int last_gt1_flag;
    int cu_intra_mode_c;
    int cu_chroma_mode_raw;
    int qp_prev_reset;
    int qp_prev_qg;
    int qp_qg_x, qp_qg_y;
    int qp_qg_valid;
    hevc_i16 residual[1024];
    hevc_i16 pred_tmp[64 * 64];
    hevc_u16 sao_snap[HEVCDEC_MAXW * HEVCDEC_MAXH];
    /* HDR SEI pending for next picture */
    int sei_mastering_max, sei_mastering_min;
    int sei_max_cll, sei_max_fall, sei_alt_transfer;
};

/* ---------- format helpers ---------- */
static int hevc_sub_w(const struct hevcdec *d)
{
    return d->sps_cur->chroma_format == 3 ? 1 : 2;
}
static int hevc_sub_h(const struct hevcdec *d)
{
    return d->sps_cur->chroma_format == 1 ? 2 : 1;
}
static int hevc_bd(const struct hevcdec *d, int cidx)
{
    return cidx ? d->sps_cur->bit_depth_chroma
                : d->sps_cur->bit_depth_luma;
}
static int hevc_maxval(const struct hevcdec *d, int cidx)
{
    return (1 << hevc_bd(d, cidx)) - 1;
}
static void hevcdec_init(struct hevcdec *d)
{
    int i;
    for (i = 0; i < HEVC_MAX_SPS; i++)
        d->sps[i].valid = 0;
    for (i = 0; i < HEVC_MAX_PPS; i++)
        d->pps[i].valid = 0;
    for (i = 0; i < HEVC_DPB; i++) {
        d->frames[i].used = 0;
        d->frames[i].ref = 0;
        d->frames[i].output_needed = 0;
        d->frames[i].output_done = 1;
    }
    d->cur = -1;
    d->last_out_slot = -1;
    d->have_prev_poc = 0;
    d->prev_poc_lsb = 0;
    d->prev_poc_msb = 0;
    d->pic_started = 0;
    d->err = 0;
    d->vps_profile = 0;
    d->sei_mastering_max = 0;
    d->sei_mastering_min = 0;
    d->sei_max_cll = 0;
    d->sei_max_fall = 0;
    d->sei_alt_transfer = -1;
}
static void hevcdec_reset(struct hevcdec *d)
{
    int i;
    for (i = 0; i < HEVC_DPB; i++) {
        d->frames[i].used = 0;
        d->frames[i].ref = 0;
        d->frames[i].output_needed = 0;
        d->frames[i].output_done = 1;
    }
    d->cur = -1;
    d->pic_started = 0;
    d->have_prev_poc = 0;
    d->err = 0;
}
/* strip emulation prevention; returns RBSP length */
static int hevc_unescape(struct hevcdec *d,
                         const hevc_u8 *data, int len)
{
    int i, o = 0, zeros = 0;
    if (len > HEVC_RBSP_CAP)
        return -1;
    d->ep_count = 0;
    for (i = 0; i < len; i++) {
        hevc_u8 b = data[i];
        if (zeros >= 2 && b == 3) {
            if (d->ep_count < 8192)
                d->ep_pos[d->ep_count++] = o;
            zeros = 0;
            continue;
        }
        d->rbsp[o++] = b;
        zeros = (b == 0) ? zeros + 1 : 0;
    }
    return o;
}

/* ---------- parameter set parsing ---------- */
static int hevc_parse_ptl(struct hevc_br *b,
                          int max_sub_layers,
                          int *profile_idc, int *level_idc)
{
    int i;
    int sub_profile[8], sub_level[8];
    (void)hevc_br_bits(b, 2); /* profile_space */
    (void)hevc_br_bit(b);     /* tier */
    *profile_idc = (int)hevc_br_bits(b, 5);
    (void)hevc_br_bits(b, 32); /* compat flags */
    (void)hevc_br_bits(b, 4);  /* source flags */
    (void)hevc_br_bits(b, 32);
    (void)hevc_br_bits(b, 12);
    *level_idc = (int)hevc_br_bits(b, 8);
    for (i = 0; i < max_sub_layers; i++) {
        sub_profile[i] = hevc_br_bit(b);
        sub_level[i] = hevc_br_bit(b);
    }
    if (max_sub_layers > 0)
        for (i = max_sub_layers; i < 8; i++)
            (void)hevc_br_bits(b, 2);
    for (i = 0; i < max_sub_layers; i++) {
        if (sub_profile[i]) {
            (void)hevc_br_bits(b, 2);
            (void)hevc_br_bit(b);
            (void)hevc_br_bits(b, 5);
            (void)hevc_br_bits(b, 32);
            (void)hevc_br_bits(b, 4);
            (void)hevc_br_bits(b, 32);
            (void)hevc_br_bits(b, 12);
        }
        if (sub_level[i])
            (void)hevc_br_bits(b, 8);
    }
    return b->over ? -1 : 0;
}
static void hevc_scaling_default(struct hevc_scaling *sc)
{
    int size, mid, i;
    for (size = 0; size < 4; size++)
        for (mid = 0; mid < 6; mid++)
            for (i = 0; i < 64; i++)
                sc->list[size][mid][i] =
                    (unsigned char)(size == 0 ? 16 :
                        (mid < 3 ? hevc_scaling_intra
                                 : hevc_scaling_inter)[i]);
    for (i = 0; i < 6; i++) {
        sc->dc[0][i] = 16;
        sc->dc[1][i] = 16;
    }
}
/* scaling_list_data() - fills sc (defaults first) */
static int hevc_parse_scaling_list_data(
    struct hevc_br *b, struct hevc_scaling *sc)
{
    int size, mid;
    hevc_scaling_default(sc);
    for (size = 0; size < 4; size++) {
        int nmat = (size == 3) ? 2 : 6;
        int coef_num = 1 << (4 + (size << 1));
        if (coef_num > 64)
            coef_num = 64;
        for (mid = 0; mid < nmat; mid++) {
            int pred_mode = hevc_br_bit(b);
            if (!pred_mode) {
                int pred_id = hevc_br_ue(b);
                int src = mid - pred_id - 1;
                if (src < 0 || src >= 6)
                    return -1;
                {
                    int i;
                    for (i = 0; i < 64; i++)
                        sc->list[size][mid][i] =
                            sc->list[size][src][i];
                    if (size >= 2)
                        sc->dc[size - 2][mid] =
                            sc->dc[size - 2][src];
                }
            } else {
                int next_coef = 8;
                int i;
                if (size >= 2) {
                    int dc = hevc_br_se(b) + 8;
                    if (dc < 1 || dc > 255)
                        return -1;
                    sc->dc[size - 2][mid] =
                        (unsigned char)dc;
                    next_coef = dc;
                }
                for (i = 0; i < coef_num; i++) {
                    int delta = hevc_br_se(b);
                    next_coef = (next_coef + delta +
                                 256) & 255;
                    /* scan order position */
                    {
                        int x, y;
                        if (size == 0) {
                            x = hevc_scan4x[i];
                            y = hevc_scan4y[i];
                            sc->list[size][mid][y * 4 + x] =
                                (unsigned char)next_coef;
                        } else {
                            /* stored in 8x8 raster of
                               the (subsampled) matrix */
                            x = hevc_scan8x[i];
                            y = hevc_scan8y[i];
                            sc->list[size][mid][y * 8 + x] =
                                (unsigned char)next_coef;
                        }
                    }
                }
            }
        }
    }
    return b->over ? -1 : 0;
}
/* st_ref_pic_set(idx) into rps; sps_rps for prediction
   (when parsing SPS, earlier sets; when parsing slice
   header, the SPS sets).  Returns 0 or negative. */
static int hevc_parse_rps(struct hevc_br *b, int idx,
                          int num_sps_rps,
                          const struct hevc_rps *sps_rps,
                          struct hevc_rps *rps)
{
    int inter = 0;
    if (idx > 0)
        inter = hevc_br_bit(b);
    if (inter) {
        int delta_idx = 0, sign, abs_delta, delta_rps;
        const struct hevc_rps *ref;
        int i, j, n;
        int used[33];
        int delta_poc[33];
        if (idx == num_sps_rps)
            delta_idx = hevc_br_ue(b) + 1;
        if (idx - delta_idx - 1 < 0)
            return -1;
        ref = &sps_rps[idx - delta_idx - 1];
        sign = hevc_br_bit(b);
        abs_delta = hevc_br_ue(b) + 1;
        delta_rps = sign ? -abs_delta : abs_delta;
        n = ref->num_negative + ref->num_positive;
        for (j = 0; j <= n; j++) {
            int used_flag = hevc_br_bit(b);
            int use_delta = 1;
            if (!used_flag)
                use_delta = hevc_br_bit(b);
            if (used_flag || use_delta) {
                int dp;
                if (j < n)
                    dp = ref->delta_poc[j] + delta_rps;
                else
                    dp = delta_rps;
                delta_poc[j] = dp;
                used[j] = used_flag;
            } else {
                delta_poc[j] = 0x7fffffff;
                used[j] = 0;
            }
        }
        /* collect negative (descending) then positive
           (ascending), spec order */
        rps->num_negative = 0;
        rps->num_positive = 0;
        {
            int out = 0;
            /* negatives: from largest (closest to 0)
               to smallest: iterate j from n down,
               S1 part first in spec construction;
               equivalent: sort */
            int tmp_dp[33], tmp_used[33], m = 0;
            for (j = 0; j <= n; j++)
                if (delta_poc[j] != 0x7fffffff &&
                    delta_poc[j] < 0) {
                    tmp_dp[m] = delta_poc[j];
                    tmp_used[m] = used[j];
                    m++;
                }
            /* sort descending */
            for (i = 0; i < m; i++)
                for (j = i + 1; j < m; j++)
                    if (tmp_dp[j] > tmp_dp[i]) {
                        int t = tmp_dp[i];
                        tmp_dp[i] = tmp_dp[j];
                        tmp_dp[j] = t;
                        t = tmp_used[i];
                        tmp_used[i] = tmp_used[j];
                        tmp_used[j] = t;
                    }
            for (i = 0; i < m && out < 32; i++) {
                rps->delta_poc[out] = tmp_dp[i];
                rps->used[out] = (unsigned char)tmp_used[i];
                out++;
            }
            rps->num_negative = out;
            m = 0;
            for (j = 0; j <= n; j++)
                if (delta_poc[j] != 0x7fffffff &&
                    delta_poc[j] > 0) {
                    tmp_dp[m] = delta_poc[j];
                    tmp_used[m] = used[j];
                    m++;
                }
            for (i = 0; i < m; i++)
                for (j = i + 1; j < m; j++)
                    if (tmp_dp[j] < tmp_dp[i]) {
                        int t = tmp_dp[i];
                        tmp_dp[i] = tmp_dp[j];
                        tmp_dp[j] = t;
                        t = tmp_used[i];
                        tmp_used[i] = tmp_used[j];
                        tmp_used[j] = t;
                    }
            for (i = 0; i < m && out < 32; i++) {
                rps->delta_poc[out] = tmp_dp[i];
                rps->used[out] = (unsigned char)tmp_used[i];
                out++;
            }
            rps->num_positive = out - rps->num_negative;
        }
    } else {
        int i, prev;
        rps->num_negative = hevc_br_ue(b);
        rps->num_positive = hevc_br_ue(b);
        if (rps->num_negative > 16 ||
            rps->num_positive > 16)
            return -1;
        prev = 0;
        for (i = 0; i < rps->num_negative; i++) {
            int d = hevc_br_ue(b) + 1;
            prev -= d;
            rps->delta_poc[i] = prev;
            rps->used[i] = (unsigned char)hevc_br_bit(b);
        }
        prev = 0;
        for (i = 0; i < rps->num_positive; i++) {
            int d = hevc_br_ue(b) + 1;
            prev += d;
            rps->delta_poc[rps->num_negative + i] = prev;
            rps->used[rps->num_negative + i] =
                (unsigned char)hevc_br_bit(b);
        }
    }
    return b->over ? -1 : 0;
}

static int hevc_parse_vps(struct hevcdec *d,
                          const hevc_u8 *rbsp, int len)
{
    struct hevc_br b;
    int max_sub, profile, level;
    hevc_br_init(&b, rbsp, len);
    (void)hevc_br_bits(&b, 4); /* vps id */
    (void)hevc_br_bit(&b);
    (void)hevc_br_bit(&b);
    if (hevc_br_bits(&b, 6) != 0)
        return -2; /* layered: refused */
    max_sub = (int)hevc_br_bits(&b, 3);
    (void)hevc_br_bit(&b);
    (void)hevc_br_bits(&b, 16);
    if (hevc_parse_ptl(&b, max_sub, &profile, &level) < 0)
        return -1;
    d->vps_profile = profile;
    return 0;
}
static int hevc_parse_sps(struct hevcdec *d,
                          const hevc_u8 *rbsp, int len)
{
    struct hevc_br b;
    struct hevc_sps tmp;
    int i, profile, level;
    hevc_br_init(&b, rbsp, len);
    tmp.vps_id = (int)hevc_br_bits(&b, 4);
    tmp.max_sub_layers = (int)hevc_br_bits(&b, 3);
    (void)hevc_br_bit(&b); /* temporal nesting */
    if (hevc_parse_ptl(&b, tmp.max_sub_layers,
                       &profile, &level) < 0)
        return -1;
    tmp.profile_idc = profile;
    tmp.level_idc = level;
    tmp.id = hevc_br_ue(&b);
    if (tmp.id >= HEVC_MAX_SPS)
        return -2;
    tmp.chroma_format = hevc_br_ue(&b);
    tmp.separate_colour = 0;
    if (tmp.chroma_format == 3)
        tmp.separate_colour = hevc_br_bit(&b);
    tmp.intra_smoothing_disabled = 0;
    tmp.vui_full_range = 0;
    tmp.colour_primaries = 2;
    tmp.transfer_char = 2;
    tmp.matrix_coeffs = 2;
    tmp.width = hevc_br_ue(&b);
    tmp.height = hevc_br_ue(&b);
    tmp.conf_left = tmp.conf_right = 0;
    tmp.conf_top = tmp.conf_bottom = 0;
    if (hevc_br_bit(&b)) {
        tmp.conf_left = hevc_br_ue(&b);
        tmp.conf_right = hevc_br_ue(&b);
        tmp.conf_top = hevc_br_ue(&b);
        tmp.conf_bottom = hevc_br_ue(&b);
    }
    {
        int bd_luma = hevc_br_ue(&b);
        int bd_chroma = hevc_br_ue(&b);
        tmp.bit_depth_luma = bd_luma + 8;
        tmp.bit_depth_chroma = bd_chroma + 8;
        /* Main(1) / Main10(2) / Main Still(3) /
           RExt(4); format limits below are the
           real gate, profile is not trusted alone */
        if (profile < 1 || profile > 4)
            return -2;
        if (tmp.chroma_format < 1 ||
            tmp.chroma_format > 3)
            return -2; /* no monochrome */
        if (tmp.separate_colour)
            return -2;
        if (bd_luma > 4 || bd_chroma > 4)
            return -2; /* over 12-bit */
    }
    if (tmp.width <= 0 || tmp.height <= 0)
        return -1;
    if (tmp.width > HEVCDEC_MAXW ||
        tmp.height > HEVCDEC_MAXH)
        return -4;
    tmp.log2_max_poc_lsb = hevc_br_ue(&b) + 4;
    {
        int ordering_present = hevc_br_bit(&b);
        int start = ordering_present ? 0
                                     : tmp.max_sub_layers;
        tmp.max_dpb = 0;
        tmp.max_reorder = 0;
        for (i = start; i <= tmp.max_sub_layers; i++) {
            tmp.max_dpb = hevc_br_ue(&b) + 1;
            tmp.max_reorder = hevc_br_ue(&b);
            (void)hevc_br_ue(&b); /* latency */
        }
    }
    tmp.log2_min_cb = hevc_br_ue(&b) + 3;
    tmp.log2_ctb = tmp.log2_min_cb + hevc_br_ue(&b);
    tmp.log2_min_tb = hevc_br_ue(&b) + 2;
    tmp.log2_max_tb = tmp.log2_min_tb + hevc_br_ue(&b);
    tmp.max_tu_depth_inter = hevc_br_ue(&b);
    tmp.max_tu_depth_intra = hevc_br_ue(&b);
    tmp.scaling_list_enabled = hevc_br_bit(&b);
    hevc_scaling_default(&tmp.scaling);
    if (tmp.scaling_list_enabled) {
        if (hevc_br_bit(&b)) { /* sps_scaling_list_data */
            if (hevc_parse_scaling_list_data(
                    &b, &tmp.scaling) < 0)
                return -1;
        }
    }
    tmp.amp_enabled = hevc_br_bit(&b);
    tmp.sao_enabled = hevc_br_bit(&b);
    tmp.pcm_enabled = hevc_br_bit(&b);
    if (tmp.pcm_enabled) {
        (void)hevc_br_bits(&b, 4);
        (void)hevc_br_bits(&b, 4);
        tmp.pcm_log2_min = hevc_br_ue(&b) + 3;
        tmp.pcm_log2_max = tmp.pcm_log2_min +
                           hevc_br_ue(&b);
        (void)hevc_br_bit(&b); /* loop filter disable */
    }
    tmp.num_short_rps = hevc_br_ue(&b);
    if (tmp.num_short_rps > HEVC_MAX_RPS)
        return -1;
    for (i = 0; i < tmp.num_short_rps; i++) {
        if (hevc_parse_rps(&b, i, tmp.num_short_rps,
                           tmp.rps, &tmp.rps[i]) < 0)
            return -1;
    }
    tmp.long_term_present = hevc_br_bit(&b);
    tmp.num_long_term_sps = 0;
    if (tmp.long_term_present) {
        tmp.num_long_term_sps = hevc_br_ue(&b);
        if (tmp.num_long_term_sps > 32)
            return -1;
        for (i = 0; i < tmp.num_long_term_sps; i++) {
            tmp.lt_poc_lsb[i] = (int)hevc_br_bits(
                &b, tmp.log2_max_poc_lsb);
            tmp.lt_used[i] =
                (unsigned char)hevc_br_bit(&b);
        }
    }
    tmp.temporal_mvp = hevc_br_bit(&b);
    tmp.strong_intra_smoothing = hevc_br_bit(&b);
    /* VUI: parse-and-skip (only what we must walk) */
    if (hevc_br_bit(&b)) {
        if (hevc_br_bit(&b)) { /* aspect ratio */
            int idc = (int)hevc_br_bits(&b, 8);
            if (idc == 255) {
                (void)hevc_br_bits(&b, 16);
                (void)hevc_br_bits(&b, 16);
            }
        }
        if (hevc_br_bit(&b)) /* overscan */
            (void)hevc_br_bit(&b);
        if (hevc_br_bit(&b)) { /* video signal type */
            (void)hevc_br_bits(&b, 3); /* video_format */
            tmp.vui_full_range = hevc_br_bit(&b);
            if (hevc_br_bit(&b)) { /* colour descr. */
                tmp.colour_primaries =
                    (int)hevc_br_bits(&b, 8);
                tmp.transfer_char =
                    (int)hevc_br_bits(&b, 8);
                tmp.matrix_coeffs =
                    (int)hevc_br_bits(&b, 8);
            }
        }
        if (hevc_br_bit(&b)) { /* chroma loc */
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
        }
        (void)hevc_br_bit(&b); /* neutral chroma */
        (void)hevc_br_bit(&b); /* field seq */
        (void)hevc_br_bit(&b); /* frame field info */
        if (hevc_br_bit(&b)) { /* default display win */
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
        }
        if (hevc_br_bit(&b)) { /* timing info */
            (void)hevc_br_bits(&b, 32);
            (void)hevc_br_bits(&b, 32);
            if (hevc_br_bit(&b)) /* poc proportional */
                (void)hevc_br_ue(&b);
            if (hevc_br_bit(&b)) {
                /* hrd_parameters: walk it */
                int nal_hrd = hevc_br_bit(&b);
                int vcl_hrd = hevc_br_bit(&b);
                int sub_pic = 0, cpb_cnt = 0, j;
                if (nal_hrd || vcl_hrd) {
                    sub_pic = hevc_br_bit(&b);
                    if (sub_pic) {
                        (void)hevc_br_bits(&b, 8);
                        (void)hevc_br_bits(&b, 5);
                        (void)hevc_br_bit(&b);
                        (void)hevc_br_bits(&b, 5);
                    }
                    (void)hevc_br_bits(&b, 4);
                    (void)hevc_br_bits(&b, 4);
                    if (!sub_pic)
                        (void)hevc_br_bits(&b, 4);
                    (void)hevc_br_bits(&b, 4);
                    (void)hevc_br_bits(&b, 4);
                    (void)hevc_br_bits(&b, 4);
                }
                for (j = 0; j <= tmp.max_sub_layers;
                     j++) {
                    int fixed = hevc_br_bit(&b);
                    int low_delay = 0;
                    if (!fixed)
                        low_delay = hevc_br_bit(&b);
                    cpb_cnt = 0;
                    if (!low_delay)
                        cpb_cnt = hevc_br_ue(&b) + 1;
                    if (nal_hrd) {
                        int k;
                        for (k = 0; k < cpb_cnt; k++) {
                            (void)hevc_br_ue(&b);
                            (void)hevc_br_ue(&b);
                            if (sub_pic)
                                (void)hevc_br_ue(&b);
                            (void)hevc_br_bit(&b);
                        }
                    }
                    if (vcl_hrd) {
                        int k;
                        for (k = 0; k < cpb_cnt; k++) {
                            (void)hevc_br_ue(&b);
                            (void)hevc_br_ue(&b);
                            if (sub_pic)
                                (void)hevc_br_ue(&b);
                            (void)hevc_br_bit(&b);
                        }
                    }
                }
            }
        }
        if (hevc_br_bit(&b)) { /* bitstream restriction */
            (void)hevc_br_bit(&b);
            (void)hevc_br_bit(&b);
            (void)hevc_br_bit(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
            (void)hevc_br_ue(&b);
        }
    }
    if (hevc_br_bit(&b)) {
        /* sps_extension_present */
        int range_ext = hevc_br_bit(&b);
        int multilayer = hevc_br_bit(&b);
        int ext_3d = hevc_br_bit(&b);
        int scc = hevc_br_bit(&b);
        (void)hevc_br_bits(&b, 4);
        if (multilayer || ext_3d || scc)
            return -2;
        if (range_ext) {
            int tskip_rot = hevc_br_bit(&b);
            int tskip_ctx = hevc_br_bit(&b);
            int imp_rdpcm = hevc_br_bit(&b);
            int exp_rdpcm = hevc_br_bit(&b);
            int ext_prec = hevc_br_bit(&b);
            tmp.intra_smoothing_disabled =
                hevc_br_bit(&b);
            int hi_prec_off = hevc_br_bit(&b);
            int persist_rice = hevc_br_bit(&b);
            int bypass_align = hevc_br_bit(&b);
#ifdef HEVC_DEBUG
            fprintf(stderr, "SPS range ext %d%d%d%d%d%d%d%d%d\n",
                    tskip_rot, tskip_ctx, imp_rdpcm,
                    exp_rdpcm, ext_prec,
                    tmp.intra_smoothing_disabled,
                    hi_prec_off, persist_rice,
                    bypass_align);
#endif
            if (tskip_rot || tskip_ctx || imp_rdpcm ||
                exp_rdpcm || ext_prec || hi_prec_off ||
                persist_rice || bypass_align)
                return -2; /* enabled RExt tool */
        }
    }
    if (b.over)
        return -1;
    tmp.valid = 1;
    d->sps[tmp.id] = tmp;
    return 0;
}
static int hevc_parse_pps(struct hevcdec *d,
                          const hevc_u8 *rbsp, int len)
{
    struct hevc_br b;
    struct hevc_pps tmp;
    int i;
    hevc_br_init(&b, rbsp, len);
    tmp.id = hevc_br_ue(&b);
    tmp.sps_id = hevc_br_ue(&b);
    if (tmp.id >= HEVC_MAX_PPS ||
        tmp.sps_id >= HEVC_MAX_SPS)
        return -2;
    tmp.dependent_slice = hevc_br_bit(&b);
    tmp.output_flag_present = hevc_br_bit(&b);
    tmp.num_extra_slice_header_bits =
        (int)hevc_br_bits(&b, 3);
    tmp.sign_data_hiding = hevc_br_bit(&b);
    tmp.cabac_init_present = hevc_br_bit(&b);
    tmp.num_ref_l0_default = hevc_br_ue(&b) + 1;
    tmp.num_ref_l1_default = hevc_br_ue(&b) + 1;
    tmp.init_qp = hevc_br_se(&b) + 26;
    tmp.constrained_intra = hevc_br_bit(&b);
    tmp.transform_skip = hevc_br_bit(&b);
    tmp.cu_qp_delta = hevc_br_bit(&b);
    tmp.diff_cu_qp_delta_depth = 0;
    if (tmp.cu_qp_delta)
        tmp.diff_cu_qp_delta_depth = hevc_br_ue(&b);
    tmp.cb_qp_offset = hevc_br_se(&b);
    tmp.cr_qp_offset = hevc_br_se(&b);
    tmp.slice_chroma_qp_offsets_present =
        hevc_br_bit(&b);
    tmp.weighted_pred = hevc_br_bit(&b);
    tmp.weighted_bipred = hevc_br_bit(&b);
    tmp.transquant_bypass = hevc_br_bit(&b);
    tmp.tiles_enabled = hevc_br_bit(&b);
    tmp.entropy_sync = hevc_br_bit(&b);
    tmp.num_tile_cols = 1;
    tmp.num_tile_rows = 1;
    tmp.uniform_spacing = 1;
    tmp.loop_filter_across_tiles = 1;
    if (tmp.tiles_enabled) {
        tmp.num_tile_cols = hevc_br_ue(&b) + 1;
        tmp.num_tile_rows = hevc_br_ue(&b) + 1;
        if (tmp.num_tile_cols > 32 ||
            tmp.num_tile_rows > 32)
            return -1;
        tmp.uniform_spacing = hevc_br_bit(&b);
        if (!tmp.uniform_spacing) {
            for (i = 0; i < tmp.num_tile_cols - 1; i++)
                tmp.tile_col_width[i] =
                    hevc_br_ue(&b) + 1;
            for (i = 0; i < tmp.num_tile_rows - 1; i++)
                tmp.tile_row_height[i] =
                    hevc_br_ue(&b) + 1;
        }
        tmp.loop_filter_across_tiles = hevc_br_bit(&b);
    }
    tmp.loop_filter_across_slices = hevc_br_bit(&b);
    tmp.deblock_control_present = hevc_br_bit(&b);
    tmp.deblock_disabled = 0;
    tmp.beta_offset_div2 = 0;
    tmp.tc_offset_div2 = 0;
    tmp.deblock_override_enabled = 0;
    if (tmp.deblock_control_present) {
        tmp.deblock_override_enabled = hevc_br_bit(&b);
        tmp.deblock_disabled = hevc_br_bit(&b);
        if (!tmp.deblock_disabled) {
            tmp.beta_offset_div2 = hevc_br_se(&b);
            tmp.tc_offset_div2 = hevc_br_se(&b);
        }
    }
    tmp.scaling_list_data_present = hevc_br_bit(&b);
    hevc_scaling_default(&tmp.scaling);
    if (tmp.scaling_list_data_present) {
        if (hevc_parse_scaling_list_data(
                &b, &tmp.scaling) < 0)
            return -1;
    }
    tmp.lists_modification_present = hevc_br_bit(&b);
    tmp.log2_parallel_merge_level = hevc_br_ue(&b) + 2;
    tmp.slice_header_extension_present =
        hevc_br_bit(&b);
    tmp.log2_max_tskip = 2;
    tmp.sao_scale_luma = 0;
    tmp.sao_scale_chroma = 0;
    if (hevc_br_bit(&b)) {
        int range_ext = hevc_br_bit(&b);
        int multilayer = hevc_br_bit(&b);
        int ext_3d = hevc_br_bit(&b);
        int scc = hevc_br_bit(&b);
        (void)hevc_br_bits(&b, 4);
        if (multilayer || ext_3d || scc)
            return -2;
        if (range_ext) {
            int cross_comp, qp_off_list;
            tmp.log2_max_tskip = hevc_br_ue(&b) + 2;
            if (tmp.log2_max_tskip > 5)
                return -1;
            cross_comp = hevc_br_bit(&b);
            qp_off_list = hevc_br_bit(&b);
            if (qp_off_list) {
                int depth = hevc_br_ue(&b);
                int len = hevc_br_ue(&b) + 1;
                int k;
                (void)depth;
                if (len > 6)
                    return -1;
                for (k = 0; k < len; k++) {
                    (void)hevc_br_se(&b);
                    (void)hevc_br_se(&b);
                }
            }
            tmp.sao_scale_luma = hevc_br_ue(&b);
            tmp.sao_scale_chroma = hevc_br_ue(&b);
#ifdef HEVC_DEBUG
            fprintf(stderr, "PPS range ext tskip %d cross %d qpoff %d sao_scale %d/%d\n",
                    tmp.log2_max_tskip, cross_comp,
                    qp_off_list, tmp.sao_scale_luma,
                    tmp.sao_scale_chroma);
#endif
            if (cross_comp || qp_off_list)
                return -2; /* enabled RExt tool */
            if (tmp.sao_scale_luma > 4 ||
                tmp.sao_scale_chroma > 4)
                return -1;
        }
    }
    if (b.over)
        return -1;
    tmp.valid = 1;
    d->pps[tmp.id] = tmp;
    return 0;
}

/* ---------- picture layout / DPB ---------- */
static int hevc_setup_picture(struct hevcdec *d,
                              const struct hevc_sps *sps,
                              const struct hevc_pps *pps)
{
    int i, j, x, y;
    d->sps_cur = sps;
    d->pps_cur = pps;
    d->scaling_cur = pps->scaling_list_data_present
                         ? &pps->scaling
                         : &sps->scaling;
    d->pic_w = sps->width;
    d->pic_h = sps->height;
    d->out_w = sps->width -
               (sps->conf_left + sps->conf_right) *
                   (sps->chroma_format == 3 ? 1 : 2);
    d->out_h = sps->height -
               (sps->conf_top + sps->conf_bottom) *
                   (sps->chroma_format == 1 ? 2 : 1);
    if (d->out_w <= 0 || d->out_h <= 0)
        return -1;
    d->ctb_size = 1 << sps->log2_ctb;
    d->min_cb = 1 << sps->log2_min_cb;
    d->log2_min_cb = sps->log2_min_cb;
    d->ctb_w = (d->pic_w + d->ctb_size - 1) /
               d->ctb_size;
    d->ctb_h = (d->pic_h + d->ctb_size - 1) /
               d->ctb_size;
    d->num_ctu = d->ctb_w * d->ctb_h;
    if (d->ctb_w > HEVC_MAXCTU_W ||
        d->ctb_h > HEVC_MAXCTU_H)
        return -4;
    /* tile boundaries in CTU units */
    d->num_tile_cols = pps->tiles_enabled
                           ? pps->num_tile_cols : 1;
    d->num_tile_rows = pps->tiles_enabled
                           ? pps->num_tile_rows : 1;
    if (d->num_tile_cols > d->ctb_w)
        d->num_tile_cols = d->ctb_w;
    if (d->num_tile_rows > d->ctb_h)
        d->num_tile_rows = d->ctb_h;
    d->tile_col_bd[0] = 0;
    for (i = 0; i < d->num_tile_cols; i++) {
        int w;
        if (pps->uniform_spacing)
            w = ((i + 1) * d->ctb_w) /
                    d->num_tile_cols -
                (i * d->ctb_w) / d->num_tile_cols;
        else if (i < d->num_tile_cols - 1)
            w = pps->tile_col_width[i];
        else
            w = d->ctb_w - d->tile_col_bd[i];
        d->tile_col_bd[i + 1] = d->tile_col_bd[i] + w;
    }
    d->tile_row_bd[0] = 0;
    for (i = 0; i < d->num_tile_rows; i++) {
        int h;
        if (pps->uniform_spacing)
            h = ((i + 1) * d->ctb_h) /
                    d->num_tile_rows -
                (i * d->ctb_h) / d->num_tile_rows;
        else if (i < d->num_tile_rows - 1)
            h = pps->tile_row_height[i];
        else
            h = d->ctb_h - d->tile_row_bd[i];
        d->tile_row_bd[i + 1] = d->tile_row_bd[i] + h;
    }
    /* ctb addr raster <-> tile scan */
    {
        int ts = 0;
        for (j = 0; j < d->num_tile_rows; j++)
            for (i = 0; i < d->num_tile_cols; i++) {
                int tid = j * d->num_tile_cols + i;
                for (y = d->tile_row_bd[j];
                     y < d->tile_row_bd[j + 1]; y++)
                    for (x = d->tile_col_bd[i];
                         x < d->tile_col_bd[i + 1]; x++) {
                        int rs = y * d->ctb_w + x;
                        d->ctb_rs_to_ts[rs] = ts;
                        d->ctb_ts_to_rs[ts] = rs;
                        d->ctb_tile[rs] = tid;
                        ts++;
                    }
            }
    }
    for (i = 0; i < d->num_ctu; i++)
        d->ctb_slice[i] = -1;
    return 0;
}
static int hevc_tile_of_ctu(struct hevcdec *d, int rs)
{
    return d->ctb_tile[rs];
}
/* neighbor availability for a 4x4 block position:
   inside picture, already decoded region is the
   caller's concern; here: same slice segment and
   (for most processes) same tile. */
static int hevc_blk_avail(struct hevcdec *d,
                          int x, int y, int cur_rs)
{
    int rs;
    if (x < 0 || y < 0 || x >= d->pic_w ||
        y >= d->pic_h)
        return 0;
    rs = (y / d->ctb_size) * d->ctb_w +
         (x / d->ctb_size);
    if (d->ctb_slice[rs] != d->ctb_slice[cur_rs])
        return 0;
    if (d->ctb_tile[rs] != d->ctb_tile[cur_rs])
        return 0;
    return 1;
}
static int hevc_dpb_alloc(struct hevcdec *d)
{
    int i;
    for (i = 0; i < HEVC_DPB; i++)
        if (!d->frames[i].used)
            return i;
    /* evict oldest output-done non-ref */
    for (i = 0; i < HEVC_DPB; i++)
        if (!d->frames[i].ref &&
            d->frames[i].output_done &&
            i != d->cur) {
            d->frames[i].used = 0;
            return i;
        }
    return -1;
}
static void hevc_dpb_gc(struct hevcdec *d)
{
    int i;
    for (i = 0; i < HEVC_DPB; i++) {
        struct hevc_frame *f = &d->frames[i];
        if (f->used && !f->ref && f->output_done &&
            i != d->cur)
            f->used = 0;
    }
}
static int hevc_find_ref(struct hevcdec *d, int poc,
                         int long_term)
{
    int i;
    for (i = 0; i < HEVC_DPB; i++) {
        struct hevc_frame *f = &d->frames[i];
        if (f->used && i != d->cur && f->poc == poc &&
            (long_term < 0 ||
             f->long_term == long_term))
            return i;
    }
    return -1;
}

/* ---------- slice header ---------- */
/* NAL types */
#define HEVC_NAL_TRAIL_N 0
#define HEVC_NAL_TRAIL_R 1
#define HEVC_NAL_TSA_N 2
#define HEVC_NAL_TSA_R 3
#define HEVC_NAL_STSA_N 4
#define HEVC_NAL_STSA_R 5
#define HEVC_NAL_RADL_N 6
#define HEVC_NAL_RADL_R 7
#define HEVC_NAL_RASL_N 8
#define HEVC_NAL_RASL_R 9
#define HEVC_NAL_BLA_W_LP 16
#define HEVC_NAL_BLA_W_RADL 17
#define HEVC_NAL_BLA_N_LP 18
#define HEVC_NAL_IDR_W_RADL 19
#define HEVC_NAL_IDR_N_LP 20
#define HEVC_NAL_CRA 21
#define HEVC_NAL_VPS 32
#define HEVC_NAL_SPS 33
#define HEVC_NAL_PPS 34
#define HEVC_NAL_AUD 35
#define HEVC_NAL_EOS 36
#define HEVC_NAL_EOB 37
#define HEVC_NAL_FD 38
#define HEVC_NAL_SEI_PREFIX 39
#define HEVC_NAL_SEI_SUFFIX 40

static int hevc_is_irap(int nal)
{
    return nal >= 16 && nal <= 21;
}
static int hevc_is_idr(int nal)
{
    return nal == HEVC_NAL_IDR_W_RADL ||
           nal == HEVC_NAL_IDR_N_LP;
}
/* parse slice_segment_header; rbsp starts after the
   2-byte NAL header.  first_slice / dependent are
   read here.  On return b is at slice data start
   (byte aligned); *data_off = byte offset. */
static int hevc_parse_slice_header(
    struct hevcdec *d, const hevc_u8 *rbsp, int len,
    int nal_type, int temporal_id, int *data_off)
{
    struct hevc_br b;
    struct hevc_slice *sh = &d->slice;
    const struct hevc_sps *sps;
    const struct hevc_pps *pps;
    int first_slice, i;
    hevc_br_init(&b, rbsp, len);
    first_slice = hevc_br_bit(&b);
    sh->nal_type = nal_type;
    sh->temporal_id = temporal_id;
    sh->no_output_of_prior_pics = 0;
    if (hevc_is_irap(nal_type))
        sh->no_output_of_prior_pics = hevc_br_bit(&b);
    sh->pps_id = hevc_br_ue(&b);
    if (sh->pps_id >= HEVC_MAX_PPS ||
        !d->pps[sh->pps_id].valid)
                HEVC_FAIL1;
    pps = &d->pps[sh->pps_id];
    if (pps->sps_id >= HEVC_MAX_SPS ||
        !d->sps[pps->sps_id].valid)
                HEVC_FAIL1;
    sps = &d->sps[pps->sps_id];
    if (first_slice || !d->pic_started) {
        if (hevc_setup_picture(d, sps, pps) < 0)
            return -4;
    } else {
        d->sps_cur = sps;
        d->pps_cur = pps;
        d->scaling_cur =
            pps->scaling_list_data_present
                ? &pps->scaling
                : &sps->scaling;
    }
    sh->dependent = 0;
    sh->segment_address = 0;
    if (!first_slice) {
        if (pps->dependent_slice)
            sh->dependent = hevc_br_bit(&b);
        {
            int bits = 0;
            while ((1 << bits) < d->num_ctu)
                bits++;
            sh->segment_address =
                (int)hevc_br_bits(&b, bits);
        }
    }
    if (sh->dependent) {
        /* inherit everything else from previous
           slice segment (already in d->slice, but
           pps_id/segment were overwritten above -
           they are the same by construction) */
        hevc_br_align(&b);
        *data_off = (int)b.total / 8;
        sh->header_bits = (int)b.total;
        return 0;
    }
    for (i = 0; i < pps->num_extra_slice_header_bits;
         i++)
        (void)hevc_br_bit(&b);
    sh->type = hevc_br_ue(&b);
    if (sh->type > 2)
                HEVC_FAIL1;
    if (pps->output_flag_present)
        (void)hevc_br_bit(&b); /* pic_output_flag */
    if (sps->separate_colour)
        (void)hevc_br_bits(&b, 2); /* colour_plane_id */
    sh->num_lt = 0;
    sh->rps.num_negative = 0;
    sh->rps.num_positive = 0;
    if (!hevc_is_idr(nal_type)) {
        int st_sps_flag;
        sh->poc_lsb = (int)hevc_br_bits(
            &b, sps->log2_max_poc_lsb);
        st_sps_flag = hevc_br_bit(&b);
        if (!st_sps_flag) {
            if (hevc_parse_rps(&b, sps->num_short_rps,
                               sps->num_short_rps,
                               sps->rps, &sh->rps) < 0)
                                HEVC_FAIL1;
        } else if (sps->num_short_rps > 1) {
            int bits = 0, idx;
            while ((1 << bits) < sps->num_short_rps)
                bits++;
            idx = (int)hevc_br_bits(&b, bits);
            if (idx >= sps->num_short_rps)
                                HEVC_FAIL1;
            sh->rps = sps->rps[idx];
        } else if (sps->num_short_rps == 1) {
            sh->rps = sps->rps[0];
        }
        if (sps->long_term_present) {
            int num_lt_sps = 0, num_lt_pics = 0;
            if (sps->num_long_term_sps > 1)
                num_lt_sps = hevc_br_ue(&b);
            num_lt_pics = hevc_br_ue(&b);
            if (num_lt_sps + num_lt_pics > 32)
                                HEVC_FAIL1;
            for (i = 0; i < num_lt_sps + num_lt_pics;
                 i++) {
                int poc_lsb, used;
                if (i < num_lt_sps) {
                    int bits = 0, idx;
                    while ((1 << bits) <
                           sps->num_long_term_sps)
                        bits++;
                    idx = (int)hevc_br_bits(&b, bits);
                    if (idx >= sps->num_long_term_sps)
                                                HEVC_FAIL1;
                    poc_lsb = sps->lt_poc_lsb[idx];
                    used = sps->lt_used[idx];
                } else {
                    poc_lsb = (int)hevc_br_bits(
                        &b, sps->log2_max_poc_lsb);
                    used = hevc_br_bit(&b);
                }
                sh->lt_poc[sh->num_lt] = poc_lsb;
                sh->lt_used[sh->num_lt] =
                    (unsigned char)used;
                if (hevc_br_bit(&b)) {
                    /* delta_poc_msb_present */
                    int cycle = hevc_br_ue(&b);
                    /* store full POC later once cur
                       POC known: encode as
                       -(cycle+1) marker in high bits
                       via separate handling below */
                    sh->lt_poc[sh->num_lt] =
                        poc_lsb -
                        (cycle + 1) *
                            (1 << sps->log2_max_poc_lsb);
                } else {
                    sh->lt_poc[sh->num_lt] =
                        poc_lsb | 0x40000000;
                }
                sh->num_lt++;
            }
        }
        sh->slice_temporal_mvp = 0;
        if (sps->temporal_mvp)
            sh->slice_temporal_mvp = hevc_br_bit(&b);
    } else {
        sh->poc_lsb = 0;
    }
    /* SAO flags */
    sh->sao_luma = 0;
    sh->sao_chroma = 0;
    if (sps->sao_enabled) {
        sh->sao_luma = hevc_br_bit(&b);
        sh->sao_chroma = hevc_br_bit(&b);
    }
    sh->num_ref_l0 = pps->num_ref_l0_default;
    sh->num_ref_l1 = pps->num_ref_l1_default;
    sh->mvd_l1_zero = 0;
    sh->cabac_init_flag = 0;
    sh->collocated_from_l0 = 1;
    sh->collocated_ref_idx = 0;
    sh->five_minus_max_num_merge_cand = 0;
    if (sh->type != HEVC_SLICE_I) {
        int num_ref_override = hevc_br_bit(&b);
        if (num_ref_override) {
            sh->num_ref_l0 = hevc_br_ue(&b) + 1;
            if (sh->type == HEVC_SLICE_B)
                sh->num_ref_l1 = hevc_br_ue(&b) + 1;
        }
        if (pps->lists_modification_present &&
            sh->rps.num_negative +
                    sh->rps.num_positive +
                    sh->num_lt >
                1) {
            /* ref_pic_lists_modification: handled in
               ref list construction via stored
               entries - parse here into temp arrays
               in slice (reuse weight arrays? no:
               use entry_offset scratch) */
            int n = sh->rps.num_negative +
                    sh->rps.num_positive + sh->num_lt;
            int bits = 0;
            while ((1 << bits) < n)
                bits++;
            sh->mod_l0_flag = 0;
            sh->mod_l1_flag = 0;
            if (hevc_br_bit(&b)) {
                sh->mod_l0_flag = 1;
                for (i = 0; i < sh->num_ref_l0; i++)
                    sh->mod_l0[i] =
                        (int)hevc_br_bits(&b, bits);
            }
            if (sh->type == HEVC_SLICE_B &&
                hevc_br_bit(&b)) {
                sh->mod_l1_flag = 1;
                for (i = 0; i < sh->num_ref_l1; i++)
                    sh->mod_l1[i] =
                        (int)hevc_br_bits(&b, bits);
            }
        } else {
            sh->mod_l0_flag = 0;
            sh->mod_l1_flag = 0;
        }
        if (sh->type == HEVC_SLICE_B)
            sh->mvd_l1_zero = hevc_br_bit(&b);
        if (pps->cabac_init_present)
            sh->cabac_init_flag = hevc_br_bit(&b);
        if (sh->slice_temporal_mvp) {
            if (sh->type == HEVC_SLICE_B)
                sh->collocated_from_l0 =
                    hevc_br_bit(&b);
            if ((sh->collocated_from_l0 &&
                 sh->num_ref_l0 > 1) ||
                (!sh->collocated_from_l0 &&
                 sh->num_ref_l1 > 1))
                sh->collocated_ref_idx =
                    hevc_br_ue(&b);
        }
        if ((pps->weighted_pred &&
             sh->type == HEVC_SLICE_P) ||
            (pps->weighted_bipred &&
             sh->type == HEVC_SLICE_B)) {
            int list, ref;
            sh->luma_log2_weight_denom = hevc_br_ue(&b);
            sh->chroma_log2_weight_denom =
                sh->luma_log2_weight_denom +
                hevc_br_se(&b);
            for (list = 0; list < 2; list++) {
                int nref = list == 0
                               ? sh->num_ref_l0
                               : sh->num_ref_l1;
                int luma_flag[HEVC_MAXREF];
                int chroma_flag[HEVC_MAXREF];
                if (list == 1 &&
                    sh->type != HEVC_SLICE_B)
                    break;
                for (ref = 0; ref < nref; ref++)
                    luma_flag[ref] = hevc_br_bit(&b);
                for (ref = 0; ref < nref; ref++)
                    chroma_flag[ref] = hevc_br_bit(&b);
                for (ref = 0; ref < nref; ref++) {
                    sh->luma_weight[list][ref] =
                        1 << sh->luma_log2_weight_denom;
                    sh->luma_offset[list][ref] = 0;
                    sh->chroma_weight[list][ref][0] =
                        1 << sh->chroma_log2_weight_denom;
                    sh->chroma_weight[list][ref][1] =
                        1 << sh->chroma_log2_weight_denom;
                    sh->chroma_offset[list][ref][0] = 0;
                    sh->chroma_offset[list][ref][1] = 0;
                    if (luma_flag[ref]) {
                        sh->luma_weight[list][ref] +=
                            hevc_br_se(&b);
                        sh->luma_offset[list][ref] =
                            hevc_br_se(&b);
                    }
                    if (chroma_flag[ref]) {
                        int c;
                        for (c = 0; c < 2; c++) {
                            sh->chroma_weight[list]
                                             [ref][c] +=
                                hevc_br_se(&b);
                            {
                                int ctr = 1 <<
                                    (d->sps_cur
                                         ->bit_depth_chroma -
                                     1);
                                sh->chroma_offset[list]
                                                 [ref][c] =
                                    hevc_br_se(&b) *
                                        (ctr >>
                                         sh->chroma_log2_weight_denom) -
                                    ((ctr *
                                      sh->chroma_weight[list]
                                                       [ref][c]) >>
                                     sh->chroma_log2_weight_denom) +
                                    ctr;
                            }
                        }
                    }
                }
            }
        } else {
            sh->luma_log2_weight_denom = 0;
            sh->chroma_log2_weight_denom = 0;
        }
        sh->five_minus_max_num_merge_cand =
            hevc_br_ue(&b);
    }
    sh->slice_qp = pps->init_qp + hevc_br_se(&b);
    sh->cb_qp_offset = pps->cb_qp_offset;
    sh->cr_qp_offset = pps->cr_qp_offset;
    if (pps->slice_chroma_qp_offsets_present) {
        sh->cb_qp_offset += hevc_br_se(&b);
        sh->cr_qp_offset += hevc_br_se(&b);
    }
    sh->deblock_disabled = pps->deblock_disabled;
    sh->beta_offset_div2 = pps->beta_offset_div2;
    sh->tc_offset_div2 = pps->tc_offset_div2;
    if (pps->deblock_override_enabled) {
        if (hevc_br_bit(&b)) {
            /* deblocking_filter_override_flag */
            sh->deblock_disabled = hevc_br_bit(&b);
            if (!sh->deblock_disabled) {
                sh->beta_offset_div2 = hevc_br_se(&b);
                sh->tc_offset_div2 = hevc_br_se(&b);
            }
        }
    }
    sh->loop_filter_across_slices =
        pps->loop_filter_across_slices;
    if (pps->loop_filter_across_slices &&
        (sh->sao_luma || sh->sao_chroma ||
         !sh->deblock_disabled))
        sh->loop_filter_across_slices =
            hevc_br_bit(&b);
    sh->num_entry_points = 0;
    if (pps->tiles_enabled || pps->entropy_sync) {
        sh->num_entry_points = hevc_br_ue(&b);
        if (sh->num_entry_points > 0) {
            int offset_len = hevc_br_ue(&b) + 1;
            int prev = 0;
            if (sh->num_entry_points > 200)
                                HEVC_FAIL1;
            for (i = 0; i < sh->num_entry_points; i++) {
                int off = (int)hevc_br_bits(
                              &b, offset_len) + 1;
                prev += off;
                sh->entry_offset[i] = prev;
            }
        }
    }
    if (pps->slice_header_extension_present) {
        int ext_len = hevc_br_ue(&b);
        for (i = 0; i < ext_len; i++)
            (void)hevc_br_bits(&b, 8);
    }
    hevc_br_align(&b);
    if (b.over)
                HEVC_FAIL1;
    sh->header_bits = (int)b.total;
    *data_off = (int)b.total / 8;
    /* entry_point_offset lengths are in EBSP bytes:
       convert cumulative offsets to RBSP by removing
       emulation-prevention bytes inside slice data */
    {
        int ei;
        for (ei = 0; ei < sh->num_entry_points;
             ei++) {
            int ebsp = sh->entry_offset[ei];
            int cnt = 0, pi;
            for (pi = 0; pi < d->ep_count; pi++) {
                int rel;
                if (d->ep_pos[pi] < *data_off)
                    continue;
                rel = d->ep_pos[pi] - *data_off +
                      cnt;
                if (rel < ebsp)
                    cnt++;
                else
                    break;
            }
            sh->entry_offset[ei] = ebsp - cnt;
        }
    }
    return 0;
}

/* ---------- POC / DPB / reference lists ---------- */
static int hevc_compute_poc(struct hevcdec *d,
                            int nal_type)
{
    const struct hevc_sps *sps = d->sps_cur;
    int max_lsb = 1 << sps->log2_max_poc_lsb;
    int lsb = d->slice.poc_lsb;
    int msb;
    if (hevc_is_idr(nal_type)) {
        d->prev_poc_lsb = 0;
        d->prev_poc_msb = 0;
        d->have_prev_poc = 1;
        return 0;
    }
    if (!d->have_prev_poc) {
        d->prev_poc_lsb = lsb;
        d->prev_poc_msb = 0;
        d->have_prev_poc = 1;
        return lsb;
    }
    if (lsb < d->prev_poc_lsb &&
        d->prev_poc_lsb - lsb >= max_lsb / 2)
        msb = d->prev_poc_msb + max_lsb;
    else if (lsb > d->prev_poc_lsb &&
             lsb - d->prev_poc_lsb > max_lsb / 2)
        msb = d->prev_poc_msb - max_lsb;
    else
        msb = d->prev_poc_msb;
    /* prevTid0pic update: pictures that are not
       RASL/RADL/sub-layer non-reference and
       temporal_id 0 (simplified: nal types with
       LSB 0/1 are non-reference) */
    if (d->slice.temporal_id == 0 &&
        nal_type != HEVC_NAL_RASL_N &&
        nal_type != HEVC_NAL_RASL_R &&
        nal_type != HEVC_NAL_RADL_N &&
        nal_type != HEVC_NAL_RADL_R &&
        !(nal_type <= 9 && (nal_type & 1) == 0 &&
          nal_type != 0) &&
        nal_type != HEVC_NAL_TRAIL_N &&
        nal_type != HEVC_NAL_TSA_N &&
        nal_type != HEVC_NAL_STSA_N) {
        d->prev_poc_lsb = lsb;
        d->prev_poc_msb = msb;
    }
    return msb + lsb;
}
/* Build reference lists for the current slice.
   Marks DPB frames ref/long_term per RPS.
   Returns 0 or negative (missing reference). */
static int hevc_build_ref_lists(struct hevcdec *d)
{
    struct hevc_slice *sh = &d->slice;
    const struct hevc_sps *sps = d->sps_cur;
    int i, list;
    /* RPS entries in spec order: negative, positive,
       long-term.  Resolve each to a DPB slot. */
    int rps_slot[64];
    int rps_poc[64];
    int rps_used[64];
    int n_rps = 0;
    int max_lsb = 1 << sps->log2_max_poc_lsb;
    for (i = 0; i < HEVC_DPB; i++)
        if (i != d->cur)
            d->frames[i].ref = 0;
    for (i = 0;
         i < sh->rps.num_negative +
                 sh->rps.num_positive;
         i++) {
        int poc = d->pic_poc + sh->rps.delta_poc[i];
        int slot = hevc_find_ref(d, poc, 0);
        if (slot < 0)
            slot = hevc_find_ref(d, poc, -1);
        if (slot < 0 && sh->rps.used[i]) {
#ifdef HEVC_DEBUG
            fprintf(stderr, "missing ref poc %d cur %d\n",
                    poc, d->pic_poc);
#endif
            return -1; /* missing reference */
        }
        rps_slot[n_rps] = slot;
        rps_poc[n_rps] = poc;
        rps_used[n_rps] = sh->rps.used[i];
        n_rps++;
        if (slot >= 0) {
            d->frames[slot].ref = 1;
            d->frames[slot].long_term = 0;
        }
    }
    for (i = 0; i < sh->num_lt; i++) {
        int poc;
        int slot;
        if (sh->lt_poc[i] & 0x40000000) {
            /* no msb: POC = cur POC with lsb replaced,
               adjusted to be <= cur (long-term refs
               are in the past in practice) */
            int lsb = sh->lt_poc[i] & (max_lsb - 1);
            poc = d->pic_poc -
                  ((d->pic_poc & (max_lsb - 1)) - lsb);
            if (poc > d->pic_poc)
                poc -= max_lsb;
        } else {
            poc = d->pic_poc -
                  (d->pic_poc & (max_lsb - 1)) +
                  sh->lt_poc[i];
            /* lt_poc stored as lsb - (cycle+1)*max */
        }
        slot = hevc_find_ref(d, poc, -1);
        if (slot < 0 && sh->lt_used[i])
            return -1;
        rps_slot[n_rps] = slot;
        rps_poc[n_rps] = poc;
        rps_used[n_rps] = sh->lt_used[i];
        n_rps++;
        if (slot >= 0) {
            d->frames[slot].ref = 1;
            d->frames[slot].long_term = 1;
        }
    }
    sh->num_refs_total = n_rps;
    if (sh->type == HEVC_SLICE_I)
        return 0;
    /* initial lists */
    for (list = 0; list < 2; list++) {
        int nref = list == 0 ? sh->num_ref_l0
                             : sh->num_ref_l1;
        int order[64], n_ord = 0;
        int neg = sh->rps.num_negative;
        int pos = sh->rps.num_positive;
        int lt_start = neg + pos;
        if (list == 1 && sh->type != HEVC_SLICE_B)
            break;
        if (list == 0) {
            for (i = 0; i < neg; i++)
                if (rps_used[i])
                    order[n_ord++] = i;
            for (i = 0; i < pos; i++)
                if (rps_used[neg + i])
                    order[n_ord++] = neg + i;
        } else {
            for (i = 0; i < pos; i++)
                if (rps_used[neg + i])
                    order[n_ord++] = neg + i;
            for (i = 0; i < neg; i++)
                if (rps_used[i])
                    order[n_ord++] = i;
        }
        for (i = 0; i < sh->num_lt; i++)
            if (rps_used[lt_start + i])
                order[n_ord++] = lt_start + i;
        if (n_ord == 0 && sh->type != HEVC_SLICE_I) {
#ifdef HEVC_DEBUG
            fprintf(stderr, "no refs list %d type %d neg %d pos %d\n",
                    list, sh->type, neg, pos);
#endif
            return -1;
        }
        /* list modification */
        if ((list == 0 && sh->mod_l0_flag) ||
            (list == 1 && sh->mod_l1_flag)) {
            for (i = 0; i < nref; i++) {
                int idx = list == 0 ? sh->mod_l0[i]
                                    : sh->mod_l1[i];
                if (idx >= n_rps)
                    return -1;
                sh->ref_list[list][i] = rps_slot[idx];
                sh->ref_poc[list][i] = rps_poc[idx];
                if (rps_slot[idx] < 0)
                    return -1;
            }
        } else {
            for (i = 0; i < nref; i++) {
                int idx = order[i % n_ord];
                sh->ref_list[list][i] = rps_slot[idx];
                sh->ref_poc[list][i] = rps_poc[idx];
                if (rps_slot[idx] < 0)
                    return -1;
            }
        }
    }
    return 0;
}

/* ---------- helpers: QP, dequant, transform ---------- */
static const unsigned char hevc_qp_c[58] = {
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,29,30,31,32,33,33,34,34,35,35,36,36,37,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51
};
static const unsigned char hevc_level_scale[6] = {
    40, 45, 51, 57, 64, 72
};
/* QpC from QpY: ChromaArrayType==1 uses the
   QpC table; 4:2:2/4:4:4 use Min(qPi, 51).
   qPi clipped to [-QpBdOffsetC, 57].  Caller adds
   QpBdOffsetC for dequant (Qp'C). */
static int hevc_chroma_qp(struct hevcdec *d, int qp_y,
                          int offset)
{
    int bd_off = 6 * (d->sps_cur->bit_depth_chroma - 8);
    int qpi = hevc_clip3(-bd_off, 57, qp_y + offset);
    if (d->sps_cur->chroma_format == 1)
        return qpi < 0 ? qpi : hevc_qp_c[qpi];
    return qpi < 51 ? qpi : 51;
}
/* per-4x4 block info setters */
static void hevc_set_blk(struct hevcdec *d, int x, int y,
                         int w, int h)
{
    int bx, by;
    for (by = y >> 2; by < (y + h) >> 2; by++)
        for (bx = x >> 2; bx < (x + w) >> 2; bx++) {
            int i = by * HEVC_GW + bx;
            d->blk_x[i] = (short)x;
            d->blk_y[i] = (short)y;
            d->blk_w[i] = (unsigned char)w;
            d->blk_h[i] = (unsigned char)h;
        }
}
static int hevc_blk_idx(int x, int y)
{
    return (y >> 2) * HEVC_GW + (x >> 2);
}
/* inverse transform + dequant, add to plane.
   coeff[] is raster order size*size levels.
   scaling list: for size>=8, list is 8x8 raster,
   factor index ((y>>shift)*8+(x>>shift)),
   shift = log2size-3.  dc used at (0,0) for
   16/32 when scaling lists present. */
static void hevc_add_residual(struct hevcdec *d,
                              hevc_u16 *plane, int stride,
                              int x, int y, int log2size,
                              int qp, int c_idx,
                              int transform_skip,
                              int transquant_bypass,
                              const int *coeff)
{
    int size = 1 << log2size;
    int i, j;
    const struct hevc_scaling *sc = d->scaling_cur;
    int size_id = log2size - 2;
    int matrix_id = size_id == 3
                        ? (d->cur_intra ? 0 : 1)
                        : (d->cur_intra ? c_idx
                                        : 3 + c_idx);
    int shift, offset;
    int bd = hevc_bd(d, c_idx);
    int maxv = (1 << bd) - 1;
    int *tmp = d->residual_tmp; /* 32x32 */
    int *out = d->coeff_tmp;
    if (transquant_bypass) {
        for (j = 0; j < size; j++)
            for (i = 0; i < size; i++) {
                int v = plane[(y + j) * stride + x + i] +
                        coeff[j * size + i];
                plane[(y + j) * stride + x + i] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        return;
    }
    /* dequant; qp here is Qp' = Qp + QpBdOffset */
    shift = bd + log2size - 5;
    offset = 1 << (shift - 1);
    for (j = 0; j < size; j++)
        for (i = 0; i < size; i++) {
            int level = coeff[j * size + i];
            int m;
            long v;
            if (!d->sps_cur->scaling_list_enabled)
                m = 16;
            else if (size_id == 0)
                m = sc->list[0][matrix_id][j * 4 + i];
            else if (i == 0 && j == 0 && size_id >= 2)
                m = sc->dc[size_id - 2][matrix_id];
            else
                m = sc->list[size_id][matrix_id]
                            [((j >> (size_id - 1)) << 3) +
                             (i >> (size_id - 1))];
            v = (long)level * m *
                hevc_level_scale[qp % 6];
            v <<= qp / 6;
            v = (v + offset) >> shift;
            tmp[j * 32 + i] =
                hevc_clip3(-32768, 32767, (int)v);
        }
    if (transform_skip) {
        int fshift = 20 - bd;
        for (j = 0; j < size; j++)
            for (i = 0; i < size; i++) {
                int r = ((tmp[j * 32 + i] <<
                          (5 + log2size)) +
                         (1 << (fshift - 1))) >>
                        fshift;
                int v = plane[(y + j) * stride + x + i] +
                        r;
                plane[(y + j) * stride + x + i] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        return;
    }
    /* inverse transform: vertical pass, >>7,
       horizontal pass, final >>(20-BitDepth) */
    {
        static const signed char dst4[16] = {
            29, 55, 74, 84, 74, 74, 0, -74,
            84, -29, -74, 55, 55, -84, 74, -29
        };
        int use_dst = (log2size == 2 && c_idx == 0 &&
                       d->cur_intra);
        int step = 32 / size;
        for (j = 0; j < size; j++)
            for (i = 0; i < size; i++) {
                int sum = 0, k;
                for (k = 0; k < size; k++) {
                    int t = use_dst
                                ? dst4[k * 4 + j]
                                : hevc_transform32
                                      [(k * step) * 32 + j];
                    sum += tmp[k * 32 + i] * t;
                }
                out[j * 32 + i] = hevc_clip3(
                    -32768, 32767, (sum + 64) >> 7);
            }
        for (j = 0; j < size; j++)
            for (i = 0; i < size; i++) {
                int sum = 0, k;
                for (k = 0; k < size; k++) {
                    int t = use_dst
                                ? dst4[k * 4 + i]
                                : hevc_transform32
                                      [(k * step) * 32 + i];
                    sum += out[j * 32 + k] * t;
                }
                sum = (sum + (1 << (19 - bd))) >>
                      (20 - bd);
                {
                    int v =
                        plane[(y + j) * stride + x + i] +
                        sum;
                    plane[(y + j) * stride + x + i] =
                        (hevc_u16)hevc_clip3(0, maxv, v);
                }
            }
    }
}

/* ---------- intra prediction ---------- */
/* Reference sample availability for intra: sample at
   (sx,sy) in luma coordinates (chroma scaled by
   caller).  Uses decoded flags + slice/tile +
   constrained intra. */
static int hevc_intra_sample_avail(struct hevcdec *d,
                                   int sx, int sy,
                                   int cur_rs)
{
    int bi;
    if (sx < 0 || sy < 0 || sx >= d->pic_w ||
        sy >= d->pic_h)
        return 0;
    if (!hevc_blk_avail(d, sx, sy, cur_rs))
        return 0;
    bi = hevc_blk_idx(sx, sy);
    if (!d->blk_decoded[bi])
        return 0;
    if (d->pps_cur->constrained_intra &&
        !d->blk_intra[bi] &&
        !(d->blk_flags[bi] & HEVC_BLK_PCM))
        return 0;
    return 1;
}
static int hevc_log2_int(int v)
{
    int r = 0;
    while ((1 << r) < v)
        r++;
    return r;
}
/* Predict one intra block into plane.
   x,y,w,h in plane coordinates; mode 0..34;
   c_idx 0 luma, 1/2 chroma.  Chroma blocks are
   w = size/SubWidthC, h = size/SubHeightC, so
   4:2:2 chroma is rectangular (w = h/2); the
   4:2:2 mode conversion (hevc_chroma_mode_derive)
   keeps angular projection inside the reference
   arrays (top 2w, left 2h). */
static void hevc_intra_predict(struct hevcdec *d,
                               hevc_u16 *plane,
                               int stride, int x, int y,
                               int w, int h, int mode,
                               int c_idx, int cur_rs)
{
    /* ref layout: left column bottom-up
       ref[0..2h-1], corner ref[2h], top row
       ref[2h+1..2h+2w] */
    int ref[2 * 32 + 2 * 32 + 1];
    int avail[2 * 32 + 2 * 32 + 1];
    int nref = 2 * w + 2 * h + 1;
    int i, j;
    int sub_w = c_idx ? hevc_sub_w(d) : 1;
    int sub_h = c_idx ? hevc_sub_h(d) : 1;
    int bd = hevc_bd(d, c_idx);
    int maxv = (1 << bd) - 1;
    /* residual CABAC contexts are chroma contexts
       for 4:4:4 chroma too (flat-frame verified) */
    int like_luma = c_idx == 0;
    for (i = 0; i < nref; i++) {
        int sx, sy;
        if (i < 2 * h) {
            sx = x - 1;
            sy = y + (2 * h - 1 - i);
        } else if (i == 2 * h) {
            sx = x - 1;
            sy = y - 1;
        } else {
            sx = x + (i - 2 * h - 1);
            sy = y - 1;
        }
        avail[i] = hevc_intra_sample_avail(
            d, sx * sub_w, sy * sub_h, cur_rs);
        ref[i] = 0;
        if (sx >= 0 && sy >= 0 &&
            sx < (d->pic_w / sub_w) &&
            sy < (d->pic_h / sub_h))
            ref[i] = plane[sy * stride + sx];
    }
    /* substitution */
    {
        int any = 0, first = -1;
        for (i = 0; i < nref; i++)
            if (avail[i]) {
                any = 1;
                first = i;
                break;
            }
        if (!any) {
            for (i = 0; i < nref; i++)
                ref[i] = 1 << (bd - 1);
        } else {
            for (i = 0; i < first; i++)
                ref[i] = ref[first];
            for (i = first + 1; i < nref; i++)
                if (!avail[i])
                    ref[i] = ref[i - 1];
        }
    }
    /* reference filtering: luma and 4:4:4 chroma;
       no filtering for DC or 4x4 */
    {
        int filter = 0;
        int size = w > h ? w : h;
        if (like_luma && mode != 1 && w != 4) {
            int dist10 = mode > 10 ? mode - 10
                                   : 10 - mode;
            int dist26 = mode > 26 ? mode - 26
                                   : 26 - mode;
            int mind = dist10 < dist26 ? dist10
                                       : dist26;
            int thres = size == 8 ? 7
                        : size == 16 ? 1 : 0;
            filter = mind > thres;
        }
        if (filter &&
            d->sps_cur->strong_intra_smoothing &&
            !d->sps_cur->intra_smoothing_disabled &&
            w == 32 && h == 32) {
            int tl = ref[2 * h];
            int tr = ref[nref - 1];
            int bl = ref[0];
            int d1 = tl + tr - 2 * ref[2 * h + 1 + 31];
            int d2 = tl + bl - 2 * ref[31];
            if (d1 < 0) d1 = -d1;
            if (d2 < 0) d2 = -d2;
            if (d1 < (1 << (bd - 5)) &&
                d2 < (1 << (bd - 5))) {
                int f[2 * 32 + 2 * 32 + 1];
                f[2 * h] = tl;
                f[0] = bl;
                f[nref - 1] = tr;
                for (j = 0; j <= 62; j++)
                    f[2 * h - 1 - j] =
                        ((63 - j) * tl + (j + 1) * bl +
                         32) >> 6;
                for (i = 0; i <= 62; i++)
                    f[2 * h + 1 + i] =
                        ((63 - i) * tl + (i + 1) * tr +
                         32) >> 6;
                for (i = 0; i < nref; i++)
                    ref[i] = f[i];
                filter = 0;
            }
        }
        if (filter) {
            int f[2 * 32 + 2 * 32 + 1];
            f[0] = ref[0];
            f[nref - 1] = ref[nref - 1];
            for (i = 1; i < nref - 1; i++)
                f[i] = (ref[i - 1] + 2 * ref[i] +
                        ref[i + 1] + 2) >> 2;
            for (i = 0; i < nref; i++)
                ref[i] = f[i];
        }
    }
    if (mode == 0) { /* planar */
        int log2w = hevc_log2_int(w);
        int log2h = hevc_log2_int(h);
        int tr = ref[2 * h + 1 + w];
        int bl = ref[h - 1];
        for (j = 0; j < h; j++)
            for (i = 0; i < w; i++) {
                int top = ref[2 * h + 1 + i];
                int left = ref[2 * h - 1 - j];
                int v = (((w - 1 - i) * left +
                          (i + 1) * tr) << log2h) +
                        (((h - 1 - j) * top +
                          (j + 1) * bl) << log2w);
                v = (v + w * h) >>
                    (log2w + log2h + 1);
                plane[(y + j) * stride + x + i] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        return;
    }
    if (mode == 1) { /* DC */
        int sum = 0, dc;
        for (i = 0; i < w; i++)
            sum += ref[2 * h + 1 + i];
        for (j = 0; j < h; j++)
            sum += ref[2 * h - 1 - j];
        dc = (sum + ((w + h) >> 1)) / (w + h);
        for (j = 0; j < h; j++)
            for (i = 0; i < w; i++) {
                int v = dc;
                if (w < 32 && like_luma) {
                    if (i == 0 && j == 0)
                        v = (ref[2 * h - 1] + 2 * dc +
                             ref[2 * h + 1] + 2) >> 2;
                    else if (i == 0)
                        v = (ref[2 * h - 1 - j] +
                             3 * dc + 2) >> 2;
                    else if (j == 0)
                        v = (ref[2 * h + 1 + i] +
                             3 * dc + 2) >> 2;
                }
                plane[(y + j) * stride + x + i] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        return;
    }
    /* angular modes 2..34 */
    {
        int angle = hevc_intra_angle[mode - 2];
        int inv = 0;
        if (angle < 0) {
            static const signed char inv_idx[35] = {
                -1, -1, -1, -1, -1, -1, -1, -1,
                -1, -1, -1, 0, 1, 2, 3, 4, 5, 6,
                7, 8, 9, 10, 11, 12, 13, 14, -1,
                -1, -1, -1, -1, -1, -1, -1, -1
            };
            inv = hevc_inv_angle[inv_idx[mode]];
        }
        if (mode >= 18) {
            /* vertical-ish: project onto top row.
               p[-1]=corner, p[0..2w-1]=top */
            int main_ref[3 * 32 + 2];
            int *pp = main_ref + 33;
            for (i = 0; i <= 2 * w; i++)
                pp[i - 1] = ref[2 * h + i];
            if (angle < 0) {
                for (i = -1; i >= -h; i--) {
                    int idx = (i * inv + 128) >> 8;
                    if (idx > 2 * h - 1)
                        idx = 2 * h - 1;
                    pp[i - 1] = ref[2 * h - idx];
                }
            }
            for (j = 0; j < h; j++) {
                int delta = ((j + 1) * angle) >> 5;
                int frac = ((j + 1) * angle) & 31;
                for (i = 0; i < w; i++) {
                    int v;
                    if (frac == 0)
                        v = pp[i + delta];
                    else
                        v = ((32 - frac) *
                                 pp[i + delta] +
                             frac * pp[i + delta + 1] +
                             16) >> 5;
                    plane[(y + j) * stride + x + i] =
                        (hevc_u16)hevc_clip3(0, maxv,
                                             v);
                }
            }
        } else {
            /* horizontal-ish: project onto left col.
               q[-1]=corner, q[0..2h-1]=left */
            int main_ref[3 * 32 + 2];
            int *q = main_ref + 33;
            for (i = 0; i <= 2 * h; i++)
                q[i - 1] = ref[2 * h - i];
            if (angle < 0) {
                for (i = -1; i >= -w; i--) {
                    int idx = (i * inv + 128) >> 8;
                    if (idx > 2 * w - 1)
                        idx = 2 * w - 1;
                    q[i - 1] = ref[2 * h + idx];
                }
            }
            for (j = 0; j < h; j++)
                for (i = 0; i < w; i++) {
                    int delta = ((i + 1) * angle) >> 5;
                    int frac = ((i + 1) * angle) & 31;
                    int v;
                    if (frac == 0)
                        v = q[j + delta];
                    else
                        v = ((32 - frac) *
                                 q[j + delta] +
                             frac * q[j + delta + 1] +
                             16) >> 5;
                    plane[(y + j) * stride + x + i] =
                        (hevc_u16)hevc_clip3(0, maxv,
                                             v);
                }
        }
        if (like_luma && w < 32 && mode == 26) {
            for (j = 0; j < h; j++) {
                int v = ref[2 * h + 1] +
                        ((ref[2 * h - 1 - j] -
                          ref[2 * h]) >> 1);
                plane[(y + j) * stride + x] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        } else if (like_luma && w < 32 &&
                   mode == 10) {
            for (i = 0; i < w; i++) {
                int v = ref[2 * h - 1] +
                        ((ref[2 * h + 1 + i] -
                          ref[2 * h]) >> 1);
                plane[y * stride + x + i] =
                    (hevc_u16)hevc_clip3(0, maxv, v);
            }
        }
    }
}

/* ---------- residual coding ---------- */
static int hevc_cabac_eg(struct hevc_cabac *c, int k)
{
    int v = 0;
    for (;;) {
        if (hevc_cabac_bypass(c)) {
            v += 1 << k;
            k++;
            if (k > 30)
                return v;
        } else {
            int i;
            for (i = k - 1; i >= 0; i--)
                v += hevc_cabac_bypass(c) << i;
            return v;
        }
    }
}
/* truncated unary with per-bin context callback via
   ctx array (ctx[i] < 0 means bypass) */
static int hevc_cabac_tu(struct hevcdec *d, int cmax,
                         const int *ctx, int nctx)
{
    int v = 0;
    while (v < cmax) {
        int bin;
        if (v < nctx && ctx[v] >= 0)
            bin = hevc_cabac_bin(&d->cabac, ctx[v]);
        else
            bin = hevc_cabac_bypass(&d->cabac);
        if (!bin)
            break;
        v++;
    }
    return v;
}
static int hevc_scan_pos(int scan_idx, int n, int *x,
                         int *y)
{
    if (scan_idx == 0) {
        *x = hevc_scan4x[n];
        *y = hevc_scan4y[n];
    } else if (scan_idx == 1) { /* horizontal */
        *x = n & 3;
        *y = n >> 2;
    } else { /* vertical */
        *x = n >> 2;
        *y = n & 3;
    }
    return 0;
}
static void hevc_sub_scan_pos(int log2size, int scan_idx,
                              int i, int *xs, int *ys)
{
    int nsub = 1 << (log2size - 2);
    if (log2size == 2) {
        *xs = 0;
        *ys = 0;
    } else if (scan_idx == 0) {
        if (log2size == 3) {
            *xs = hevc_scan4x[i] >> 1;
            *ys = hevc_scan4y[i] >> 1;
            /* diag scan 8x8 sub-block order is the
               2x2 diag: (0,0),(0,1),(1,0),(1,1) */
            {
                static const unsigned char sx[4] = {
                    0, 0, 1, 1
                };
                static const unsigned char sy[4] = {
                    0, 1, 0, 1
                };
                *xs = sx[i];
                *ys = sy[i];
            }
        } else {
            *xs = hevc_scan8x[i] >> 1;
            *ys = hevc_scan8y[i] >> 1;
            /* 16x16: sub-block grid 4x4 diag order
               from diag scan of 4x4 grid; 32x32:
               8x8 grid diag */
            if (log2size == 4) {
                *xs = hevc_scan4x[i];
                *ys = hevc_scan4y[i];
            } else {
                *xs = hevc_scan8x[i];
                *ys = hevc_scan8y[i];
            }
        }
    } else if (scan_idx == 1) {
        *xs = i % nsub;
        *ys = i / nsub;
    } else {
        *xs = i / nsub;
        *ys = i % nsub;
    }
}
/* scanIdx derivation: intra luma/chroma modes */
static int hevc_scan_idx(struct hevcdec *d, int log2size,
                         int c_idx, int intra_mode)
{
    if (!d->cur_intra || log2size > 3)
        return 0;
    if (log2size == 3 && c_idx != 0 &&
        d->sps_cur->chroma_format != 3)
        return 0; /* 420/422 chroma 8x8: diagonal;
                     444 chroma scan is mode-dependent */
    if (intra_mode >= 6 && intra_mode <= 14)
        return 2; /* vertical scan */
    if (intra_mode >= 22 && intra_mode <= 30)
        return 1; /* horizontal scan */
    return 0;
}
/* Decode residual_coding into d->coeff (raster).
   Returns transform_skip flag. */
static int hevc_residual_coding(struct hevcdec *d,
                                int log2size, int c_idx,
                                int intra_mode)
{
    int size = 1 << log2size;
    int tskip = 0;
    int scan_idx = hevc_scan_idx(d, log2size, c_idx,
                                 intra_mode);
    int last_x_prefix, last_y_prefix;
    int last_x, last_y;
    int i, n;
    int nsub = 1 << (log2size - 2);
    int num_sub = nsub * nsub;
    unsigned char csbf[64];
    int ctx_set = 0, greater1_ctx = 1;
    int last_greater1_ctx = 1, have_last_g1 = 0;
    int rice = 0, last_abs_level = 0;
    int first_sub = 1;
    /* residual CABAC contexts are chroma contexts
       for 4:4:4 chroma too (flat-frame verified) */
    int like_luma = c_idx == 0;
    for (i = 0; i < size * size; i++)
        d->coeff[i] = 0;
    for (i = 0; i < 64; i++)
        csbf[i] = 0;
    if (d->pps_cur->transform_skip &&
        !d->cu_transquant_bypass &&
        log2size <= d->pps_cur->log2_max_tskip) {
        tskip = hevc_cabac_bin(
            &d->cabac,
            HEVC_CTX_TF_SKIP + (like_luma ? 0 : 1));
    }
    /* last significant position */
    {
        int ctx_offset, ctx_shift, bin;
        int cmax = (log2size << 1) - 1;
        int ctxs[16];
        if (like_luma) {
            ctx_offset = 3 * (log2size - 2) +
                         ((log2size - 1) >> 2);
            ctx_shift = (log2size + 1) >> 2;
        } else {
            ctx_offset = 15;
            ctx_shift = log2size - 2;
        }
        for (bin = 0; bin < 16; bin++)
            ctxs[bin] = HEVC_CTX_LAST_X_PREFIX +
                        (bin >> ctx_shift) + ctx_offset;
        last_x_prefix = hevc_cabac_tu(d, cmax, ctxs, 16);
        for (bin = 0; bin < 16; bin++)
            ctxs[bin] = HEVC_CTX_LAST_Y_PREFIX +
                        (bin >> ctx_shift) + ctx_offset;
        last_y_prefix = hevc_cabac_tu(d, cmax, ctxs, 16);
    }
    last_x = last_x_prefix;
    last_y = last_y_prefix;
    if (last_x_prefix > 3) {
        int suffix = hevc_cabac_bypass_bits(
            &d->cabac, (last_x_prefix >> 1) - 1);
        last_x = (1 << ((last_x_prefix >> 1) - 1)) *
                     (2 + (last_x_prefix & 1)) +
                 suffix;
    }
    if (last_y_prefix > 3) {
        int suffix = hevc_cabac_bypass_bits(
            &d->cabac, (last_y_prefix >> 1) - 1);
        last_y = (1 << ((last_y_prefix >> 1) - 1)) *
                     (2 + (last_y_prefix & 1)) +
                 suffix;
    }
    if (scan_idx == 2) {
        int t = last_x;
        last_x = last_y;
        last_y = t;
    }
#ifdef HEVC_DEBUG
    fprintf(stderr, "  resid log2 %d cidx %d scan %d "
            "last %d,%d mode %d\n", log2size, c_idx,
            scan_idx, last_x, last_y, intra_mode);
#endif
    if (last_x >= size || last_y >= size) {
        d->err = -1;
        return tskip;
    }
    /* find last sub-block and scan pos */
    {
        int last_sub = num_sub - 1, last_scan = 16;
        int xs, ys, xc, yc;
        do {
            if (last_scan == 0) {
                last_scan = 16;
                last_sub--;
            }
            last_scan--;
            hevc_sub_scan_pos(log2size, scan_idx,
                              last_sub, &xs, &ys);
            hevc_scan_pos(scan_idx, last_scan, &xc, &yc);
            xc += xs << 2;
            yc += ys << 2;
        } while (xc != last_x || yc != last_y);
        /* main sub-block loop */
        for (i = last_sub; i >= 0; i--) {
            int infer_dc = 0;
            int sig[16];
            int gt1[16], gt2[16], sign[16];
            int first_sig = 16, last_sig = -1;
            int num_gt1 = 0, last_gt1_pos = -1;
            int sign_hidden;
            hevc_sub_scan_pos(log2size, scan_idx, i,
                              &xs, &ys);
            if (i < last_sub && i > 0) {
                int csbf_ctx = 0;
                if (xs < nsub - 1)
                    csbf_ctx += csbf[ys * nsub + xs + 1];
                if (ys < nsub - 1)
                    csbf_ctx += csbf[(ys + 1) * nsub + xs];
                csbf[ys * nsub + xs] =
                    (unsigned char)hevc_cabac_bin(
                        &d->cabac,
                        HEVC_CTX_SIG_GROUP +
                            (like_luma ? 0 : 2) +
                            (csbf_ctx > 1 ? 1 : csbf_ctx));
                infer_dc = 1;
            } else {
                csbf[ys * nsub + xs] = 1;
            }
            for (n = 0; n < 16; n++) {
                sig[n] = 0;
                gt1[n] = 0;
                gt2[n] = 0;
                sign[n] = 0;
            }
            /* sig flags */
            for (n = (i == last_sub) ? last_scan - 1 : 15;
                 n >= 0; n--) {
                int xc2, yc2;
                hevc_scan_pos(scan_idx, n, &xc2, &yc2);
                xc2 += xs << 2;
                yc2 += ys << 2;
                if (csbf[ys * nsub + xs] &&
                    (n > 0 || !infer_dc)) {
                    int ctx_inc;
                    if (log2size == 2) {
                        static const unsigned char
                            map4[16] = {
                                0, 1, 4, 5, 2, 3, 4, 5,
                                6, 6, 8, 8, 7, 7, 8, 8
                            };
                        ctx_inc = map4[yc2 * 4 + xc2] +
                                  (like_luma ? 0 : 27);
                    } else if (xc2 + yc2 == 0) {
                        ctx_inc = like_luma ? 0 : 27;
                    } else {
                        int prev_csbf = 0;
                        int xp = xc2 & 3, yp = yc2 & 3;
                        int sig_ctx;
                        if (xs < nsub - 1)
                            prev_csbf +=
                                csbf[ys * nsub + xs + 1];
                        if (ys < nsub - 1)
                            prev_csbf +=
                                csbf[(ys + 1) * nsub + xs]
                                << 1;
                        if (prev_csbf == 0)
                            sig_ctx =
                                (xp + yp == 0)
                                    ? 2
                                    : (xp + yp < 3) ? 1 : 0;
                        else if (prev_csbf == 1)
                            sig_ctx = (yp == 0)
                                          ? 2
                                          : (yp == 1) ? 1 : 0;
                        else if (prev_csbf == 2)
                            sig_ctx = (xp == 0)
                                          ? 2
                                          : (xp == 1) ? 1 : 0;
                        else
                            sig_ctx = 2;
                        if (like_luma) {
                            if (xs + ys > 0)
                                sig_ctx += 3;
                            sig_ctx += (log2size == 3)
                                           ? (scan_idx == 0
                                                  ? 9
                                                  : 15)
                                           : 21;
                            ctx_inc = sig_ctx;
                        } else {
                            sig_ctx += (log2size == 3)
                                           ? 9
                                           : 12;
                            ctx_inc = 27 + sig_ctx;
                        }
                    }
                    sig[n] = hevc_cabac_bin(
                        &d->cabac,
                        HEVC_CTX_SIG_COEFF + ctx_inc);
                    if (sig[n])
                        infer_dc = 0;
                }
            }
            if (i == last_sub)
                sig[last_scan] = 1;
            if (csbf[ys * nsub + xs] && infer_dc)
                sig[0] = 1;
            /* greater1 */
            {
                int first_in_sub = 1;
                for (n = 15; n >= 0; n--) {
                    if (sig[n]) {
                        if (num_gt1 < 8) {
                            int ctx_inc;
                            if (first_in_sub) {
                                /* ctxSet derivation */
                                if (i == 0 || !like_luma)
                                    ctx_set = 0;
                                else
                                    ctx_set = 2;
                                if (!have_last_g1) {
                                    last_greater1_ctx = 1;
                                }
                                if (have_last_g1 &&
                                    last_greater1_ctx > 0) {
                                    /* lastGreater1Flag:
                                       gt1 of last
                                       invocation in
                                       previous sub-block;
                                       tracked via
                                       d->last_gt1_flag */
                                    if (d->last_gt1_flag)
                                        last_greater1_ctx = 0;
                                    else
                                        last_greater1_ctx++;
                                }
                                if (last_greater1_ctx == 0)
                                    ctx_set++;
                                greater1_ctx = 1;
                                first_in_sub = 0;
                            } else {
                                if (greater1_ctx > 0) {
                                    if (d->last_gt1_flag)
                                        greater1_ctx = 0;
                                    else
                                        greater1_ctx++;
                                }
                            }
                            ctx_inc = ctx_set * 4 +
                                      (greater1_ctx > 3
                                           ? 3
                                           : greater1_ctx);
                            if (!like_luma)
                                ctx_inc += 16;
                            gt1[n] = hevc_cabac_bin(
                                &d->cabac,
                                HEVC_CTX_GT1 + ctx_inc);
                            d->last_gt1_flag = gt1[n];
                            have_last_g1 = 1;
                            last_greater1_ctx =
                                greater1_ctx;
                            num_gt1++;
                            if (gt1[n] &&
                                last_gt1_pos == -1)
                                last_gt1_pos = n;
                        }
                        if (last_sig == -1)
                            last_sig = n;
                        first_sig = n;
                    }
                }
            }
            sign_hidden = (last_sig - first_sig > 3) &&
                          !d->cu_transquant_bypass;
            /* greater2 */
            if (last_gt1_pos != -1) {
                int ctx_inc = ctx_set +
                              (like_luma ? 0 : 4);
                gt2[last_gt1_pos] = hevc_cabac_bin(
                    &d->cabac, HEVC_CTX_GT2 + ctx_inc);
            }
            /* signs */
            for (n = 15; n >= 0; n--) {
                if (sig[n] &&
                    (!d->pps_cur->sign_data_hiding ||
                     !sign_hidden ||
                     n != first_sig))
                    sign[n] =
                        hevc_cabac_bypass(&d->cabac);
            }
            /* levels */
            {
                int num_sig = 0, sum_abs = 0;
                rice = 0;
                last_abs_level = 0;
                (void)first_sub;
                for (n = 15; n >= 0; n--) {
                    if (sig[n]) {
                        int base = 1 + gt1[n] + gt2[n];
                        int remaining = 0;
                        int level;
                        int xc2, yc2;
                        if (base ==
                            ((num_sig < 8)
                                 ? ((n == last_gt1_pos)
                                        ? 3
                                        : 2)
                                 : 1)) {
                            int cmax, prefix;
                            rice = last_abs_level >
                                           (3 << rice)
                                       ? rice + 1
                                       : rice;
                            if (rice > 4)
                                rice = 4;
                            cmax = 4 << rice;
                            /* TR prefix */
                            {
                                int pv = 0;
                                while (pv < 4) {
                                    if (!hevc_cabac_bypass(
                                            &d->cabac))
                                        break;
                                    pv++;
                                }
                                prefix = pv << rice;
                                if (pv < 4 && rice > 0)
                                    prefix +=
                                        hevc_cabac_bypass_bits(
                                            &d->cabac, rice);
                                else if (pv == 4)
                                    prefix = cmax;
                            }
                            remaining = prefix;
                            if (prefix == cmax)
                                remaining += hevc_cabac_eg(
                                    &d->cabac, rice + 1);
                            last_abs_level =
                                base + remaining;
                        }
                        level = (base + remaining) *
                                (1 - 2 * sign[n]);
                        if (d->pps_cur->sign_data_hiding &&
                            sign_hidden) {
                            sum_abs += base + remaining;
                            if (n == first_sig &&
                                (sum_abs & 1))
                                level = -level;
                        }
                        hevc_scan_pos(scan_idx, n, &xc2,
                                      &yc2);
                        xc2 += xs << 2;
                        yc2 += ys << 2;
                        d->coeff[yc2 * size + xc2] = level;
                        num_sig++;
                    }
                }
            }
        }
    }
    return tskip;
}

/* ---------- CU / TU decode ---------- */
struct hevc_pu_info {
    int x, y, w, h;
    int pred[2];      /* -1 unused, else list used */
    int ref_idx[2];
    int mv[2][2];
    int merge;
};
static int hevc_merge_candidates(struct hevcdec *d,
                                 int x, int y, int w,
                                 int h, int rs,
                                 struct hevc_pu_info *cand);
static void hevc_mc_pu(struct hevcdec *d,
                       const struct hevc_pu_info *pu);
static int hevc_amvp(struct hevcdec *d, int x, int y,
                     int w, int h, int list, int ref_idx,
                     int rs, int mvp_flag,
                     int *mvx, int *mvy);

static int hevc_qp_pred(struct hevcdec *d, int x, int y)
{
    int log2_qg = d->sps_cur->log2_ctb -
                  d->pps_cur->diff_cu_qp_delta_depth;
    int qg_size = 1 << log2_qg;
    int xqg = x - (x & (qg_size - 1));
    int yqg = y - (y & (qg_size - 1));
    int prev;
    if (!d->qp_qg_valid || d->qp_qg_x != xqg ||
        d->qp_qg_y != yqg) {
        /* first CU of a new QG: qPY_PREV is SliceQpY
           at slice/tile/WPP-row start, else QpY of
           last CU of previous QG (last_qp still holds
           it: it is only updated at CU end) */
        d->qp_prev_qg = d->qp_prev_reset
                            ? d->slice.slice_qp
                            : d->last_qp;
        d->qp_qg_x = xqg;
        d->qp_qg_y = yqg;
        d->qp_qg_valid = 1;
    }
    prev = d->qp_prev_qg;
    int qa = prev, qb = prev;
    int cur_rs = (y / d->ctb_size) * d->ctb_w +
                 (x / d->ctb_size);
    if (xqg > 0 &&
        hevc_blk_avail(d, xqg - 1, yqg, cur_rs) &&
        ((xqg - 1) / d->ctb_size ==
         x / d->ctb_size) &&
        (yqg / d->ctb_size == y / d->ctb_size))
        qa = d->blk_qp[hevc_blk_idx(xqg - 1, yqg)];
    if (yqg > 0 &&
        hevc_blk_avail(d, xqg, yqg - 1, cur_rs) &&
        (xqg / d->ctb_size == x / d->ctb_size) &&
        ((yqg - 1) / d->ctb_size ==
         y / d->ctb_size))
        qb = d->blk_qp[hevc_blk_idx(xqg, yqg - 1)];
    return (qa + qb + 1) >> 1;
}
static int hevc_wrap_qp(struct hevcdec *d, int qp)
{
    int off = 6 * (d->sps_cur->bit_depth_luma - 8);
    qp = (qp + 52 + 2 * off) % (52 + off);
    return qp - off;
}
static void hevc_delta_qp(struct hevcdec *d, int x, int y)
{
    if (d->pps_cur->cu_qp_delta &&
        !d->is_cu_qp_delta_coded) {
        int abs_val = 0, bin;
        static const int ctxs[5] = {
            HEVC_CTX_CU_QP_DELTA,
            HEVC_CTX_CU_QP_DELTA + 1,
            HEVC_CTX_CU_QP_DELTA + 1,
            HEVC_CTX_CU_QP_DELTA + 1,
            HEVC_CTX_CU_QP_DELTA + 1
        };
        d->is_cu_qp_delta_coded = 1;
        while (abs_val < 5) {
            bin = hevc_cabac_bin(&d->cabac,
                                 ctxs[abs_val]);
            if (!bin)
                break;
            abs_val++;
        }
        if (abs_val == 5)
            abs_val += hevc_cabac_eg(&d->cabac, 0);
        if (abs_val) {
            int sign = hevc_cabac_bypass(&d->cabac);
            d->cu_qp_delta = abs_val * (1 - 2 * sign);
        } else {
            d->cu_qp_delta = 0;
        }
        d->qp_y = hevc_wrap_qp(d, hevc_qp_pred(d, x, y) +
                               d->cu_qp_delta);
        d->qp_prev_reset = 0;
    }
}
/* QpY for a CU in a QG where cu_qp_delta syntax has
   not (yet) been decoded: CuQpDeltaVal is 0 for this
   CU; a later CU in the same QG may still code it. */
static void hevc_qp_no_delta(struct hevcdec *d, int x,
                             int y)
{
    if (d->pps_cur->cu_qp_delta &&
        !d->is_cu_qp_delta_coded) {
        d->qp_y = hevc_wrap_qp(d, hevc_qp_pred(d, x, y));
        d->qp_prev_reset = 0;
    }
}
static int hevc_intra_mode_derive(struct hevcdec *d,
                                  int x, int y, int rs,
                                  int prev_flag, int idx)
{
    int cand_a = 1, cand_b = 1;
    int list[3];
    if (x > 0 && hevc_blk_avail(d, x - 1, y, rs) &&
        d->blk_intra[hevc_blk_idx(x - 1, y)])
        cand_a = d->blk_intra_mode[hevc_blk_idx(x - 1, y)];
    if (y > 0 && hevc_blk_avail(d, x, y - 1, rs) &&
        d->blk_intra[hevc_blk_idx(x, y - 1)] &&
        !(y - 1 < (y / d->ctb_size) * d->ctb_size))
        cand_b = d->blk_intra_mode[hevc_blk_idx(x, y - 1)];
    if (cand_a == cand_b) {
        if (cand_a < 2) {
            list[0] = 0;
            list[1] = 1;
            list[2] = 26;
        } else {
            list[0] = cand_a;
            list[1] = 2 + ((cand_a + 29) % 32);
            list[2] = 2 + ((cand_a - 1) % 32);
        }
    } else {
        list[0] = cand_a;
        list[1] = cand_b;
        if (list[0] != 0 && list[1] != 0)
            list[2] = 0;
        else if (list[0] != 1 && list[1] != 1)
            list[2] = 1;
        else
            list[2] = 26;
    }
    if (prev_flag)
        return list[idx];
    {
        int i, mode = idx;
        /* sort list */
        for (i = 0; i < 2; i++) {
            int j;
            for (j = i + 1; j < 3; j++)
                if (list[i] > list[j]) {
                    int t = list[i];
                    list[i] = list[j];
                    list[j] = t;
                }
        }
        for (i = 0; i < 3; i++)
            if (mode >= list[i])
                mode++;
        return mode;
    }
}
static int hevc_chroma_mode_derive(struct hevcdec *d,
                                   int chroma_mode,
                                   int luma_mode)
{
    static const unsigned char table[4][5] = {
        { 34, 0, 0, 0, 0 },
        { 26, 34, 26, 26, 26 },
        { 10, 10, 34, 10, 10 },
        { 1, 1, 1, 34, 1 }
    };
    int col, mode_idx;
    if (chroma_mode == 4) {
        mode_idx = luma_mode;
    } else {
        col = luma_mode == 0 ? 0
              : luma_mode == 26 ? 1
              : luma_mode == 10 ? 2
              : luma_mode == 1 ? 3
                               : 4;
        mode_idx = table[chroma_mode][col];
    }
    if (d->sps_cur->chroma_format == 2) {
        /* 4:2:2 conversion: chroma block is tall,
           directions remap toward vertical */
        static const unsigned char conv[35] = {
            0, 1, 2, 2, 2, 2, 3, 5, 7, 8, 10, 12,
            13, 15, 17, 18, 19, 20, 21, 22, 23, 23,
            24, 24, 25, 25, 26, 27, 27, 28, 28, 29,
            29, 30, 31
        };
        mode_idx = conv[mode_idx];
    }
    return mode_idx;
}
/* current CU state for TU recursion.
   Chroma geometry: prediction block is
   size/SubWidthC x size/SubHeightC; residual is
   square log2_c = log2size (4:4:4) or log2size-1
   (4:2:0/4:2:2), with two stacked residual halves
   for 4:2:2.  At log2size==2 with subsampled
   chroma the chroma TU aggregates the 8x8 luma
   area and is coded at blk_idx==3. */
static void hevc_transform_unit(struct hevcdec *d,
                                int x, int y, int xbase,
                                int ybase, int log2size,
                                int depth, int blk_idx,
                                int cbf_luma,
                                const int *cbf_cb,
                                const int *cbf_cr, int rs)
{
    struct hevc_frame *f = &d->frames[d->cur];
    int size = 1 << log2size;
    int cf = d->sps_cur->chroma_format;
    int sub_w = hevc_sub_w(d), sub_h = hevc_sub_h(d);
    int do_chroma = log2size > 2 || cf == 3 ||
                    blk_idx == 3;
    int cx, cy, cw, ch, log2_c, halves, t;
    int qp_y_p = d->qp_y +
                 6 * (d->sps_cur->bit_depth_luma - 8);
    if (log2size > 2 || cf == 3) {
        cx = x / sub_w;
        cy = y / sub_h;
        cw = size / sub_w;
        ch = size / sub_h;
        log2_c = cf == 3 ? log2size : log2size - 1;
    } else {
        cx = xbase / sub_w;
        cy = ybase / sub_h;
        cw = 8 / sub_w;
        ch = 8 / sub_h;
        log2_c = 2;
    }
    halves = cf == 2 ? 2 : 1;
    /* 4:4:4 chroma PU matches luma PU: DM uses
       this TU's luma mode */
    int mode_c = d->cu_intra_mode_c;
    if (cf == 3 && d->cur_intra)
        mode_c = hevc_chroma_mode_derive(
            d,
            d->blk_chroma_mode[hevc_blk_idx(x, y)],
            d->blk_intra_mode[hevc_blk_idx(x, y)]);
    if (!cbf_luma && !cbf_cb[0] && !cbf_cb[1] &&
        !cbf_cr[0] && !cbf_cr[1]) {
        if (d->cur_intra) {
            int mode = d->blk_intra_mode[
                hevc_blk_idx(x, y)];
            hevc_intra_predict(d, f->y, HEVCDEC_MAXW,
                               x, y, size, size, mode,
                               0, rs);
            if (do_chroma) {
                hevc_intra_predict(
                    d, f->u, HEVCDEC_MAXW, cx, cy,
                    cw, ch, mode_c, 1, rs);
                hevc_intra_predict(
                    d, f->v, HEVCDEC_MAXW, cx, cy,
                    cw, ch, mode_c, 2, rs);
            }
        }
        return;
    }
    hevc_delta_qp(d, x, y);
    qp_y_p = d->qp_y +
             6 * (d->sps_cur->bit_depth_luma - 8);
    if (d->cur_intra) {
        int mode = d->blk_intra_mode[hevc_blk_idx(x, y)];
        hevc_intra_predict(d, f->y, HEVCDEC_MAXW, x, y,
                           size, size, mode, 0, rs);
    }
    if (cbf_luma) {
        int mode = d->cur_intra
                       ? d->blk_intra_mode[
                             hevc_blk_idx(x, y)]
                       : 0;
        int tskip = hevc_residual_coding(d, log2size, 0,
                                         mode);
#ifdef HEVC_DEBUG
        { int di, nz = 0;
          for (di = 0; di < size * size; di++)
              if (d->coeff[di]) nz++;
          fprintf(stderr, "  luma coeff nz %d dc %d tskip %d qp %d\n",
                  nz, d->coeff[0], tskip, d->qp_y); }
#endif
        hevc_add_residual(d, f->y, HEVCDEC_MAXW, x, y,
                          log2size, qp_y_p, 0, tskip,
                          d->cu_transquant_bypass,
                          d->coeff);
    }
    if (do_chroma) {
        int bd_off_c =
            6 * (d->sps_cur->bit_depth_chroma - 8);
        int qp_cb = hevc_chroma_qp(
                        d, d->qp_y,
                        d->slice.cb_qp_offset) +
                    bd_off_c;
        int qp_cr = hevc_chroma_qp(
                        d, d->qp_y,
                        d->slice.cr_qp_offset) +
                    bd_off_c;
        /* 4:2:2: chroma TU is two stacked square
           halves; intra prediction is per half, the
           second half predicting from the first
           half's reconstruction.  Residual syntax
           order is cb halves then cr halves, so
           prediction interleaves with residual
           decoding in that order. */
        int hh = cf == 2 ? ch / 2 : ch;
        if (d->cur_intra) {
            hevc_intra_predict(d, f->u, HEVCDEC_MAXW,
                               cx, cy, cw, hh,
                               mode_c, 1,
                               rs);
            hevc_intra_predict(d, f->v, HEVCDEC_MAXW,
                               cx, cy, cw, hh,
                               mode_c, 2,
                               rs);
        }
        for (t = 0; t < halves; t++) {
            if (t > 0 && d->cur_intra) {
                /* first half reconstruction is the
                   reference for the second half */
                int bx, by;
                for (by = y >> 2;
                     by < (y + size / 2) >> 2; by++)
                    for (bx = x >> 2;
                         bx < (x + size) >> 2; bx++)
                        d->blk_decoded[by * HEVC_GW +
                                       bx] = 1;
                hevc_intra_predict(
                    d, f->u, HEVCDEC_MAXW, cx,
                    cy + t * hh, cw, hh,
                    mode_c, 1, rs);
            }
            if (cbf_cb[t]) {
                int tskip = hevc_residual_coding(
                    d, log2_c, 1, mode_c);
                hevc_add_residual(
                    d, f->u, HEVCDEC_MAXW, cx,
                    cy + t * (1 << log2_c), log2_c,
                    qp_cb, 1, tskip,
                    d->cu_transquant_bypass,
                    d->coeff);
            }
        }
        for (t = 0; t < halves; t++) {
            if (t > 0 && d->cur_intra)
                hevc_intra_predict(
                    d, f->v, HEVCDEC_MAXW, cx,
                    cy + t * hh, cw, hh,
                    mode_c, 2, rs);
            if (cbf_cr[t]) {
                int tskip = hevc_residual_coding(
                    d, log2_c, 2, mode_c);
                hevc_add_residual(
                    d, f->v, HEVCDEC_MAXW, cx,
                    cy + t * (1 << log2_c), log2_c,
                    qp_cr, 2, tskip,
                    d->cu_transquant_bypass,
                    d->coeff);
            }
        }
    }
    (void)depth;
}
static void hevc_transform_tree(struct hevcdec *d, int x,
                                int y, int xbase,
                                int ybase, int log2size,
                                int depth, int blk_idx,
                                const int *parent_cbf_cb,
                                const int *parent_cbf_cr,
                                int max_depth,
                                int intra_split, int rs)
{
    const struct hevc_sps *sps = d->sps_cur;
    int split;
    int cbf_cb[2] = { 0, 0 }, cbf_cr[2] = { 0, 0 };
    if (log2size <= sps->log2_max_tb &&
        log2size > sps->log2_min_tb &&
        depth < max_depth &&
        !(intra_split && depth == 0)) {
        split = hevc_cabac_bin(
            &d->cabac,
            HEVC_CTX_SPLIT_TF + (5 - log2size));
    } else if (log2size > sps->log2_max_tb ||
               (intra_split && depth == 0)) {
        split = 1;
    } else {
        split = 0;
    }
    if (log2size > 2 || sps->chroma_format == 3) {
        /* 4:2:2: cbf is per stacked half when the
           TU does not split (or at log2==3, where
           the second half covers the bottom child
           TUs) */
        int second = sps->chroma_format == 2 &&
                     (!split || log2size == 3);
        if (depth == 0 || parent_cbf_cb[0])
            cbf_cb[0] = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_CBF_CHROMA + depth);
        if (second && (depth == 0 || parent_cbf_cb[1]))
            cbf_cb[1] = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_CBF_CHROMA + depth);
        if (depth == 0 || parent_cbf_cr[0])
            cbf_cr[0] = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_CBF_CHROMA + depth);
        if (second && (depth == 0 || parent_cbf_cr[1]))
            cbf_cr[1] = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_CBF_CHROMA + depth);
    } else {
        /* aggregate chroma TU at blkIdx 3: per-half
           cbf were read at the parent (log2==3)
           level and arrive as the parent pair */
        cbf_cb[0] = parent_cbf_cb[0];
        cbf_cb[1] = parent_cbf_cb[1];
        cbf_cr[0] = parent_cbf_cr[0];
        cbf_cr[1] = parent_cbf_cr[1];
    }
    if (split) {
        int half = 1 << (log2size - 1);
        int pcb[2], pcr[2];
        if (log2size == 3 &&
            sps->chroma_format == 2) {
            pcb[0] = cbf_cb[0];
            pcb[1] = cbf_cb[1];
            pcr[0] = cbf_cr[0];
            pcr[1] = cbf_cr[1];
        } else {
            pcb[0] = pcb[1] = cbf_cb[0];
            pcr[0] = pcr[1] = cbf_cr[0];
        }
        hevc_transform_tree(d, x, y, x, y, log2size - 1,
                            depth + 1, 0, pcb, pcr,
                            max_depth, intra_split, rs);
        hevc_transform_tree(d, x + half, y, x, y,
                            log2size - 1, depth + 1, 1,
                            pcb, pcr, max_depth,
                            intra_split, rs);
        hevc_transform_tree(d, x, y + half, x, y,
                            log2size - 1, depth + 1, 2,
                            pcb, pcr, max_depth,
                            intra_split, rs);
        hevc_transform_tree(d, x + half, y + half, x, y,
                            log2size - 1, depth + 1, 3,
                            pcb, pcr, max_depth,
                            intra_split, rs);
    } else {
        int cbf_luma;
        int size = 1 << log2size;
        int bx, by;
        if (d->cur_intra || depth != 0 || cbf_cb[0] ||
            cbf_cb[1] || cbf_cr[0] || cbf_cr[1])
            cbf_luma = hevc_cabac_bin(
                &d->cabac,
                HEVC_CTX_CBF_LUMA + (depth == 0 ? 1 : 0));
        else
            cbf_luma = 1;
        for (by = y >> 2; by < (y + size) >> 2; by++)
            for (bx = x >> 2; bx < (x + size) >> 2;
                 bx++) {
                int bi = by * HEVC_GW + bx;
                if (bx == (x >> 2))
                    d->blk_flags[bi] |= HEVC_BLK_TU_LEFT;
                if (by == (y >> 2))
                    d->blk_flags[bi] |= HEVC_BLK_TU_TOP;
                if (cbf_luma)
                    d->blk_flags[bi] |= HEVC_BLK_CBF;
                if (d->cu_transquant_bypass)
                    d->blk_flags[bi] |=
                        HEVC_BLK_TRANSQUANT;
            }
#ifdef HEVC_DEBUG
        fprintf(stderr, " TU %d,%d log2 %d depth %d "
                "cbf %d/%d%d/%d%d\n", x, y, log2size,
                depth, cbf_luma, cbf_cb[0], cbf_cb[1],
                cbf_cr[0], cbf_cr[1]);
#endif
        hevc_transform_unit(d, x, y, xbase, ybase,
                            log2size, depth, blk_idx,
                            cbf_luma, cbf_cb, cbf_cr,
                            rs);
        for (by = y >> 2; by < (y + size) >> 2; by++)
            for (bx = x >> 2; bx < (x + size) >> 2;
                 bx++)
                d->blk_decoded[by * HEVC_GW + bx] = 1;
    }
}

/* ---------- inter prediction ---------- */
/* neighbor motion availability: inside picture,
   same slice segment/tile, inter, and already
   decoded (or an earlier PU of the current CU) */
static int hevc_motion_avail(struct hevcdec *d,
                             int x, int y, int rs)
{
    int bi;
    if (!hevc_blk_avail(d, x, y, rs))
        return 0;
    bi = hevc_blk_idx(x, y);
    if (d->blk_pred[bi] != 1)
        return 0;
    if (d->blk_decoded[bi])
        return 1;
    /* earlier PU of current CU */
    if (x >= d->cu_x && y >= d->cu_y &&
        x < d->cu_x + (1 << d->cu_log2) &&
        y < d->cu_y + (1 << d->cu_log2))
        return 1;
    return 0;
}
static void hevc_pu_from_blk(struct hevcdec *d, int x,
                             int y,
                             struct hevc_pu_info *pu)
{
    int bi = hevc_blk_idx(x, y), l;
    pu->x = x; pu->y = y; pu->w = 0; pu->h = 0;
    pu->merge = 0;
    for (l = 0; l < 2; l++) {
        pu->ref_idx[l] = d->blk_ref[l][bi];
        pu->pred[l] = pu->ref_idx[l] >= 0;
        pu->mv[l][0] = d->blk_mv[l][bi][0];
        pu->mv[l][1] = d->blk_mv[l][bi][1];
    }
}
static int hevc_pu_same_motion(
    const struct hevc_pu_info *a,
    const struct hevc_pu_info *b,
    struct hevcdec *d)
{
    int l;
    for (l = 0; l < 2; l++) {
        if (a->pred[l] != b->pred[l])
            return 0;
        if (a->pred[l]) {
            if (d->slice.ref_poc[l][a->ref_idx[l]] !=
                d->slice.ref_poc[l][b->ref_idx[l]])
                return 0;
            if (a->mv[l][0] != b->mv[l][0] ||
                a->mv[l][1] != b->mv[l][1])
                return 0;
        }
    }
    return 1;
}
/* temporal candidate; list<0 means merge (both
   lists, refIdxCol=0), else AMVP for that list.
   Returns 1 if available, fills pu. */
static int hevc_temporal_cand(struct hevcdec *d,
                              int x, int y, int w,
                              int h, int list,
                              int ref_idx,
                              struct hevc_pu_info *pu)
{
    struct hevc_slice *sh = &d->slice;
    struct hevc_frame *col;
    int col_list, col_ref, l, tries;
    if (!sh->slice_temporal_mvp)
        return 0;
    col_list = sh->collocated_from_l0 ? 0 : 1;
    col_ref = sh->collocated_ref_idx;
    if (col_ref < 0 ||
        col_ref >= (col_list ? sh->num_ref_l1
                             : sh->num_ref_l0))
        return 0;
    col = &d->frames[sh->ref_list[col_list][col_ref]];
    for (tries = 0; tries < 2; tries++) {
        int cx, cy, bi, cl, cref, cmv[2];
        int col_poc_diff, cur_poc_diff;
        if (tries == 0) {
            cx = x + w;
            cy = y + h;
            if ((y >> d->sps_cur->log2_ctb) !=
                    (cy >> d->sps_cur->log2_ctb) ||
                cy >= d->pic_h || cx >= d->pic_w)
                continue;
        } else {
            cx = x + (w >> 1);
            cy = y + (h >> 1);
        }
        cx = (cx >> 4) << 4;
        cy = (cy >> 4) << 4;
        if (cx >= d->pic_w || cy >= d->pic_h)
            continue;
        bi = hevc_blk_idx(cx, cy);
        if (!(col->inter[bi] & 1))
            continue;
        /* pick collocated list */
        if (col->ref_idx[0][bi] < 0)
            cl = 1;
        else if (col->ref_idx[1][bi] < 0)
            cl = 0;
        else if (list >= 0) {
            /* NoBackwardPredFlag */
            int nb = 1, i, ll;
            for (ll = 0; ll < 2; ll++)
                for (i = 0; i < (ll ? sh->num_ref_l1
                                    : sh->num_ref_l0);
                     i++)
                    if (sh->ref_poc[ll][i] > sh->poc)
                        nb = 0;
            cl = nb ? list : sh->collocated_from_l0;
        } else {
            int nb = 1, i, ll;
            for (ll = 0; ll < 2; ll++)
                for (i = 0; i < (ll ? sh->num_ref_l1
                                    : sh->num_ref_l0);
                     i++)
                    if (sh->ref_poc[ll][i] > sh->poc)
                        nb = 0;
            cl = nb ? 0 : sh->collocated_from_l0;
        }
        cref = col->ref_idx[cl][bi];
        if (cref < 0)
            continue;
        cmv[0] = col->mv[cl][bi][0];
        cmv[1] = col->mv[cl][bi][1];
        col_poc_diff = col->poc -
                       col->ref_poc[cl][bi];
        pu->x = x; pu->y = y; pu->w = w; pu->h = h;
        pu->merge = 0;
        if (list >= 0) {
            int td, tb, tx, dsf, k;
            cur_poc_diff = sh->poc -
                sh->ref_poc[list][ref_idx];
            pu->pred[0] = pu->pred[1] = 0;
            pu->ref_idx[0] = pu->ref_idx[1] = -1;
            pu->mv[0][0] = pu->mv[0][1] = 0;
            pu->mv[1][0] = pu->mv[1][1] = 0;
            pu->pred[list] = 1;
            pu->ref_idx[list] = ref_idx;
            if (col_poc_diff == cur_poc_diff ||
                col_poc_diff == 0) {
                pu->mv[list][0] = cmv[0];
                pu->mv[list][1] = cmv[1];
            } else {
                td = hevc_clip3(-128, 127,
                                col_poc_diff);
                tb = hevc_clip3(-128, 127,
                                cur_poc_diff);
                tx = (16384 + (hevc_abs(td) >> 1)) / td;
                dsf = hevc_clip3(-4096, 4095,
                                 (tb * tx + 32) >> 6);
                for (k = 0; k < 2; k++) {
                    int v = dsf * cmv[k];
                    int s = v < 0 ? -1 : 1;
                    pu->mv[list][k] = hevc_clip3(
                        -32768, 32767,
                        s * ((hevc_abs(v) + 127) >> 8));
                }
            }
            return 1;
        }
        /* merge: both lists with refIdxCol = 0;
           collocated list is per target list when
           NoBackwardPredFlag (low delay), else the
           collocated_from_l0 flag as a list index;
           a single-list collocated PU serves both */
        for (l = 0; l < 2; l++) {
            int td, tb, tx, dsf, k, cll;
            pu->pred[l] = 0;
            pu->ref_idx[l] = -1;
            pu->mv[l][0] = pu->mv[l][1] = 0;
            if (sh->type == HEVC_SLICE_P && l == 1)
                continue;
            if ((l ? sh->num_ref_l1
                   : sh->num_ref_l0) < 1)
                continue;
            if (col->ref_idx[0][bi] < 0)
                cll = 1;
            else if (col->ref_idx[1][bi] < 0)
                cll = 0;
            else {
                int nb = 1, i, ll;
                for (ll = 0; ll < 2; ll++)
                    for (i = 0;
                         i < (ll ? sh->num_ref_l1
                                 : sh->num_ref_l0);
                         i++)
                        if (sh->ref_poc[ll][i] >
                            sh->poc)
                            nb = 0;
                cll = nb ? l
                         : sh->collocated_from_l0;
            }
            if (col->ref_idx[cll][bi] < 0)
                continue;
            cmv[0] = col->mv[cll][bi][0];
            cmv[1] = col->mv[cll][bi][1];
            col_poc_diff = col->poc -
                           col->ref_poc[cll][bi];
            cur_poc_diff = sh->poc -
                           sh->ref_poc[l][0];
            pu->pred[l] = 1;
            pu->ref_idx[l] = 0;
            if (col_poc_diff == cur_poc_diff ||
                col_poc_diff == 0) {
                pu->mv[l][0] = cmv[0];
                pu->mv[l][1] = cmv[1];
            } else {
                td = hevc_clip3(-128, 127,
                                col_poc_diff);
                tb = hevc_clip3(-128, 127,
                                cur_poc_diff);
                tx = (16384 + (hevc_abs(td) >> 1)) / td;
                dsf = hevc_clip3(-4096, 4095,
                                 (tb * tx + 32) >> 6);
                for (k = 0; k < 2; k++) {
                    int v = dsf * cmv[k];
                    int s = v < 0 ? -1 : 1;
                    pu->mv[l][k] = hevc_clip3(
                        -32768, 32767,
                        s * ((hevc_abs(v) + 127) >> 8));
                }
            }
        }
        if (!pu->pred[0] && !pu->pred[1])
            continue;
        return 1;
    }
    return 0;
}
/* merge candidate list; returns count.
   part_mode/part_idx for A1/B1 exclusion. */
static int hevc_merge_candidates2(
    struct hevcdec *d, int x, int y, int w, int h,
    int rs, int part_mode, int part_idx,
    struct hevc_pu_info *cand)
{
    static const int comb[12][2] = {
        {0,1},{1,0},{0,2},{2,0},{1,2},{2,1},
        {0,3},{3,0},{1,3},{3,1},{2,3},{3,2}
    };
    /* part modes: 0 2Nx2N 1 2NxN 2 Nx2N 3 NxN
       4 2NxnU 5 2NxnD 6 nLx2N 7 nRx2N */
    int max_cand = 5 -
        d->slice.five_minus_max_num_merge_cand;
    int level = d->pps_cur->log2_parallel_merge_level;
    int pos[5][2];
    int avail[5];
    struct hevc_pu_info sp[5];
    int n = 0, i, num_orig;
    pos[0][0] = x - 1;     pos[0][1] = y + h - 1;
    pos[1][0] = x + w - 1; pos[1][1] = y - 1;
    pos[2][0] = x + w;     pos[2][1] = y - 1;
    pos[3][0] = x - 1;     pos[3][1] = y + h;
    pos[4][0] = x - 1;     pos[4][1] = y - 1;
    for (i = 0; i < 5; i++) {
        avail[i] = hevc_motion_avail(
            d, pos[i][0], pos[i][1], rs);
        if (avail[i] && level > 2 &&
            (x >> level) == (pos[i][0] >> level) &&
            (y >> level) == (pos[i][1] >> level))
            avail[i] = 0;
        if (avail[i])
            hevc_pu_from_blk(d, pos[i][0],
                             pos[i][1], &sp[i]);
    }
    if (part_idx == 1 &&
        (part_mode == 2 || part_mode == 6 ||
         part_mode == 7))
        avail[0] = 0;
    if (part_idx == 1 &&
        (part_mode == 1 || part_mode == 4 ||
         part_mode == 5))
        avail[1] = 0;
    { int oa[5], oi;
      for (oi = 0; oi < 5; oi++) oa[oi] = avail[oi];
      if (oa[1] && oa[0] &&
          hevc_pu_same_motion(&sp[1], &sp[0], d))
          avail[1] = 0;
      if (oa[2] && oa[1] &&
          hevc_pu_same_motion(&sp[2], &sp[1], d))
          avail[2] = 0;
      if (oa[3] && oa[0] &&
          hevc_pu_same_motion(&sp[3], &sp[0], d))
          avail[3] = 0;
      if (oa[4] &&
          ((oa[0] &&
            hevc_pu_same_motion(&sp[4], &sp[0], d)) ||
           (oa[1] &&
            hevc_pu_same_motion(&sp[4], &sp[1], d))))
          avail[4] = 0;
      if (avail[0] + avail[1] + avail[2] +
              avail[3] >= 4)
          avail[4] = 0; }
    for (i = 0; i < 5 && n < max_cand; i++)
        if (avail[i]) {
            cand[n] = sp[i];
            cand[n].x = x; cand[n].y = y;
            cand[n].w = w; cand[n].h = h;
            n++;
        }
    if (n < max_cand &&
        hevc_temporal_cand(d, x, y, w, h, -1, 0,
                           &cand[n]))
        n++;
    num_orig = n;
    if (d->slice.type == HEVC_SLICE_B &&
        num_orig > 1 && num_orig < max_cand) {
        int ci;
        for (ci = 0; ci < 12 && n < max_cand; ci++) {
            int l0 = comb[ci][0], l1 = comb[ci][1];
            struct hevc_pu_info *c;
            if (l0 >= num_orig || l1 >= num_orig)
                continue;
            if (!cand[l0].pred[0] || !cand[l1].pred[1])
                continue;
            if (d->slice.ref_poc[0]
                    [cand[l0].ref_idx[0]] ==
                d->slice.ref_poc[1]
                    [cand[l1].ref_idx[1]] &&
                cand[l0].mv[0][0] ==
                    cand[l1].mv[1][0] &&
                cand[l0].mv[0][1] ==
                    cand[l1].mv[1][1])
                continue;
            c = &cand[n];
            c->x = x; c->y = y; c->w = w; c->h = h;
            c->merge = 0;
            c->pred[0] = 1;
            c->ref_idx[0] = cand[l0].ref_idx[0];
            c->mv[0][0] = cand[l0].mv[0][0];
            c->mv[0][1] = cand[l0].mv[0][1];
            c->pred[1] = 1;
            c->ref_idx[1] = cand[l1].ref_idx[1];
            c->mv[1][0] = cand[l1].mv[1][0];
            c->mv[1][1] = cand[l1].mv[1][1];
            n++;
        }
    }
    { int zero_idx = 0;
    while (n < max_cand) {
        struct hevc_pu_info *c = &cand[n];
        int l;
        c->x = x; c->y = y; c->w = w; c->h = h;
        c->merge = 0;
        for (l = 0; l < 2; l++) {
            int nr = l ? d->slice.num_ref_l1
                       : d->slice.num_ref_l0;
            c->pred[l] = 0;
            c->ref_idx[l] = -1;
            c->mv[l][0] = c->mv[l][1] = 0;
            if (d->slice.type == HEVC_SLICE_P &&
                l == 1)
                continue;
            if (nr < 1)
                continue;
            c->pred[l] = 1;
            c->ref_idx[l] = zero_idx < nr
                                ? zero_idx : 0;
        }
        zero_idx++;
        n++;
    } }
    return n;
}
static int hevc_merge_candidates(
    struct hevcdec *d, int x, int y, int w, int h,
    int rs, struct hevc_pu_info *cand)
{
    return hevc_merge_candidates2(d, x, y, w, h, rs,
                                  0, 0, cand);
}
/* AMVP: returns predictor via mvx/mvy */
static int hevc_amvp(struct hevcdec *d, int x, int y,
                     int w, int h, int list,
                     int ref_idx, int rs,
                     int mvp_flag, int *mvx,
                     int *mvy)
{
    struct hevc_slice *sh = &d->slice;
    int cand_mv[2][2];
    int avail_a = 0, avail_b = 0, is_scaled = 0;
    int a_pos[2][2], b_pos[3][2];
    int i, k, n = 0;
    int target_poc = sh->ref_poc[list][ref_idx];
    a_pos[0][0] = x - 1; a_pos[0][1] = y + h;
    a_pos[1][0] = x - 1; a_pos[1][1] = y + h - 1;
    b_pos[0][0] = x + w;     b_pos[0][1] = y - 1;
    b_pos[1][0] = x + w - 1; b_pos[1][1] = y - 1;
    b_pos[2][0] = x - 1;     b_pos[2][1] = y - 1;
    cand_mv[0][0] = cand_mv[0][1] = 0;
    cand_mv[1][0] = cand_mv[1][1] = 0;
    /* A: exact POC match first */
    for (i = 0; i < 2; i++) {
        int nx = a_pos[i][0], ny = a_pos[i][1], bi, l;
        if (!hevc_motion_avail(d, nx, ny, rs))
            continue;
        is_scaled = 1;
        if (avail_a)
            continue;
        bi = hevc_blk_idx(nx, ny);
        for (l = 0; l < 2; l++) {
            int rl = l == 0 ? list : 1 - list;
            if (d->blk_ref[rl][bi] >= 0 &&
                d->blk_ref_poc[rl][bi] == target_poc) {
                avail_a = 1;
                cand_mv[0][0] =
                    d->blk_mv[rl][bi][0];
                cand_mv[0][1] =
                    d->blk_mv[rl][bi][1];
                break;
            }
        }
    }
    if (!avail_a) {
        for (i = 0; i < 2 && !avail_a; i++) {
            int nx = a_pos[i][0], ny = a_pos[i][1];
            int bi, l;
            if (!hevc_motion_avail(d, nx, ny, rs))
                continue;
            bi = hevc_blk_idx(nx, ny);
            for (l = 0; l < 2; l++) {
                int rl = l == 0 ? list : 1 - list;
                int td, tb, tx, dsf;
                if (d->blk_ref[rl][bi] < 0)
                    continue;
                td = hevc_clip3(-128, 127,
                    sh->poc - d->blk_ref_poc[rl][bi]);
                tb = hevc_clip3(-128, 127,
                                sh->poc - target_poc);
                if (td == 0)
                    continue;
                tx = (16384 + (hevc_abs(td) >> 1)) / td;
                dsf = hevc_clip3(-4096, 4095,
                                 (tb * tx + 32) >> 6);
                avail_a = 1;
                for (k = 0; k < 2; k++) {
                    int v = dsf *
                            d->blk_mv[rl][bi][k];
                    int s = v < 0 ? -1 : 1;
                    cand_mv[0][k] = hevc_clip3(
                        -32768, 32767,
                        s * ((hevc_abs(v) + 127) >> 8));
                }
                break;
            }
        }
    }
    /* B: exact POC match */
    for (i = 0; i < 3 && !avail_b; i++) {
        int nx = b_pos[i][0], ny = b_pos[i][1], bi, l;
        if (!hevc_motion_avail(d, nx, ny, rs))
            continue;
        bi = hevc_blk_idx(nx, ny);
        for (l = 0; l < 2; l++) {
            int rl = l == 0 ? list : 1 - list;
            if (d->blk_ref[rl][bi] >= 0 &&
                d->blk_ref_poc[rl][bi] == target_poc) {
                avail_b = 1;
                cand_mv[1][0] =
                    d->blk_mv[rl][bi][0];
                cand_mv[1][1] =
                    d->blk_mv[rl][bi][1];
                break;
            }
        }
    }
    if (!is_scaled && avail_b) {
        avail_a = 1;
        cand_mv[0][0] = cand_mv[1][0];
        cand_mv[0][1] = cand_mv[1][1];
    }
    if (!is_scaled) {
        avail_b = 0;
        for (i = 0; i < 3 && !avail_b; i++) {
            int nx = b_pos[i][0], ny = b_pos[i][1];
            int bi, l;
            if (!hevc_motion_avail(d, nx, ny, rs))
                continue;
            bi = hevc_blk_idx(nx, ny);
            for (l = 0; l < 2; l++) {
                int rl = l == 0 ? list : 1 - list;
                int td, tb, tx, dsf;
                if (d->blk_ref[rl][bi] < 0)
                    continue;
                td = hevc_clip3(-128, 127,
                    sh->poc - d->blk_ref_poc[rl][bi]);
                tb = hevc_clip3(-128, 127,
                                sh->poc - target_poc);
                if (td == 0)
                    continue;
                tx = (16384 + (hevc_abs(td) >> 1)) / td;
                dsf = hevc_clip3(-4096, 4095,
                                 (tb * tx + 32) >> 6);
                avail_b = 1;
                for (k = 0; k < 2; k++) {
                    int v = dsf *
                            d->blk_mv[rl][bi][k];
                    int s = v < 0 ? -1 : 1;
                    cand_mv[1][k] = hevc_clip3(
                        -32768, 32767,
                        s * ((hevc_abs(v) + 127) >> 8));
                }
                break;
            }
        }
    }
    {
        int list_mv[2][2];
        if (avail_a) {
            list_mv[n][0] = cand_mv[0][0];
            list_mv[n][1] = cand_mv[0][1];
            n++;
            if (avail_b &&
                (cand_mv[0][0] != cand_mv[1][0] ||
                 cand_mv[0][1] != cand_mv[1][1])) {
                list_mv[n][0] = cand_mv[1][0];
                list_mv[n][1] = cand_mv[1][1];
                n++;
            }
        } else if (avail_b) {
            list_mv[n][0] = cand_mv[1][0];
            list_mv[n][1] = cand_mv[1][1];
            n++;
        }
        if (n < 2 && !(avail_a && avail_b &&
                       (cand_mv[0][0] !=
                            cand_mv[1][0] ||
                        cand_mv[0][1] !=
                            cand_mv[1][1]))) {
            struct hevc_pu_info tp;
            if (hevc_temporal_cand(d, x, y, w, h,
                                   list, ref_idx,
                                   &tp)) {
                list_mv[n][0] = tp.mv[list][0];
                list_mv[n][1] = tp.mv[list][1];
                n++;
            }
        }
        while (n < 2) {
            list_mv[n][0] = 0;
            list_mv[n][1] = 0;
            n++;
        }
        *mvx = list_mv[mvp_flag ? 1 : 0][0];
        *mvy = list_mv[mvp_flag ? 1 : 0][1];
    }
    return 0;
}
/* ---------- motion compensation ---------- */
static const signed char hevc_luma_filt[4][8] = {
    { 0, 0, 0, 64, 0, 0, 0, 0 },
    { -1, 4, -10, 58, 17, -5, 1, 0 },
    { -1, 4, -11, 40, 40, -11, 4, -1 },
    { 0, 1, -5, 17, 58, -10, 4, -1 }
};
static const signed char hevc_chroma_filt[8][4] = {
    { 0, 64, 0, 0 },   { -2, 58, 10, -2 },
    { -4, 54, 16, -2 }, { -6, 46, 28, -4 },
    { -4, 36, 36, -4 }, { -4, 28, 46, -6 },
    { -2, 16, 54, -4 }, { -2, 10, 58, -2 }
};
/* interpolate one plane into dst (int, <<6 scaled),
   dst stride = w.  chroma=0 luma quarter-pel,
   chroma=1 eighth-pel.  mv in luma quarter units
   for luma; chroma mv already eighth units. */
static void hevc_mc_plane(struct hevcdec *d,
                          const hevc_u16 *ref,
                          int ref_stride, int pic_w,
                          int pic_h, int x, int y,
                          int w, int h, int mvx,
                          int mvy, int chroma,
                          int *dst)
{
    int fx, fy, ix, iy, i, j, k;
    (void)d;
    if (!chroma) {
        ix = x + (mvx >> 2);
        iy = y + (mvy >> 2);
        fx = mvx & 3;
        fy = mvy & 3;
        if (fx == 0 && fy == 0) {
            for (j = 0; j < h; j++) {
                int sy = hevc_clip3(0, pic_h - 1,
                                    iy + j);
                for (i = 0; i < w; i++) {
                    int sx = hevc_clip3(0, pic_w - 1,
                                        ix + i);
                    dst[j * w + i] =
                        ref[sy * ref_stride + sx] << 6;
                }
            }
            return;
        }
        {
            /* horizontal pass into tmp rows */
            int tmp[64 * 72];
            int rows = h + 7;
            for (j = 0; j < rows; j++) {
                int sy = hevc_clip3(0, pic_h - 1,
                                    iy + j - 3);
                for (i = 0; i < w; i++) {
                    int acc = 0;
                    if (fx == 0) {
                        int sx = hevc_clip3(
                            0, pic_w - 1, ix + i);
                        acc = ref[sy * ref_stride +
                                  sx] << 6;
                    } else {
                        for (k = 0; k < 8; k++) {
                            int sx = hevc_clip3(
                                0, pic_w - 1,
                                ix + i + k - 3);
                            acc += hevc_luma_filt[fx][k] *
                                   ref[sy * ref_stride +
                                       sx];
                        }
                    }
                    tmp[j * w + i] = acc;
                }
            }
            for (j = 0; j < h; j++)
                for (i = 0; i < w; i++) {
                    int acc;
                    if (fy == 0)
                        acc = tmp[(j + 3) * w + i];
                    else {
                        acc = 0;
                        for (k = 0; k < 8; k++)
                            acc += hevc_luma_filt[fy][k] *
                                   tmp[(j + k) * w + i];
                        acc >>= 6;
                    }
                    dst[j * w + i] = acc;
                }
        }
    } else {
        ix = x + (mvx >> 3);
        iy = y + (mvy >> 3);
        fx = mvx & 7;
        fy = mvy & 7;
        if (fx == 0 && fy == 0) {
            for (j = 0; j < h; j++) {
                int sy = hevc_clip3(0, pic_h - 1,
                                    iy + j);
                for (i = 0; i < w; i++) {
                    int sx = hevc_clip3(0, pic_w - 1,
                                        ix + i);
                    dst[j * w + i] =
                        ref[sy * ref_stride + sx] << 6;
                }
            }
            return;
        }
        {
            int tmp[64 * 68]; /* 4:4:4 PU up to 64x64 */
            int rows = h + 3;
            for (j = 0; j < rows; j++) {
                int sy = hevc_clip3(0, pic_h - 1,
                                    iy + j - 1);
                for (i = 0; i < w; i++) {
                    int acc = 0;
                    if (fx == 0) {
                        int sx = hevc_clip3(
                            0, pic_w - 1, ix + i);
                        acc = ref[sy * ref_stride +
                                  sx] << 6;
                    } else {
                        for (k = 0; k < 4; k++) {
                            int sx = hevc_clip3(
                                0, pic_w - 1,
                                ix + i + k - 1);
                            acc +=
                                hevc_chroma_filt[fx][k] *
                                ref[sy * ref_stride +
                                    sx];
                        }
                    }
                    tmp[j * w + i] = acc;
                }
            }
            for (j = 0; j < h; j++)
                for (i = 0; i < w; i++) {
                    int acc;
                    if (fy == 0)
                        acc = tmp[(j + 1) * w + i];
                    else {
                        acc = 0;
                        for (k = 0; k < 4; k++)
                            acc +=
                                hevc_chroma_filt[fy][k] *
                                tmp[(j + k) * w + i];
                        acc >>= 6;
                    }
                    dst[j * w + i] = acc;
                }
        }
    }
}
static void hevc_mc_pu(struct hevcdec *d,
                       const struct hevc_pu_info *pu)
{
    struct hevc_frame *f = &d->frames[d->cur];
    struct hevc_slice *sh = &d->slice;
    int weighted = sh->type == HEVC_SLICE_P
                       ? d->pps_cur->weighted_pred
                       : d->pps_cur->weighted_bipred;
    int pred[2][64 * 64];
    int cidx;
    for (cidx = 0; cidx < 3; cidx++) {
        int sub_w = cidx ? hevc_sub_w(d) : 1;
        int sub_h = cidx ? hevc_sub_h(d) : 1;
        int w = pu->w / sub_w;
        int h = pu->h / sub_h;
        int x = pu->x / sub_w;
        int y = pu->y / sub_h;
        hevc_u16 *plane = cidx == 0 ? f->y
                          : cidx == 1 ? f->u : f->v;
        int stride = HEVCDEC_MAXW;
        int pw = d->pic_w / sub_w;
        int ph = d->pic_h / sub_h;
        int maxv = hevc_maxval(d, cidx);
        int l, i;
        for (l = 0; l < 2; l++) {
            struct hevc_frame *rf;
            const hevc_u16 *rp;
            int mvx, mvy;
            if (!pu->pred[l])
                continue;
            rf = &d->frames[sh->ref_list[l]
                                      [pu->ref_idx[l]]];
            rp = cidx == 0 ? rf->y
                 : cidx == 1 ? rf->u : rf->v;
            mvx = pu->mv[l][0];
            mvy = pu->mv[l][1];
            if (cidx) {
                /* luma quarter-pel -> chroma
                   eighth-pel: mvC = mv*2/Sub */
                hevc_mc_plane(d, rp, stride, pw, ph,
                              x, y, w, h,
                              mvx * 2 / sub_w,
                              mvy * 2 / sub_h,
                              1, pred[l]);
            } else {
                hevc_mc_plane(d, rp, stride, pw, ph,
                              x, y, w, h, mvx, mvy,
                              0, pred[l]);
            }
        }
        for (i = 0; i < w * h; i++) {
            int v;
            if (!weighted) {
                if (pu->pred[0] && pu->pred[1])
                    v = (pred[0][i] + pred[1][i] +
                         64) >> 7;
                else if (pu->pred[0])
                    v = (pred[0][i] + 32) >> 6;
                else
                    v = (pred[1][i] + 32) >> 6;
            } else {
                int log2wd, w0, w1, o0, o1;
                if (cidx == 0) {
                    log2wd =
                        sh->luma_log2_weight_denom + 6;
                    w0 = pu->pred[0]
                        ? sh->luma_weight[0]
                              [pu->ref_idx[0]] : 0;
                    w1 = pu->pred[1]
                        ? sh->luma_weight[1]
                              [pu->ref_idx[1]] : 0;
                    o0 = pu->pred[0]
                        ? sh->luma_offset[0]
                              [pu->ref_idx[0]] : 0;
                    o1 = pu->pred[1]
                        ? sh->luma_offset[1]
                              [pu->ref_idx[1]] : 0;
                } else {
                    log2wd =
                        sh->chroma_log2_weight_denom + 6;
                    w0 = pu->pred[0]
                        ? sh->chroma_weight[0]
                              [pu->ref_idx[0]]
                              [cidx - 1] : 0;
                    w1 = pu->pred[1]
                        ? sh->chroma_weight[1]
                              [pu->ref_idx[1]]
                              [cidx - 1] : 0;
                    o0 = pu->pred[0]
                        ? sh->chroma_offset[0]
                              [pu->ref_idx[0]]
                              [cidx - 1] : 0;
                    o1 = pu->pred[1]
                        ? sh->chroma_offset[1]
                              [pu->ref_idx[1]]
                              [cidx - 1] : 0;
                }
                if (pu->pred[0] && pu->pred[1])
                    v = (pred[0][i] * w0 +
                         pred[1][i] * w1 +
                         ((o0 + o1 + 1) << log2wd)) >>
                        (log2wd + 1);
                else if (pu->pred[0])
                    v = ((pred[0][i] * w0 +
                          (1 << (log2wd - 1))) >>
                         log2wd) + o0;
                else
                    v = ((pred[1][i] * w1 +
                          (1 << (log2wd - 1))) >>
                         log2wd) + o1;
            }
            plane[(y + i / w) * stride + x + i % w] =
                (hevc_u16)hevc_clip3(0, maxv, v);
        }
    }
}
/* store PU motion into blk maps */
static void hevc_store_pu(struct hevcdec *d,
                          const struct hevc_pu_info *pu)
{
    int bx, by, l;
    for (by = pu->y >> 2; by < (pu->y + pu->h) >> 2;
         by++)
        for (bx = pu->x >> 2;
             bx < (pu->x + pu->w) >> 2; bx++) {
            int bi = by * HEVC_GW + bx;
            d->blk_pred[bi] = 1;
            d->blk_intra[bi] = 0;
            d->blk_pu_x[bi] = (short)pu->x;
            d->blk_pu_y[bi] = (short)pu->y;
            d->blk_pu_w[bi] = (signed char)pu->w;
            d->blk_pu_h[bi] = (signed char)pu->h;
            for (l = 0; l < 2; l++) {
                d->blk_ref[l][bi] =
                    pu->pred[l]
                        ? (signed char)pu->ref_idx[l]
                        : -1;
                d->blk_mv[l][bi][0] =
                    (short)pu->mv[l][0];
                d->blk_mv[l][bi][1] =
                    (short)pu->mv[l][1];
                d->blk_ref_poc[l][bi] =
                    pu->pred[l]
                        ? (short)d->slice.ref_poc[l]
                              [pu->ref_idx[l]]
                        : 0;
            }
        }
}
/* ---------- prediction unit syntax ---------- */
static int hevc_prediction_unit(
    struct hevcdec *d, int x, int y, int w, int h,
    int rs, int part_mode, int part_idx,
    int is_skip)
{
    struct hevc_slice *sh = &d->slice;
    struct hevc_pu_info pu;
    int max_merge = 5 - sh->five_minus_max_num_merge_cand;
    { int zi; char *zp = (char *)&pu;
      for (zi = 0; zi < (int)sizeof(pu); zi++)
          zp[zi] = 0; }
    pu.x = x; pu.y = y; pu.w = w; pu.h = h;
    pu.ref_idx[0] = pu.ref_idx[1] = -1;
    if (is_skip ||
        hevc_cabac_bin(&d->cabac, HEVC_CTX_MERGE_FLAG)) {
        struct hevc_pu_info cand[5];
        int idx = 0, n;
        if (max_merge > 1) {
            int ctxs[1];
            ctxs[0] = HEVC_CTX_MERGE_IDX;
            idx = hevc_cabac_tu(d, max_merge - 1,
                                ctxs, 1);
        }
        n = hevc_merge_candidates2(d, x, y, w, h, rs,
                                   part_mode, part_idx,
                                   cand);
#ifdef HEVC_DEBUG
        fprintf(stderr,
                " MERGE poc %d %d,%d idx %d n %d cand",
                d->pic_poc, x, y, idx, n);
        { int ci; for (ci = 0; ci < n; ci++)
            fprintf(stderr,
                    " [%d %d,%d/%d,%d r%d/%d]",
                    cand[ci].pred[0] + 2*cand[ci].pred[1],
                    cand[ci].mv[0][0], cand[ci].mv[0][1],
                    cand[ci].mv[1][0], cand[ci].mv[1][1],
                    cand[ci].ref_idx[0],
                    cand[ci].ref_idx[1]); }
        fprintf(stderr, "\n");
#endif
        if (idx >= n)
            idx = n - 1;
        pu = cand[idx];
        pu.x = x; pu.y = y; pu.w = w; pu.h = h;
        pu.merge = 1;
        if (w + h == 12 && pu.pred[0] && pu.pred[1]) {
            pu.pred[1] = 0;
            pu.ref_idx[1] = -1;
        }
    } else {
        int pred_idc; /* 0 L0, 1 L1, 2 BI */
        int l;
        if (sh->type == HEVC_SLICE_P)
            pred_idc = 0;
        else if (w + h == 12) {
            int b = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_INTER_PRED_IDC + 4);
            pred_idc = b ? 1 : 0;
        } else {
            int b0 = hevc_cabac_bin(
                &d->cabac,
                HEVC_CTX_INTER_PRED_IDC +
                    d->sps_cur->log2_ctb -
                    d->cu_log2);
            if (b0)
                pred_idc = 2;
            else {
                int b1 = hevc_cabac_bin(
                    &d->cabac,
                    HEVC_CTX_INTER_PRED_IDC + 4);
                pred_idc = b1 ? 1 : 0;
            }
        }
        for (l = 0; l < 2; l++) {
            int num_ref = l ? sh->num_ref_l1
                            : sh->num_ref_l0;
            int ref_idx = 0, mvx, mvy, mvp_flag;
            int mvd[2] = { 0, 0 };
            if (pred_idc != 2 && pred_idc != l)
                continue;
            if (num_ref > 1) {
                int ctxs[2];
                /* ref_idx_l0/l1 share contexts */
                ctxs[0] = HEVC_CTX_REF_IDX_L0;
                ctxs[1] = ctxs[0] + 1;
                ref_idx = hevc_cabac_tu(
                    d, num_ref - 1, ctxs, 2);
            }
            if (!(l == 1 && sh->mvd_l1_zero &&
                  pred_idc == 2)) {
                int g0[2], g1[2] = { 0, 0 }, k;
                for (k = 0; k < 2; k++)
                    g0[k] = hevc_cabac_bin(
                        &d->cabac,
                        HEVC_CTX_MVD_GT0);
                for (k = 0; k < 2; k++)
                    if (g0[k])
                        g1[k] = hevc_cabac_bin(
                            &d->cabac,
                            HEVC_CTX_MVD_GT1 + 1);
                for (k = 0; k < 2; k++)
                    if (g0[k]) {
                        int v = 1;
                        if (g1[k])
                            v = 2 + hevc_cabac_eg(
                                        &d->cabac, 1);
                        if (hevc_cabac_bypass(
                                &d->cabac))
                            v = -v;
                        mvd[k] = v;
                    }
            }
            mvp_flag = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_MVP_LX);
            hevc_amvp(d, x, y, w, h, l, ref_idx, rs,
                      mvp_flag, &mvx, &mvy);
            pu.pred[l] = 1;
            pu.ref_idx[l] = ref_idx;
            pu.mv[l][0] = mvx + mvd[0];
            pu.mv[l][1] = mvy + mvd[1];
        }
    }
#ifdef HEVC_DEBUG
    fprintf(stderr,
            " PU poc %d %d,%d %dx%d merge %d pred %d/%d ref %d/%d mv %d,%d / %d,%d\n",
            d->pic_poc, pu.x, pu.y, pu.w, pu.h,
            pu.merge, pu.pred[0], pu.pred[1],
            pu.ref_idx[0], pu.ref_idx[1],
            pu.mv[0][0], pu.mv[0][1],
            pu.mv[1][0], pu.mv[1][1]);
#endif
    hevc_store_pu(d, &pu);
    hevc_mc_pu(d, &pu);
    return pu.merge;
}
/* ---------- coding unit ---------- */
/* part modes: 0 2Nx2N 1 2NxN 2 Nx2N 3 NxN
   4 2NxnU 5 2NxnD 6 nLx2N 7 nRx2N */
static int hevc_part_mode_parse(struct hevcdec *d,
                                int intra, int log2size)
{
    int b;
    if (intra) {
        /* part_mode present only at MinCbLog2SizeY
           for intra; otherwise inferred 2Nx2N */
        if (log2size > d->sps_cur->log2_min_cb)
            return 0;
        b = hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_PART_MODE);
        return b ? 0 : 3;
    }
    if (log2size > d->sps_cur->log2_min_cb) {
        b = hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_PART_MODE);
        if (b)
            return 0;
        if (!d->sps_cur->amp_enabled) {
            b = hevc_cabac_bin(&d->cabac,
                               HEVC_CTX_PART_MODE + 1);
            return b ? 1 : 2;
        }
        b = hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_PART_MODE + 1);
        if (b) {
            b = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_PART_MODE + 3);
            if (b)
                return 1;
            b = hevc_cabac_bypass(&d->cabac);
            return b ? 5 : 4;
        }
        b = hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_PART_MODE + 3);
        if (b)
            return 2;
        b = hevc_cabac_bypass(&d->cabac);
        return b ? 7 : 6;
    }
    /* min CB size: 2Nx2N=1, 2NxN=01, Nx2N=00
       (log2==3) or 001, NxN=000 (log2>3) */
    b = hevc_cabac_bin(&d->cabac,
                       HEVC_CTX_PART_MODE);
    if (b)
        return 0;
    b = hevc_cabac_bin(&d->cabac,
                       HEVC_CTX_PART_MODE + 1);
    if (b)
        return 1;
    if (log2size == 3)
        return 2;
    b = hevc_cabac_bin(&d->cabac,
                       HEVC_CTX_PART_MODE + 2);
    return b ? 2 : 3;
}
static void hevc_coding_unit(struct hevcdec *d, int x,
                             int y, int log2size,
                             int rs)
{
    const struct hevc_sps *sps = d->sps_cur;
    const struct hevc_pps *pps = d->pps_cur;
    int size = 1 << log2size;
    int intra, part_mode = 0, bx, by;
    d->cu_x = x;
    d->cu_y = y;
    d->cu_log2 = log2size;
    d->cu_transquant_bypass = 0;
    if (pps->transquant_bypass)
        d->cu_transquant_bypass = hevc_cabac_bin(
            &d->cabac, HEVC_CTX_TRANSQUANT);
    if (d->slice.type != HEVC_SLICE_I) {
        int ctx = 0;
        if (x > 0 && hevc_blk_avail(d, x - 1, y, rs) &&
            (d->blk_flags[hevc_blk_idx(x - 1, y)] &
             HEVC_BF_SKIP))
            ctx++;
        if (y > 0 && hevc_blk_avail(d, x, y - 1, rs) &&
            (d->blk_flags[hevc_blk_idx(x, y - 1)] &
             HEVC_BF_SKIP))
            ctx++;
        if (hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_SKIP + ctx)) {
            /* skip CU */
            hevc_qp_no_delta(d, x, y);
            for (by = y >> 2; by < (y + size) >> 2;
                 by++)
                for (bx = x >> 2;
                     bx < (x + size) >> 2; bx++) {
                    int bi = by * HEVC_GW + bx;
                    d->blk_flags[bi] |= HEVC_BF_SKIP;
                    d->blk_depth[bi] =
                        (signed char)(sps->log2_ctb -
                                      log2size);
                    d->blk_qp[bi] =
                        (signed char)d->qp_y;
                }
            hevc_set_blk(d, x, y, size, size);
            d->cur_intra = 0;
            hevc_prediction_unit(d, x, y, size, size,
                                 rs, 0, 0, 1);
            for (by = y >> 2; by < (y + size) >> 2;
                 by++)
                for (bx = x >> 2;
                     bx < (x + size) >> 2; bx++)
                    d->blk_decoded[by * HEVC_GW + bx] =
                        1;
            d->last_qp = d->qp_y;
            return;
        }
    }
    if (d->slice.type == HEVC_SLICE_I)
        intra = 1;
    else
        intra = hevc_cabac_bin(&d->cabac,
                               HEVC_CTX_PRED_MODE);
    d->cur_intra = intra;
    part_mode = hevc_part_mode_parse(d, intra,
                                     log2size);
    /* PCM check */
    if (intra && sps->pcm_enabled &&
        log2size >= sps->pcm_log2_min &&
        log2size <= sps->pcm_log2_max) {
        if (hevc_cabac_bin(&d->cabac,
                           HEVC_CTX_PCM_FLAG)) {
            d->err = -2; /* PCM unsupported */
            return;
        }
    }
    for (by = y >> 2; by < (y + size) >> 2; by++)
        for (bx = x >> 2; bx < (x + size) >> 2;
             bx++) {
            int bi = by * HEVC_GW + bx;
            d->blk_depth[bi] =
                (signed char)(sps->log2_ctb - log2size);
            d->blk_pred[bi] = intra ? 0 : 1;
            d->blk_intra[bi] = (signed char)intra;
        }
    hevc_set_blk(d, x, y, size, size);
    if (intra) {
        int npu = part_mode == 3 ? 4 : 1;
        int pus = part_mode == 3 ? size / 2 : size;
        int prev[4], idx[4], i;
        int chroma_mode;
        for (i = 0; i < npu; i++)
            prev[i] = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_PREV_INTRA);
        for (i = 0; i < npu; i++) {
            if (prev[i]) {
                int ctxs[1];
                ctxs[0] = -1; /* mpm_idx: bypass bins */
                idx[i] = hevc_cabac_tu(d, 2, ctxs, 1);
            } else {
                idx[i] = hevc_cabac_bypass_bits(
                    &d->cabac, 5);
            }
        }
        {
            /* 4:4:4: intra_chroma_pred_mode is
               signalled per PB; otherwise once */
            int ncm = d->sps_cur->chroma_format == 3
                          ? npu
                          : 1;
            int cm_i;
            chroma_mode = 4;
            for (cm_i = 0; cm_i < ncm; cm_i++) {
                int b0 = hevc_cabac_bin(
                    &d->cabac, HEVC_CTX_INTRA_CHROMA);
                int cm = !b0
                             ? 4
                             : hevc_cabac_bypass_bits(
                                   &d->cabac, 2);
                if (cm_i == 0)
                    chroma_mode = cm;
                if (ncm > 1) {
                    int px = x + (cm_i & 1) * pus;
                    int py = y + (cm_i >> 1) * pus;
                    int bx, by;
                    for (by = py >> 2;
                         by < (py + pus) >> 2; by++)
                        for (bx = px >> 2;
                             bx < (px + pus) >> 2;
                             bx++)
                            d->blk_chroma_mode
                                [by * HEVC_GW + bx] =
                                (hevc_i8)cm;
                }
            }
        }
        for (i = 0; i < npu; i++) {
            int px = x + (i & 1) * pus;
            int py = y + (i >> 1) * pus;
            int mode = hevc_intra_mode_derive(
                d, px, py, rs, prev[i], idx[i]);
            for (by = py >> 2; by < (py + pus) >> 2;
                 by++)
                for (bx = px >> 2;
                     bx < (px + pus) >> 2; bx++) {
                    int bi = by * HEVC_GW + bx;
                    d->blk_intra_mode[bi] =
                        (signed char)mode;
                    if (npu == 1)
                        d->blk_chroma_mode[bi] =
                            (hevc_i8)chroma_mode;
                    d->blk_pu_x[bi] = (short)px;
                    d->blk_pu_y[bi] = (short)py;
                    d->blk_pu_w[bi] =
                        (signed char)pus;
                    d->blk_pu_h[bi] =
                        (signed char)pus;
                    d->blk_ref[0][bi] = -1;
                    d->blk_ref[1][bi] = -1;
                }
#ifdef HEVC_DEBUG
            fprintf(stderr,
                    " INTRA %d,%d size %d mode %d prev %d idx %d chroma %d\n",
                    px, py, pus, mode, prev[i],
                    idx[i], chroma_mode);
#endif
            if (i == 0) {
                d->cu_chroma_mode_raw = chroma_mode;
                d->cu_intra_mode_c =
                    hevc_chroma_mode_derive(d, chroma_mode,
                                            mode);
            }
        }
    } else {
        /* inter partitions */
        int pu_rect[4][4];
        int npu = 1, i;
        switch (part_mode) {
        case 0:
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size;
            pu_rect[0][3] = size;
            break;
        case 1:
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size;
            pu_rect[0][3] = size / 2;
            pu_rect[1][0] = x;
            pu_rect[1][1] = y + size / 2;
            pu_rect[1][2] = size;
            pu_rect[1][3] = size / 2;
            break;
        case 2:
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size / 2;
            pu_rect[0][3] = size;
            pu_rect[1][0] = x + size / 2;
            pu_rect[1][1] = y;
            pu_rect[1][2] = size / 2;
            pu_rect[1][3] = size;
            break;
        case 3:
            npu = 4;
            for (i = 0; i < 4; i++) {
                pu_rect[i][0] = x + (i & 1) * size / 2;
                pu_rect[i][1] = y + (i >> 1) * size / 2;
                pu_rect[i][2] = size / 2;
                pu_rect[i][3] = size / 2;
            }
            break;
        case 4:
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size;
            pu_rect[0][3] = size / 4;
            pu_rect[1][0] = x;
            pu_rect[1][1] = y + size / 4;
            pu_rect[1][2] = size;
            pu_rect[1][3] = size * 3 / 4;
            break;
        case 5:
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size;
            pu_rect[0][3] = size * 3 / 4;
            pu_rect[1][0] = x;
            pu_rect[1][1] = y + size * 3 / 4;
            pu_rect[1][2] = size;
            pu_rect[1][3] = size / 4;
            break;
        case 6:
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size / 4;
            pu_rect[0][3] = size;
            pu_rect[1][0] = x + size / 4;
            pu_rect[1][1] = y;
            pu_rect[1][2] = size * 3 / 4;
            pu_rect[1][3] = size;
            break;
        default: /* 7 */
            npu = 2;
            pu_rect[0][0] = x; pu_rect[0][1] = y;
            pu_rect[0][2] = size * 3 / 4;
            pu_rect[0][3] = size;
            pu_rect[1][0] = x + size * 3 / 4;
            pu_rect[1][1] = y;
            pu_rect[1][2] = size / 4;
            pu_rect[1][3] = size;
            break;
        }
        for (i = 0; i < npu; i++) {
            int mg = hevc_prediction_unit(
                d, pu_rect[i][0], pu_rect[i][1],
                pu_rect[i][2], pu_rect[i][3], rs,
                part_mode, i, 0);
            if (i == 0)
                d->cu_merge_flag = mg;
        }
    }
    /* residual */
    {
        int rqt_root = 1;
        int max_depth;
        /* rqt_root_cbf absent (inferred 1) for intra
           and merge 2Nx2N */
        if (!intra &&
            !(part_mode == 0 && d->cu_merge_flag))
            rqt_root = hevc_cabac_bin(
                &d->cabac, HEVC_CTX_NO_RESIDUAL);
    #ifdef HEVC_DEBUG
    fprintf(stderr, "CU %d,%d log2 %d intra %d part %d "
            "rqt %d qp %d\n", x, y, log2size, intra,
            part_mode, rqt_root, d->qp_y);
#endif
        if (rqt_root) {
            max_depth = intra
                ? sps->max_tu_depth_intra +
                      (part_mode == 3 ? 1 : 0)
                : sps->max_tu_depth_inter;
            {
            static const int zero_cbf[2] = { 0, 0 };
            hevc_transform_tree(d, x, y, x, y, log2size,
                                0, 0, zero_cbf,
                                zero_cbf,
                                max_depth,
                                part_mode == 3 && intra,
                                rs);
            }
        } else {
            for (by = y >> 2; by < (y + size) >> 2;
                 by++)
                for (bx = x >> 2;
                     bx < (x + size) >> 2; bx++)
                    d->blk_decoded[by * HEVC_GW + bx] =
                        1;
        }
    }
    /* QP bookkeeping */
    hevc_qp_no_delta(d, x, y);
    for (by = y >> 2; by < (y + size) >> 2; by++)
        for (bx = x >> 2; bx < (x + size) >> 2;
             bx++)
            d->blk_qp[by * HEVC_GW + bx] =
                (signed char)d->qp_y;
    d->last_qp = d->qp_y;
}
static void hevc_coding_quadtree(struct hevcdec *d,
                                 int x, int y,
                                 int log2size, int depth,
                                 int rs)
{
    const struct hevc_sps *sps = d->sps_cur;
    int size = 1 << log2size;
    int split;
    if (x >= d->pic_w || y >= d->pic_h)
        return;
    if (d->pps_cur->cu_qp_delta &&
        log2size >= sps->log2_ctb -
                        d->pps_cur
                            ->diff_cu_qp_delta_depth) {
        d->is_cu_qp_delta_coded = 0;
        d->cu_qp_delta = 0;
    }
    if (x + size <= d->pic_w && y + size <= d->pic_h &&
        log2size > sps->log2_min_cb) {
        int ctx = 0;
        if (x > 0 && hevc_blk_avail(d, x - 1, y, rs) &&
            d->blk_depth[hevc_blk_idx(x - 1, y)] >
                depth)
            ctx++;
        if (y > 0 && hevc_blk_avail(d, x, y - 1, rs) &&
            d->blk_depth[hevc_blk_idx(x, y - 1)] >
                depth)
            ctx++;
        split = hevc_cabac_bin(&d->cabac,
                               HEVC_CTX_SPLIT_CU + ctx);
    } else {
        split = log2size > sps->log2_min_cb;
    }
    if (split) {
        int half = size / 2;
        hevc_coding_quadtree(d, x, y, log2size - 1,
                             depth + 1, rs);
        hevc_coding_quadtree(d, x + half, y,
                             log2size - 1, depth + 1,
                             rs);
        hevc_coding_quadtree(d, x, y + half,
                             log2size - 1, depth + 1,
                             rs);
        hevc_coding_quadtree(d, x + half, y + half,
                             log2size - 1, depth + 1,
                             rs);
    } else {
        hevc_coding_unit(d, x, y, log2size, rs);
    }
}
/* ---------- SAO syntax ---------- */
/* sao_type/sao_eo indexed [0]=luma [1]=chroma;
   sao_offset/sao_band indexed by cIdx 0,1,2 */
static void hevc_sao_parse(struct hevcdec *d, int rs)
{
    int rx = rs % d->ctb_w;
    int ry = rs / d->ctb_w;
    int merge_left = 0, merge_up = 0, cidx;
    if (!d->slice.sao_luma && !d->slice.sao_chroma) {
        d->sao_type[0][rs] = 0;
        d->sao_type[1][rs] = 0;
        return;
    }
    if (rx > 0 &&
        d->ctb_slice[rs - 1] == d->ctb_slice[rs] &&
        d->ctb_tile[rs - 1] == d->ctb_tile[rs])
        merge_left = hevc_cabac_bin(
            &d->cabac, HEVC_CTX_SAO_MERGE);
    if (ry > 0 && !merge_left &&
        d->ctb_slice[rs - d->ctb_w] ==
            d->ctb_slice[rs] &&
        d->ctb_tile[rs - d->ctb_w] ==
            d->ctb_tile[rs])
        merge_up = hevc_cabac_bin(&d->cabac,
                                  HEVC_CTX_SAO_MERGE);
    if (merge_left || merge_up) {
        int src = merge_left ? rs - 1 : rs - d->ctb_w;
        int i;
        for (cidx = 0; cidx < 2; cidx++) {
            d->sao_type[cidx][rs] =
                d->sao_type[cidx][src];
            d->sao_eo[cidx][rs] = d->sao_eo[cidx][src];
        }
        for (cidx = 0; cidx < 3; cidx++) {
            d->sao_band[cidx][rs] =
                d->sao_band[cidx][src];
            for (i = 0; i < 4; i++)
                d->sao_offset[cidx][rs][i] =
                    d->sao_offset[cidx][src][i];
        }
        return;
    }
    for (cidx = 0; cidx < 3; cidx++) {
        int type = 0, i;
        if (cidx == 0 && d->slice.sao_luma) {
            int ctxs[1];
            ctxs[0] = HEVC_CTX_SAO_TYPE;
            type = hevc_cabac_tu(d, 2, ctxs, 1);
            d->sao_type[0][rs] = (signed char)type;
        } else if (cidx == 1 && d->slice.sao_chroma) {
            int ctxs[1];
            ctxs[0] = HEVC_CTX_SAO_TYPE;
            type = hevc_cabac_tu(d, 2, ctxs, 1);
            d->sao_type[1][rs] = (signed char)type;
        } else if (cidx == 2) {
            type = d->slice.sao_chroma
                       ? d->sao_type[1][rs] : 0;
        } else {
            d->sao_type[cidx][rs] = 0;
        }
        for (i = 0; i < 4; i++)
            d->sao_offset[cidx][rs][i] = 0;
        if (type != 0) {
            int abs_off[4];
            int bd = hevc_bd(d, cidx);
            int cmax = (1 << ((bd < 10 ? bd : 10) -
                              5)) - 1;
            int oshift = bd - (bd < 10 ? bd : 10) +
                         (cidx
                              ? d->pps_cur
                                    ->sao_scale_chroma
                              : d->pps_cur
                                    ->sao_scale_luma);
            for (i = 0; i < 4; i++)
                abs_off[i] =
                    hevc_cabac_tu(d, cmax, 0, 0) <<
                    oshift;
            if (type == 1) { /* band */
                for (i = 0; i < 4; i++) {
                    int sign = 0;
                    if (abs_off[i])
                        sign = hevc_cabac_bypass(
                            &d->cabac);
                    d->sao_offset[cidx][rs][i] =
                        (hevc_i16)(sign ? -abs_off[i]
                                        : abs_off[i]);
                }
                d->sao_band[cidx][rs] =
                    (signed char)hevc_cabac_bypass_bits(
                        &d->cabac, 5);
            } else { /* edge */
                static const signed char eo_sign[4] = {
                    1, 1, -1, -1
                };
                for (i = 0; i < 4; i++)
                    d->sao_offset[cidx][rs][i] =
                        (hevc_i16)(eo_sign[i] *
                                   abs_off[i]);
                if (cidx < 2)
                    d->sao_eo[cidx][rs] =
                        (signed char)
                            hevc_cabac_bypass_bits(
                                &d->cabac, 2);
            }
        }
    }
}

/* ---------- deblocking filter ---------- */
static int hevc_bs_motion(struct hevcdec *d, int pb,
                          int qb)
{
    int p_pred[2], q_pred[2], p_poc[2], q_poc[2];
    int p_mv[2][2], q_mv[2][2];
    int np = 0, nq = 0, l, i, j;
    for (l = 0; l < 2; l++) {
        p_pred[l] = d->blk_ref[l][pb] >= 0;
        q_pred[l] = d->blk_ref[l][qb] >= 0;
        p_poc[l] = d->blk_ref_poc[l][pb];
        q_poc[l] = d->blk_ref_poc[l][qb];
        p_mv[l][0] = d->blk_mv[l][pb][0];
        p_mv[l][1] = d->blk_mv[l][pb][1];
        q_mv[l][0] = d->blk_mv[l][qb][0];
        q_mv[l][1] = d->blk_mv[l][qb][1];
        np += p_pred[l];
        nq += q_pred[l];
    }
    if (np != nq)
        return 1;
    /* different reference picture sets */
    {
        int pp[2], qq[2], npp = 0, nqq = 0;
        for (l = 0; l < 2; l++) {
            if (p_pred[l])
                pp[npp++] = p_poc[l];
            if (q_pred[l])
                qq[nqq++] = q_poc[l];
        }
        if (npp == 2 && pp[0] > pp[1]) {
            int t = pp[0]; pp[0] = pp[1]; pp[1] = t;
        }
        if (nqq == 2 && qq[0] > qq[1]) {
            int t = qq[0]; qq[0] = qq[1]; qq[1] = t;
        }
        for (i = 0; i < npp; i++)
            if (pp[i] != qq[i])
                return 1;
    }
    if (np == 1) {
        int pl = p_pred[0] ? 0 : 1;
        int ql = q_pred[0] ? 0 : 1;
        if (hevc_abs(p_mv[pl][0] - q_mv[ql][0]) >= 4 ||
            hevc_abs(p_mv[pl][1] - q_mv[ql][1]) >= 4)
            return 1;
        return 0;
    }
    if (np == 2) {
        if (p_poc[0] != p_poc[1]) {
            /* match by reference picture */
            for (i = 0; i < 2; i++)
                for (j = 0; j < 2; j++)
                    if (p_poc[i] == q_poc[j] &&
                        (hevc_abs(p_mv[i][0] -
                                  q_mv[j][0]) >= 4 ||
                         hevc_abs(p_mv[i][1] -
                                  q_mv[j][1]) >= 4))
                        return 1;
            return 0;
        }
        /* same ref both lists both sides */
        if ((hevc_abs(p_mv[0][0] - q_mv[0][0]) >= 4 ||
             hevc_abs(p_mv[0][1] - q_mv[0][1]) >= 4 ||
             hevc_abs(p_mv[1][0] - q_mv[1][0]) >= 4 ||
             hevc_abs(p_mv[1][1] - q_mv[1][1]) >= 4) &&
            (hevc_abs(p_mv[0][0] - q_mv[1][0]) >= 4 ||
             hevc_abs(p_mv[0][1] - q_mv[1][1]) >= 4 ||
             hevc_abs(p_mv[1][0] - q_mv[0][0]) >= 4 ||
             hevc_abs(p_mv[1][1] - q_mv[0][1]) >= 4))
            return 1;
        return 0;
    }
    return 0;
}
/* bS for edge at (x,y), vertical if ver; q block is
   (x,y), p block is left/top neighbor */
static int hevc_edge_bs(struct hevcdec *d, int x,
                        int y, int ver)
{
    int qb = hevc_blk_idx(x, y);
    int pb = ver ? hevc_blk_idx(x - 1, y)
                 : hevc_blk_idx(x, y - 1);
    int edge_flag, tu_edge;
    int rs_q, rs_p;
    if (ver) {
        tu_edge = (d->blk_flags[qb] &
                   HEVC_BF_TU_LEFT) != 0;
        edge_flag = tu_edge ||
                    d->blk_pu_x[qb] == x;
    } else {
        tu_edge = (d->blk_flags[qb] &
                   HEVC_BF_TU_TOP) != 0;
        edge_flag = tu_edge ||
                    d->blk_pu_y[qb] == y;
    }
    if (!edge_flag)
        return 0;
    rs_q = (y / d->ctb_size) * d->ctb_w +
           (x / d->ctb_size);
    rs_p = ver ? ((y / d->ctb_size) * d->ctb_w +
                  ((x - 1) / d->ctb_size))
               : (((y - 1) / d->ctb_size) * d->ctb_w +
                  (x / d->ctb_size));
    if (d->ctb_deblock_off[rs_q])
        return 0;
    if (rs_p != rs_q) {
        if (d->ctb_tile[rs_p] != d->ctb_tile[rs_q] &&
            !d->pps_cur->loop_filter_across_tiles)
            return 0;
        if (d->ctb_slice[rs_p] != d->ctb_slice[rs_q] &&
            !d->ctb_lf_slices[rs_q])
            return 0;
    }
    if (d->blk_intra[pb] || d->blk_intra[qb])
        return 2;
    if (tu_edge &&
        ((d->blk_flags[pb] & HEVC_BF_CBF) ||
         (d->blk_flags[qb] & HEVC_BF_CBF)))
        return 1;
    return hevc_bs_motion(d, pb, qb);
}
static int hevc_dsam(int p0, int p3, int q0, int q3,
                     int dpq, int beta, int tc)
{
    return dpq < (beta >> 2) &&
           hevc_abs(p3 - p0) + hevc_abs(q0 - q3) <
               (beta >> 3) &&
           hevc_abs(p0 - q0) < ((5 * tc + 1) >> 1);
}
/* filter one 4-sample luma edge segment.
   p[i]/q[i] i=0..3 across edge, k=0..3 along.
   Samples accessed via callback-free pointer math:
   base points at q0,0; step_across/step_along. */
static void hevc_deblock_luma_seg(
    struct hevcdec *d, hevc_u16 *base, int step_across,
    int step_along, int bs, int qp_p, int qp_q,
    int beta_off, int tc_off, int tq_p, int tq_q)
{
    int p[4][4], q[4][4], i, k;
    int qpl, beta, tc, dp0, dp3, dq0, dq3;
    int dpq0, dpq3, dp, dq, dd, dE, dEp, dEq;
    int bd = d->sps_cur->bit_depth_luma;
    int maxv = (1 << bd) - 1;
    for (k = 0; k < 4; k++)
        for (i = 0; i < 4; i++) {
            q[i][k] = base[i * step_across +
                           k * step_along];
            p[i][k] = base[-(i + 1) * step_across +
                           k * step_along];
        }
    qpl = (qp_q + qp_p + 1) >> 1;
    beta = hevc_beta_table[hevc_clip3(
               0, 51, qpl + (beta_off << 1))] <<
           (bd - 8);
    tc = hevc_tc_table[hevc_clip3(
             0, 53, qpl + 2 * (bs - 1) +
                        (tc_off << 1))] <<
         (bd - 8);
    dp0 = hevc_abs(p[2][0] - 2 * p[1][0] + p[0][0]);
    dp3 = hevc_abs(p[2][3] - 2 * p[1][3] + p[0][3]);
    dq0 = hevc_abs(q[2][0] - 2 * q[1][0] + q[0][0]);
    dq3 = hevc_abs(q[2][3] - 2 * q[1][3] + q[0][3]);
    dpq0 = dp0 + dq0;
    dpq3 = dp3 + dq3;
    dp = dp0 + dp3;
    dq = dq0 + dq3;
    dd = dpq0 + dpq3;
    dE = dEp = dEq = 0;
    if (dd < beta) {
        int ds0 = hevc_dsam(p[0][0], p[3][0], q[0][0],
                            q[3][0], 2 * dpq0, beta,
                            tc);
        int ds3 = hevc_dsam(p[0][3], p[3][3], q[0][3],
                            q[3][3], 2 * dpq3, beta,
                            tc);
        dE = 1;
        if (ds0 && ds3)
            dE = 2;
        if (dp < ((beta + (beta >> 1)) >> 3))
            dEp = 1;
        if (dq < ((beta + (beta >> 1)) >> 3))
            dEq = 1;
    }
    if (!dE)
        return;
    for (k = 0; k < 4; k++) {
        int po[3], qo[3], ndp = 0, ndq = 0;
        if (dE == 2) {
            po[0] = hevc_clip3(
                p[0][k] - 2 * tc, p[0][k] + 2 * tc,
                (p[2][k] + 2 * p[1][k] + 2 * p[0][k] +
                 2 * q[0][k] + q[1][k] + 4) >> 3);
            po[1] = hevc_clip3(
                p[1][k] - 2 * tc, p[1][k] + 2 * tc,
                (p[2][k] + p[1][k] + p[0][k] +
                 q[0][k] + 2) >> 2);
            po[2] = hevc_clip3(
                p[2][k] - 2 * tc, p[2][k] + 2 * tc,
                (2 * p[3][k] + 3 * p[2][k] + p[1][k] +
                 p[0][k] + q[0][k] + 4) >> 3);
            qo[0] = hevc_clip3(
                q[0][k] - 2 * tc, q[0][k] + 2 * tc,
                (p[1][k] + 2 * p[0][k] + 2 * q[0][k] +
                 2 * q[1][k] + q[2][k] + 4) >> 3);
            qo[1] = hevc_clip3(
                q[1][k] - 2 * tc, q[1][k] + 2 * tc,
                (p[0][k] + q[0][k] + q[1][k] +
                 q[2][k] + 2) >> 2);
            qo[2] = hevc_clip3(
                q[2][k] - 2 * tc, q[2][k] + 2 * tc,
                (p[0][k] + q[0][k] + q[1][k] +
                 3 * q[2][k] + 2 * q[3][k] + 4) >> 3);
            ndp = ndq = 3;
        } else {
            int delta = (9 * (q[0][k] - p[0][k]) -
                         3 * (q[1][k] - p[1][k]) + 8) >>
                        4;
            if (hevc_abs(delta) < tc * 10) {
                int dclip = hevc_clip3(-tc, tc, delta);
                po[0] = hevc_clip3(0, maxv,
                                   p[0][k] + dclip);
                qo[0] = hevc_clip3(0, maxv,
                                   q[0][k] - dclip);
                ndp = ndq = 1;
                if (dEp) {
                    int dpv = hevc_clip3(
                        -(tc >> 1), tc >> 1,
                        ((((p[2][k] + p[0][k] + 1) >>
                           1) -
                          p[1][k] + dclip) >>
                         1));
                    po[1] = hevc_clip3(0, maxv,
                                       p[1][k] + dpv);
                    ndp = 2;
                }
                if (dEq) {
                    int dqv = hevc_clip3(
                        -(tc >> 1), tc >> 1,
                        ((((q[2][k] + q[0][k] + 1) >>
                           1) -
                          q[1][k] - dclip) >>
                         1));
                    qo[1] = hevc_clip3(0, maxv,
                                       q[1][k] + dqv);
                    ndq = 2;
                }
            }
        }
        if (tq_p)
            ndp = 0;
        if (tq_q)
            ndq = 0;
        for (i = 0; i < ndp; i++)
            base[-(i + 1) * step_across +
                 k * step_along] = (hevc_u16)po[i];
        for (i = 0; i < ndq; i++)
            base[i * step_across + k * step_along] =
                (hevc_u16)qo[i];
    }
}
static void hevc_deblock_chroma_seg(
    struct hevcdec *d, hevc_u16 *base, int step_across,
    int step_along, int qp_p, int qp_q, int cqp_off,
    int tc_off, int tq_p, int tq_q)
{
    int qpc, tc, k;
    int bd = d->sps_cur->bit_depth_chroma;
    int maxv = (1 << bd) - 1;
    qpc = hevc_chroma_qp(d, (qp_q + qp_p + 1) >> 1,
                         cqp_off);
    tc = hevc_tc_table[hevc_clip3(
             0, 53, qpc + 2 + (tc_off << 1))] <<
         (bd - 8);
    for (k = 0; k < 4; k++) {
        int p0 = base[-step_across + k * step_along];
        int p1 = base[-2 * step_across +
                      k * step_along];
        int q0 = base[k * step_along];
        int q1 = base[step_across + k * step_along];
        int delta = hevc_clip3(
            -tc, tc,
            ((((q0 - p0) << 2) + p1 - q1 + 4) >> 3));
        if (!tq_p)
            base[-step_across + k * step_along] =
                (hevc_u16)hevc_clip3(0, maxv,
                                     p0 + delta);
        if (!tq_q)
            base[k * step_along] =
                (hevc_u16)hevc_clip3(0, maxv,
                                     q0 - delta);
    }
}
static void hevc_deblock(struct hevcdec *d)
{
    struct hevc_frame *f = &d->frames[d->cur];
    int x, y;
    /* vertical edges */
    for (x = 8; x < d->pic_w; x += 8)
        for (y = 0; y + 4 <= d->pic_h; y += 4) {
            int bs = hevc_edge_bs(d, x, y, 1);
            int qb, pb, rs;
            if (!bs)
                continue;
            qb = hevc_blk_idx(x, y);
            pb = hevc_blk_idx(x - 1, y);
            rs = (y / d->ctb_size) * d->ctb_w +
                 (x / d->ctb_size);
            hevc_deblock_luma_seg(
                d, f->y + y * HEVCDEC_MAXW + x, 1,
                HEVCDEC_MAXW, bs, d->blk_qp[pb],
                d->blk_qp[qb], d->ctb_beta_off[rs],
                d->ctb_tc_off[rs],
                (d->blk_flags[pb] &
                 HEVC_BF_TRANSQUANT) != 0,
                (d->blk_flags[qb] &
                 HEVC_BF_TRANSQUANT) != 0);
        }
    /* vertical chroma: bS==2 on the chroma 8-sample
       grid (luma x step 8*SubWidthC), segments of
       4 chroma rows (luma y step 4*SubHeightC) */
    {
        int sub_w = hevc_sub_w(d);
        int sub_h = hevc_sub_h(d);
        for (x = 8 * sub_w; x < d->pic_w;
             x += 8 * sub_w)
            for (y = 0; y + 4 * sub_h <= d->pic_h;
                 y += 4 * sub_h) {
                int bs = hevc_edge_bs(d, x, y, 1);
                int qb, pb, rs, cx, cy;
                if (bs != 2)
                    continue;
                qb = hevc_blk_idx(x, y);
                pb = hevc_blk_idx(x - 1, y);
                rs = (y / d->ctb_size) * d->ctb_w +
                     (x / d->ctb_size);
                cx = x / sub_w;
                cy = y / sub_h;
                hevc_deblock_chroma_seg(
                    d, f->u + cy * HEVCDEC_MAXW + cx, 1,
                    HEVCDEC_MAXW, d->blk_qp[pb],
                    d->blk_qp[qb],
                    d->pps_cur->cb_qp_offset,
                    d->ctb_tc_off[rs],
                    (d->blk_flags[pb] &
                     HEVC_BF_TRANSQUANT) != 0,
                    (d->blk_flags[qb] &
                     HEVC_BF_TRANSQUANT) != 0);
                hevc_deblock_chroma_seg(
                    d, f->v + cy * HEVCDEC_MAXW + cx, 1,
                    HEVCDEC_MAXW, d->blk_qp[pb],
                    d->blk_qp[qb],
                    d->pps_cur->cr_qp_offset,
                    d->ctb_tc_off[rs],
                    (d->blk_flags[pb] &
                     HEVC_BF_TRANSQUANT) != 0,
                    (d->blk_flags[qb] &
                     HEVC_BF_TRANSQUANT) != 0);
            }
    }
    /* horizontal edges */
    for (y = 8; y < d->pic_h; y += 8)
        for (x = 0; x + 4 <= d->pic_w; x += 4) {
            int bs = hevc_edge_bs(d, x, y, 0);
            int qb, pb, rs;
            if (!bs)
                continue;
            qb = hevc_blk_idx(x, y);
            pb = hevc_blk_idx(x, y - 1);
            rs = (y / d->ctb_size) * d->ctb_w +
                 (x / d->ctb_size);
            hevc_deblock_luma_seg(
                d, f->y + y * HEVCDEC_MAXW + x,
                HEVCDEC_MAXW, 1, bs, d->blk_qp[pb],
                d->blk_qp[qb], d->ctb_beta_off[rs],
                d->ctb_tc_off[rs],
                (d->blk_flags[pb] &
                 HEVC_BF_TRANSQUANT) != 0,
                (d->blk_flags[qb] &
                 HEVC_BF_TRANSQUANT) != 0);
        }
    {
        int sub_w = hevc_sub_w(d);
        int sub_h = hevc_sub_h(d);
        for (y = 8 * sub_h; y < d->pic_h;
             y += 8 * sub_h)
            for (x = 0; x + 4 * sub_w <= d->pic_w;
                 x += 4 * sub_w) {
                int bs = hevc_edge_bs(d, x, y, 0);
                int qb, pb, rs, cx, cy;
                if (bs != 2)
                    continue;
                qb = hevc_blk_idx(x, y);
                pb = hevc_blk_idx(x, y - 1);
                rs = (y / d->ctb_size) * d->ctb_w +
                     (x / d->ctb_size);
                cx = x / sub_w;
                cy = y / sub_h;
                hevc_deblock_chroma_seg(
                    d, f->u + cy * HEVCDEC_MAXW + cx,
                    HEVCDEC_MAXW, 1, d->blk_qp[pb],
                    d->blk_qp[qb],
                    d->pps_cur->cb_qp_offset,
                    d->ctb_tc_off[rs],
                    (d->blk_flags[pb] &
                     HEVC_BF_TRANSQUANT) != 0,
                    (d->blk_flags[qb] &
                     HEVC_BF_TRANSQUANT) != 0);
                hevc_deblock_chroma_seg(
                    d, f->v + cy * HEVCDEC_MAXW + cx,
                    HEVCDEC_MAXW, 1, d->blk_qp[pb],
                    d->blk_qp[qb],
                    d->pps_cur->cr_qp_offset,
                    d->ctb_tc_off[rs],
                    (d->blk_flags[pb] &
                     HEVC_BF_TRANSQUANT) != 0,
                    (d->blk_flags[qb] &
                     HEVC_BF_TRANSQUANT) != 0);
            }
    }
}
/* ---------- SAO apply ---------- */
static void hevc_sao_apply(struct hevcdec *d)
{
    static const signed char eo_pos[4][2][2] = {
        { { -1, 0 }, { 1, 0 } },
        { { 0, -1 }, { 0, 1 } },
        { { -1, -1 }, { 1, 1 } },
        { { 1, -1 }, { -1, 1 } }
    };
    struct hevc_frame *f = &d->frames[d->cur];
    int cidx;
    for (cidx = 0; cidx < 3; cidx++) {
        hevc_u16 *plane = cidx == 0 ? f->y
                          : cidx == 1 ? f->u : f->v;
        int stride = HEVCDEC_MAXW;
        int sub_w = cidx ? hevc_sub_w(d) : 1;
        int sub_h = cidx ? hevc_sub_h(d) : 1;
        int pw = d->pic_w / sub_w;
        int ph = d->pic_h / sub_h;
        int ctb_w = d->ctb_size / sub_w;
        int ctb_h = d->ctb_size / sub_h;
        int bd = hevc_bd(d, cidx);
        int maxv = (1 << bd) - 1;
        int rx, ry, i;
        for (i = 0; i < ph; i++) {
            int j;
            for (j = 0; j < pw; j++)
                d->sao_snap[i * pw + j] =
                    plane[i * stride + j];
        }
        for (ry = 0; ry < d->ctb_h; ry++)
            for (rx = 0; rx < d->ctb_w; rx++) {
                int rs = ry * d->ctb_w + rx;
                int type, x, y;
                if (cidx == 0 &&
                    !d->ctb_sao_luma[rs])
                    continue;
                if (cidx > 0 &&
                    !d->ctb_sao_chroma[rs])
                    continue;
                type = d->sao_type[cidx ? 1 : 0][rs];
                if (!type)
                    continue;
                for (y = ry * ctb_h;
                     y < (ry + 1) * ctb_h && y < ph;
                     y++)
                    for (x = rx * ctb_w;
                         x < (rx + 1) * ctb_w &&
                         x < pw;
                         x++) {
                        int lx = x * sub_w;
                        int ly = y * sub_h;
                        int bi = hevc_blk_idx(lx, ly);
                        int v = d->sao_snap[y * pw + x];
                        int off = 0;
                        if (d->blk_flags[bi] &
                            HEVC_BF_TRANSQUANT)
                            continue;
                        if (type == 1) {
                            int band =
                                d->sao_band[cidx][rs];
                            int idx =
                                ((v >> (bd - 5)) -
                                 band) & 31;
                            if (idx < 4)
                                off = d->sao_offset
                                          [cidx][rs]
                                          [idx];
                        } else {
                            int eo = d->sao_eo
                                         [cidx ? 1 : 0]
                                         [rs];
                            int s0, s1, edge;
                            int x0 = x + eo_pos[eo][0][0];
                            int y0 = y + eo_pos[eo][0][1];
                            int x1 = x + eo_pos[eo][1][0];
                            int y1 = y + eo_pos[eo][1][1];
                            if (x0 < 0 || y0 < 0 ||
                                x0 >= pw || y0 >= ph ||
                                x1 < 0 || y1 < 0 ||
                                x1 >= pw || y1 >= ph)
                                continue;
                            /* slice/tile crossing:
                               simplified to CTU
                               comparison in luma
                               coordinates */
                            {
                                int rs0 =
                                    ((y0 * sub_h) /
                                     d->ctb_size) *
                                        d->ctb_w +
                                    ((x0 * sub_w) /
                                     d->ctb_size);
                                int rs1 =
                                    ((y1 * sub_h) /
                                     d->ctb_size) *
                                        d->ctb_w +
                                    ((x1 * sub_w) /
                                     d->ctb_size);
                                if ((d->ctb_tile[rs0] !=
                                         d->ctb_tile[rs] ||
                                     d->ctb_tile[rs1] !=
                                         d->ctb_tile[rs]) &&
                                    !d->pps_cur
                                         ->loop_filter_across_tiles)
                                    continue;
                                if ((d->ctb_slice[rs0] !=
                                         d->ctb_slice[rs] ||
                                     d->ctb_slice[rs1] !=
                                         d->ctb_slice[rs]) &&
                                    !d->ctb_lf_slices[rs])
                                    continue;
                            }
                            s0 = v - d->sao_snap[y0 * pw + x0];
                            s1 = v - d->sao_snap[y1 * pw + x1];
                            s0 = (s0 > 0) - (s0 < 0);
                            s1 = (s1 > 0) - (s1 < 0);
                            edge = 2 + s0 + s1;
                            if (edge <= 2)
                                edge = edge == 2
                                           ? 0
                                           : edge + 1;
                            if (edge > 0)
                                off = d->sao_offset
                                          [cidx][rs]
                                          [edge - 1];
                        }
                        plane[y * stride + x] =
                            (hevc_u16)hevc_clip3(
                                0, maxv, v + off);
                    }
            }
    }
}
/* ---------- slice data ---------- */
/* decode CTUs of one slice segment in tile-scan
   order starting at segment_address (tile scan).
   rbsp/len = slice data (after header, RBSP).
   Returns number of CTUs decoded or negative. */
static int hevc_decode_slice_data(
    struct hevcdec *d, const hevc_u8 *rbsp, int len)
{
    struct hevc_slice *sh = &d->slice;
    int ts = sh->segment_address;
    int substream = 0;
    int decoded = 0;
    /* init_values index: I=0, P=1, B=2;
       cabac_init_flag swaps P/B tables */
    int init_type = 2 - sh->type;
    if (sh->cabac_init_flag &&
        sh->type != HEVC_SLICE_I)
        init_type ^= 3;
    /* entry point byte offsets relative to data */
    while (ts < d->num_ctu) {
        int rs = d->ctb_ts_to_rs[ts];
        int rx = rs % d->ctb_w;
        int ry = rs / d->ctb_w;
        int x = rx * d->ctb_size;
        int y = ry * d->ctb_size;
        int tile_start, row_start, need_sub;
        int end_flag;
        /* first CTU of tile or WPP row starts a
           substream */
        tile_start = (rx == 0 ||
                      d->ctb_tile[rs - 1] !=
                          d->ctb_tile[rs]) &&
                     (ry == 0 ||
                      d->ctb_tile[rs - d->ctb_w] !=
                          d->ctb_tile[rs]);
        row_start = rx == 0 ||
                    d->ctb_tile[rs - 1] !=
                        d->ctb_tile[rs];
        need_sub = tile_start ||
                   (d->pps_cur->entropy_sync &&
                    row_start && ry > 0);
        if (decoded == 0) {
            /* first CTU of segment: CABAC fresh
               unless dependent segment continuing
               (contexts inherited, engine restarted
               at byte boundary) */
            if (!sh->dependent)
                hevc_cabac_init_ctx(&d->cabac,
                                    init_type,
                                    sh->slice_qp);
            hevc_cabac_start(&d->cabac, rbsp, len);
            d->qp_y = sh->slice_qp;
            d->last_qp = sh->slice_qp;
            d->qp_prev_reset = 1;
            d->qp_qg_valid = 0;
        } else if (need_sub) {
            int off;
            substream++;
            if (substream - 1 < sh->num_entry_points)
                off = sh->entry_offset[substream - 1];
            else
                off = len;
            if (off > len)
                off = len;
#ifdef HEVC_DEBUG
            fprintf(stderr, "SUBSTREAM %d off %d len %d "
                    "ctu %d,%d\n", substream, off, len,
                    rx, ry);
#endif
            if (d->pps_cur->entropy_sync &&
                row_start && !tile_start &&
                d->cabac_saved_valid) {
                int i;
                for (i = 0; i < HEVC_NCTX; i++) {
                    d->cabac.state[i] =
                        d->cabac_saved_state[i];
                    d->cabac.mps[i] =
                        d->cabac_saved_mps[i];
                }
            } else {
                hevc_cabac_init_ctx(&d->cabac,
                                    init_type,
                                    sh->slice_qp);
            }
            hevc_cabac_start(&d->cabac, rbsp + off,
                             len - off);
            d->qp_y = sh->slice_qp;
            d->last_qp = sh->slice_qp;
            d->qp_prev_reset = 1;
            d->qp_qg_valid = 0;
        }
        d->ctb_slice[rs] = d->slice_id;
        d->ctb_deblock_off[rs] =
            (signed char)sh->deblock_disabled;
        d->ctb_beta_off[rs] =
            (signed char)sh->beta_offset_div2;
        d->ctb_tc_off[rs] =
            (signed char)sh->tc_offset_div2;
        d->ctb_lf_slices[rs] =
            (signed char)sh->loop_filter_across_slices;
        d->ctb_sao_luma[rs] =
            (signed char)sh->sao_luma;
        d->ctb_sao_chroma[rs] =
            (signed char)sh->sao_chroma;
        if (row_start && d->pps_cur->entropy_sync)
            d->qp_prev_reset = 1;
        hevc_sao_parse(d, rs);
        hevc_coding_quadtree(
            d, x, y, d->sps_cur->log2_ctb, 0, rs);
        if (d->err)
            return d->err;
        decoded++;
        /* WPP: save state after second CTU of row */
        if (d->pps_cur->entropy_sync) {
            int col_in_tile = rx;
            int i;
            /* column index within tile */
            {
                int c = 0, tx = rx;
                while (tx > 0 &&
                       d->ctb_tile[ry * d->ctb_w +
                                   tx - 1] ==
                           d->ctb_tile[rs]) {
                    tx--;
                    c++;
                }
                col_in_tile = c;
            }
            if (col_in_tile == 1) {
                for (i = 0; i < HEVC_NCTX; i++) {
                    d->cabac_saved_state[i] =
                        d->cabac.state[i];
                    d->cabac_saved_mps[i] =
                        d->cabac.mps[i];
                }
                d->cabac_saved_valid = 1;
            }
        }
        end_flag = hevc_cabac_terminate(&d->cabac);
        ts++;
        if (end_flag)
            break;
        /* end_of_subset: next CTU starts substream */
        if (ts < d->num_ctu) {
            int nrs = d->ctb_ts_to_rs[ts];
            int nrx = nrs % d->ctb_w;
            int nry = nrs / d->ctb_w;
            int n_tile_start =
                (nrx == 0 ||
                 d->ctb_tile[nrs - 1] !=
                     d->ctb_tile[nrs]) &&
                (nry == 0 ||
                 d->ctb_tile[nrs - d->ctb_w] !=
                     d->ctb_tile[nrs]);
            int n_row_start =
                nrx == 0 ||
                d->ctb_tile[nrs - 1] !=
                    d->ctb_tile[nrs];
            if (n_tile_start ||
                (d->pps_cur->entropy_sync &&
                 n_row_start && nry > 0)) {
                /* end_of_subset_one_bit + align */
                (void)hevc_cabac_terminate(&d->cabac);
            }
        }
        d->qp_prev_reset = 0;
    }
    return decoded;
}
/* ---------- picture management ---------- */
static void hevc_pic_begin(struct hevcdec *d, int poc,
                           int pts_ms)
{
    int i;
    d->cur = hevc_dpb_alloc(d);
    if (d->cur < 0) {
        /* evict oldest output-done non-ref */
        int best = -1, best_poc = 0;
        for (i = 0; i < HEVC_DPB; i++) {
            struct hevc_frame *f = &d->frames[i];
            if (f->used && !f->ref &&
                f->output_done &&
                (best < 0 || f->poc < best_poc)) {
                best = i;
                best_poc = f->poc;
            }
        }
        if (best >= 0) {
            d->frames[best].used = 0;
            d->cur = best;
        } else {
            d->cur = 0;
        }
    }
    {
        struct hevc_frame *f = &d->frames[d->cur];
        f->used = 1;
        f->ref = 1;
        f->long_term = 0;
        f->poc = poc;
        f->pts_ms = pts_ms;
        f->w = d->out_w;
        f->h = d->out_h;
        f->output_needed = 1;
        f->output_done = 0;
        f->bit_depth = d->sps_cur->bit_depth_luma;
        f->chroma_format = d->sps_cur->chroma_format;
        f->full_range = d->sps_cur->vui_full_range;
        f->primaries = d->sps_cur->colour_primaries;
        f->transfer = d->sps_cur->transfer_char;
        f->matrix = d->sps_cur->matrix_coeffs;
        f->mastering_max = d->sei_mastering_max;
        f->max_cll = d->sei_max_cll;
        f->max_fall = d->sei_max_fall;
        f->alt_transfer = d->sei_alt_transfer;
    }
#ifdef HEVC_DEBUG
    fprintf(stderr, " PIC poc %d slot %d dpb", poc,
            d->cur);
    { int di; for (di = 0; di < HEVC_DPB; di++)
        fprintf(stderr, " [%d p%d u%d r%d o%d/%d]",
                di, d->frames[di].poc,
                d->frames[di].used,
                d->frames[di].ref,
                d->frames[di].output_needed,
                d->frames[di].output_done); }
    fprintf(stderr, "\n");
#endif
    d->pic_poc = poc;
    d->pic_pts = pts_ms;
    d->pic_started = 1;
    d->slice_id = 0;
    for (i = 0; i < HEVC_GW * HEVC_GH; i++) {
        d->blk_decoded[i] = 0;
        d->blk_flags[i] = 0;
        d->blk_pred[i] = 0;
        d->blk_intra[i] = 0;
        d->blk_ref[0][i] = -1;
        d->blk_ref[1][i] = -1;
    }
}
static void hevc_pic_finish(struct hevcdec *d)
{
    struct hevc_frame *f = &d->frames[d->cur];
    int i;
#ifndef HEVC_NO_DEBLOCK
    hevc_deblock(d);
#endif
#ifndef HEVC_NO_SAO
    hevc_sao_apply(d);
#endif
    /* save motion field for temporal MVP */
    for (i = 0; i < HEVC_GW * HEVC_GH; i++) {
        int l;
        f->inter[i] = d->blk_pred[i] == 1 ? 1 : 0;
        for (l = 0; l < 2; l++) {
            f->ref_idx[l][i] = d->blk_ref[l][i];
            f->mv[l][i][0] = d->blk_mv[l][i][0];
            f->mv[l][i][1] = d->blk_mv[l][i][1];
            f->ref_poc[l][i] = d->blk_ref_poc[l][i];
        }
    }
    d->pic_started = 0;
}
/* ---------- SEI (HDR10 metadata) ---------- */
/* Parse prefix/suffix SEI messages; only the HDR10
   trio is retained: mastering display colour
   volume (137), content light level (144) and
   alternative transfer characteristics (147).
   Everything else is skipped by payload size. */
static int hevc_parse_sei(struct hevcdec *d,
                          const hevc_u8 *rbsp, int len)
{
    int i = 0;
    while (i < len) {
        int type = 0, size = 0;
        const hevc_u8 *pl;
        while (i < len && rbsp[i] == 0xFF) {
            type += 255;
            i++;
        }
        if (i >= len)
            break;
        type += rbsp[i++];
        while (i < len && rbsp[i] == 0xFF) {
            size += 255;
            i++;
        }
        if (i >= len)
            break;
        size += rbsp[i++];
        if (i + size > len)
            break;
        pl = rbsp + i;
        if (type == 137 && size >= 24) {
            /* primaries/white point u16 x8, then
               max/min luminance u32 (0.0001 cd/m2) */
            d->sei_mastering_max =
                (pl[16] << 24) | (pl[17] << 16) |
                (pl[18] << 8) | pl[19];
            d->sei_mastering_min =
                (pl[20] << 24) | (pl[21] << 16) |
                (pl[22] << 8) | pl[23];
        } else if (type == 144 && size >= 4) {
            d->sei_max_cll = (pl[0] << 8) | pl[1];
            d->sei_max_fall = (pl[2] << 8) | pl[3];
        } else if (type == 147 && size >= 1) {
            d->sei_alt_transfer = pl[0];
        }
        i += size;
        /* trailing rbsp_trailing_bits byte */
        if (i < len && rbsp[i] == 0x80 &&
            i == len - 1)
            break;
    }
    return 0;
}
/* ---------- NAL dispatch / API ---------- */
static int hevc_decode_nal(struct hevcdec *d,
                           const hevc_u8 *nal, int len,
                           int pts_ms)
{
    int nal_type, temporal_id, layer_id;
    int rlen, data_off, rc;
    if (len < 2)
        return -1;
    if (nal[0] & 0x80)
        return -1;
    nal_type = (nal[0] >> 1) & 0x3F;
    layer_id = ((nal[0] & 1) << 5) | (nal[1] >> 3);
    temporal_id = (nal[1] & 7) - 1;
    if (layer_id != 0)
        return -2;
    if (temporal_id < 0)
        return -1;
    /* finish previous picture before unescaping:
       SAO uses rbsp as snapshot scratch */
    if (nal_type <= 21 && len > 2 && (nal[2] & 0x80) &&
        d->pic_started)
        hevc_pic_finish(d);
    rlen = hevc_unescape(d, nal + 2, len - 2);
    if (rlen < 0)
        return rlen;
    switch (nal_type) {
    case HEVC_NAL_VPS:
        return hevc_parse_vps(d, d->rbsp, rlen);
    case HEVC_NAL_SPS:
        return hevc_parse_sps(d, d->rbsp, rlen);
    case HEVC_NAL_PPS:
        return hevc_parse_pps(d, d->rbsp, rlen);
    case HEVC_NAL_SEI_PREFIX:
    case HEVC_NAL_SEI_SUFFIX:
        return hevc_parse_sei(d, d->rbsp, rlen);
    case HEVC_NAL_AUD:
    case HEVC_NAL_EOS:
    case HEVC_NAL_EOB:
    case HEVC_NAL_FD:
        return 0;
    default:
        break;
    }
    if (nal_type > 21)
        return 0; /* reserved/other: ignore */
    /* slice segment */
    {
        int first_slice = len > 2 && (nal[2] & 0x80);
        (void)first_slice;
        rc = hevc_parse_slice_header(d, d->rbsp, rlen,
                                     nal_type,
                                     temporal_id,
                                     &data_off);
#ifdef HEVC_DEBUG
        fprintf(stderr,
                "slice hdr rc %d type %d poc_lsb %d "
                "seg %d dep %d data_off %d rlen %d "
                "num_ref %d/%d sao %d/%d qp %d "
                "entry %d tmvp %d col %d/%d refpoc %d,%d/%d,%d\n",
                rc, d->slice.type, d->slice.poc_lsb,
                d->slice.segment_address,
                d->slice.dependent, data_off, rlen,
                d->slice.num_ref_l0,
                d->slice.num_ref_l1, d->slice.sao_luma,
                d->slice.sao_chroma, d->slice.slice_qp,
                d->slice.num_entry_points, d->slice.slice_temporal_mvp, d->slice.collocated_from_l0, d->slice.collocated_ref_idx, d->slice.ref_poc[0][0], d->slice.ref_poc[0][1], d->slice.ref_poc[1][0], d->slice.ref_poc[1][1]);
#endif
        if (rc < 0)
            return rc;
        if (first_slice || !d->pic_started) {
            int poc = hevc_compute_poc(d, nal_type);
            d->slice.poc = poc;
            hevc_pic_begin(d, poc, pts_ms);
            rc = hevc_build_ref_lists(d);
            if (rc < 0 && d->slice.type !=
                              HEVC_SLICE_I)
                return rc;
        } else {
            d->slice.poc = d->pic_poc;
            if (!d->slice.dependent) {
                rc = hevc_build_ref_lists(d);
                if (rc < 0 && d->slice.type !=
                                  HEVC_SLICE_I)
                    return rc;
            }
            d->slice_id++;
        }
        d->err = 0;
        rc = hevc_decode_slice_data(
            d, d->rbsp + data_off, rlen - data_off);
        if (rc < 0)
            return rc;
        return 0;
    }
}
/* hvcC extradata: returns length_size or negative */
static int hevcdec_extradata(struct hevcdec *d,
                             const hevc_u8 *data,
                             int len)
{
    int i, n_arrays, length_size;
    if (len < 23)
        return -1;
    if (data[0] != 1)
        return -2;
    length_size = (data[21] & 3) + 1;
    n_arrays = data[22];
    i = 23;
    while (n_arrays-- > 0) {
        int nal_type, n_nal, j;
        if (i + 3 > len)
            return -1;
        nal_type = data[i] & 0x3F;
        n_nal = (data[i + 1] << 8) | data[i + 2];
        i += 3;
        for (j = 0; j < n_nal; j++) {
            int nl, rc;
            if (i + 2 > len)
                return -1;
            nl = (data[i] << 8) | data[i + 1];
            i += 2;
            if (i + nl > len)
                return -1;
            (void)nal_type;
            rc = hevc_decode_nal(d, data + i, nl, 0);
            if (rc < 0)
                return rc;
            i += nl;
        }
    }
    return length_size;
}
/* decode one access unit; len 0 = drain (finish
   current picture).  Returns 0 or negative. */
static int hevcdec_decode(struct hevcdec *d,
                         const hevc_u8 *data, int len,
                         int length_size, int pts_ms)
{
    int i = 0;
    if (len == 0) {
        if (d->pic_started)
            hevc_pic_finish(d);
        return 0;
    }
    if (length_size == 0) {
        /* Annex B */
        while (i + 3 <= len) {
            int start = -1, j, nal_len;
            for (j = i; j + 3 <= len; j++) {
                if (data[j] == 0 && data[j + 1] == 0 &&
                    data[j + 2] == 1) {
                    start = j + 3;
                    break;
                }
                if (j + 4 <= len && data[j] == 0 &&
                    data[j + 1] == 0 &&
                    data[j + 2] == 0 &&
                    data[j + 3] == 1) {
                    start = j + 4;
                    break;
                }
            }
            if (start < 0)
                break;
            nal_len = len - start;
            for (j = start; j + 3 <= len; j++) {
                if (data[j] == 0 && data[j + 1] == 0 &&
                    (data[j + 2] == 1 ||
                     (j + 4 <= len &&
                      data[j + 2] == 0 &&
                      data[j + 3] == 1))) {
                    nal_len = j - start;
                    break;
                }
            }
            while (nal_len > 0 &&
                   data[start + nal_len - 1] == 0)
                nal_len--;
            if (nal_len > 0) {
                int rc = hevc_decode_nal(
                    d, data + start, nal_len, pts_ms);
                if (rc < 0)
                    return rc;
            }
            i = start + nal_len;
        }
        return 0;
    }
    while (i + length_size <= len) {
        int nl = 0, j, rc;
        for (j = 0; j < length_size; j++)
            nl = (nl << 8) | data[i + j];
        i += length_size;
        if (nl < 0 || i + nl > len)
            return -1;
        if (nl > 0) {
            rc = hevc_decode_nal(d, data + i, nl,
                                 pts_ms);
            if (rc < 0)
                return rc;
        }
        i += nl;
    }
    return 0;
}
/* HDR10 presentation: PQ EOTF table (E' 0..1 ->
   luminance in 1/16 nit) and linear->sRGB table,
   generated from SMPTE ST 2084 / IEC 61966-2-1
   constants.  Tone mapping is extended Reinhard
   to a 100-nit SDR peak with source peak from
   MaxCLL / mastering-display max (default
   1000 nits), hue preserved by scaling on the
   max channel; BT.2020 linear is gamut-converted
   to BT.709.  This is an SDR mapping for the
   RGB565 panel, stated - not HDR passthrough. */
static const int hevc_pq_lut[1024] = {
    0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,1,
    1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,1,
    1,1,1,1,1,1,1,2,
    2,2,2,2,2,2,2,2,
    2,2,2,2,2,3,3,3,
    3,3,3,3,3,3,3,3,
    4,4,4,4,4,4,4,4,
    4,5,5,5,5,5,5,5,
    5,6,6,6,6,6,6,6,
    7,7,7,7,7,7,8,8,
    8,8,8,9,9,9,9,9,
    10,10,10,10,10,11,11,11,
    11,12,12,12,12,13,13,13,
    13,14,14,14,14,15,15,15,
    16,16,16,16,17,17,17,18,
    18,18,19,19,20,20,20,21,
    21,21,22,22,23,23,23,24,
    24,25,25,25,26,26,27,27,
    28,28,29,29,30,30,31,31,
    32,32,33,33,34,34,35,36,
    36,37,37,38,39,39,40,40,
    41,42,42,43,44,44,45,46,
    46,47,48,49,49,50,51,52,
    52,53,54,55,56,56,57,58,
    59,60,61,62,62,63,64,65,
    66,67,68,69,70,71,72,73,
    74,75,76,77,78,79,81,82,
    83,84,85,86,87,89,90,91,
    92,94,95,96,97,99,100,101,
    103,104,105,107,108,110,111,113,
    114,116,117,119,120,122,123,125,
    127,128,130,132,133,135,137,138,
    140,142,144,146,147,149,151,153,
    155,157,159,161,163,165,167,169,
    171,173,175,177,180,182,184,186,
    189,191,193,196,198,200,203,205,
    208,210,213,215,218,220,223,226,
    228,231,234,237,239,242,245,248,
    251,254,257,260,263,266,269,272,
    275,278,282,285,288,291,295,298,
    302,305,309,312,316,319,323,326,
    330,334,338,342,345,349,353,357,
    361,365,369,373,378,382,386,390,
    395,399,404,408,412,417,422,426,
    431,436,440,445,450,455,460,465,
    470,475,480,486,491,496,502,507,
    513,518,524,529,535,541,547,552,
    558,564,570,576,582,589,595,601,
    608,614,621,627,634,640,647,654,
    661,668,675,682,689,696,704,711,
    718,726,733,741,749,757,764,772,
    780,788,797,805,813,822,830,839,
    847,856,865,874,883,892,901,910,
    919,929,938,948,957,967,977,987,
    997,1007,1017,1027,1038,1048,1059,1070,
    1080,1091,1102,1113,1124,1136,1147,1159,
    1170,1182,1194,1206,1218,1230,1242,1255,
    1267,1280,1292,1305,1318,1331,1344,1358,
    1371,1385,1398,1412,1426,1440,1454,1469,
    1483,1498,1512,1527,1542,1557,1573,1588,
    1604,1619,1635,1651,1667,1684,1700,1717,
    1733,1750,1767,1784,1802,1819,1837,1855,
    1873,1891,1909,1927,1946,1965,1984,2003,
    2022,2042,2061,2081,2101,2122,2142,2163,
    2183,2204,2225,2247,2268,2290,2312,2334,
    2356,2379,2401,2424,2447,2471,2494,2518,
    2542,2566,2591,2615,2640,2665,2690,2716,
    2742,2768,2794,2820,2847,2874,2901,2928,
    2956,2984,3012,3041,3069,3098,3127,3157,
    3186,3216,3247,3277,3308,3339,3370,3402,
    3434,3466,3498,3531,3564,3598,3631,3665,
    3699,3734,3769,3804,3839,3875,3911,3948,
    3985,4022,4059,4097,4135,4173,4212,4251,
    4291,4331,4371,4411,4452,4493,4535,4577,
    4619,4662,4705,4749,4793,4837,4882,4927,
    4972,5018,5064,5111,5158,5206,5254,5302,
    5351,5400,5450,5500,5551,5602,5653,5705,
    5758,5810,5864,5918,5972,6027,6082,6138,
    6194,6251,6308,6366,6424,6483,6542,6602,
    6662,6723,6785,6847,6909,6973,7036,7100,
    7165,7231,7297,7363,7430,7498,7566,7635,
    7705,7775,7846,7917,7989,8062,8135,8209,
    8284,8359,8435,8512,8590,8668,8746,8826,
    8906,8987,9068,9151,9234,9317,9402,9487,
    9573,9660,9748,9836,9925,10015,10106,10197,
    10290,10383,10477,10572,10667,10764,10861,10959,
    11059,11159,11260,11361,11464,11568,11672,11778,
    11884,11991,12100,12209,12319,12431,12543,12656,
    12770,12886,13002,13119,13238,13357,13478,13599,
    13722,13846,13970,14096,14223,14352,14481,14612,
    14743,14876,15010,15146,15282,15420,15559,15699,
    15840,15983,16127,16272,16419,16567,16716,16866,
    17018,17171,17326,17482,17639,17798,17958,18120,
    18283,18448,18614,18781,18950,19121,19293,19467,
    19642,19819,19997,20177,20358,20542,20727,20913,
    21101,21291,21483,21676,21871,22068,22266,22467,
    22669,22873,23079,23287,23496,23708,23921,24136,
    24353,24573,24794,25017,25242,25469,25699,25930,
    26163,26399,26637,26876,27118,27363,27609,27858,
    28109,28362,28617,28875,29135,29398,29662,29930,
    30199,30471,30746,31023,31303,31585,31869,32157,
    32447,32739,33034,33332,33633,33936,34242,34551,
    34863,35178,35495,35815,36139,36465,36794,37126,
    37461,37800,38141,38485,38833,39184,39538,39895,
    40256,40620,40987,41357,41731,42109,42489,42874,
    43262,43653,44048,44447,44849,45255,45665,46078,
    46496,46917,47342,47771,48204,48641,49082,49527,
    49976,50429,50886,51348,51814,52284,52759,53238,
    53721,54209,54702,55198,55700,56206,56717,57233,
    57753,58279,58809,59344,59884,60429,60979,61534,
    62095,62661,63231,63808,64389,64976,65569,66167,
    66771,67380,67995,68616,69242,69875,70513,71157,
    71808,72464,73127,73795,74470,75152,75840,76534,
    77235,77942,78656,79377,80104,80839,81580,82328,
    83084,83846,84616,85393,86177,86969,87768,88574,
    89389,90211,91041,91878,92724,93578,94439,95309,
    96188,97074,97969,98873,99785,100705,101635,102573,
    103521,104477,105442,106417,107401,108394,109397,110410,
    111432,112464,113506,114557,115619,116691,117774,118866,
    119970,121083,122208,123343,124489,125647,126815,127995,
    129186,130388,131603,132828,134066,135316,136577,137851,
    139138,140436,141748,143072,144409,145758,147121,148498,
    149887,151290,152707,154137,155582,157040,158513,160000,
};
static const unsigned char hevc_srgb_lut[1024] = {
    0,3,6,10,13,15,18,20,22,23,25,27,28,30,31,32,
    34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,
    49,50,51,52,53,53,54,55,56,56,57,58,58,59,60,61,
    61,62,62,63,64,64,65,66,66,67,67,68,68,69,70,70,
    71,71,72,72,73,73,74,74,75,76,76,77,77,78,78,79,
    79,79,80,80,81,81,82,82,83,83,84,84,85,85,85,86,
    86,87,87,88,88,88,89,89,90,90,91,91,91,92,92,93,
    93,93,94,94,95,95,95,96,96,97,97,97,98,98,98,99,
    99,99,100,100,101,101,101,102,102,102,103,103,103,104,104,104,
    105,105,106,106,106,107,107,107,108,108,108,109,109,109,110,110,
    110,110,111,111,111,112,112,112,113,113,113,114,114,114,115,115,
    115,115,116,116,116,117,117,117,118,118,118,118,119,119,119,120,
    120,120,121,121,121,121,122,122,122,123,123,123,123,124,124,124,
    125,125,125,125,126,126,126,126,127,127,127,128,128,128,128,129,
    129,129,129,130,130,130,130,131,131,131,131,132,132,132,133,133,
    133,133,134,134,134,134,135,135,135,135,136,136,136,136,137,137,
    137,137,138,138,138,138,138,139,139,139,139,140,140,140,140,141,
    141,141,141,142,142,142,142,143,143,143,143,143,144,144,144,144,
    145,145,145,145,146,146,146,146,146,147,147,147,147,148,148,148,
    148,148,149,149,149,149,150,150,150,150,150,151,151,151,151,152,
    152,152,152,152,153,153,153,153,153,154,154,154,154,155,155,155,
    155,155,156,156,156,156,156,157,157,157,157,157,158,158,158,158,
    158,159,159,159,159,159,160,160,160,160,160,161,161,161,161,161,
    162,162,162,162,162,163,163,163,163,163,164,164,164,164,164,165,
    165,165,165,165,166,166,166,166,166,167,167,167,167,167,168,168,
    168,168,168,168,169,169,169,169,169,170,170,170,170,170,171,171,
    171,171,171,171,172,172,172,172,172,173,173,173,173,173,173,174,
    174,174,174,174,175,175,175,175,175,175,176,176,176,176,176,177,
    177,177,177,177,177,178,178,178,178,178,178,179,179,179,179,179,
    179,180,180,180,180,180,181,181,181,181,181,181,182,182,182,182,
    182,182,183,183,183,183,183,183,184,184,184,184,184,184,185,185,
    185,185,185,185,186,186,186,186,186,186,187,187,187,187,187,187,
    188,188,188,188,188,188,189,189,189,189,189,189,190,190,190,190,
    190,190,191,191,191,191,191,191,191,192,192,192,192,192,192,193,
    193,193,193,193,193,194,194,194,194,194,194,194,195,195,195,195,
    195,195,196,196,196,196,196,196,197,197,197,197,197,197,197,198,
    198,198,198,198,198,199,199,199,199,199,199,199,200,200,200,200,
    200,200,200,201,201,201,201,201,201,202,202,202,202,202,202,202,
    203,203,203,203,203,203,203,204,204,204,204,204,204,204,205,205,
    205,205,205,205,206,206,206,206,206,206,206,207,207,207,207,207,
    207,207,208,208,208,208,208,208,208,209,209,209,209,209,209,209,
    210,210,210,210,210,210,210,211,211,211,211,211,211,211,212,212,
    212,212,212,212,212,212,213,213,213,213,213,213,213,214,214,214,
    214,214,214,214,215,215,215,215,215,215,215,216,216,216,216,216,
    216,216,216,217,217,217,217,217,217,217,218,218,218,218,218,218,
    218,219,219,219,219,219,219,219,219,220,220,220,220,220,220,220,
    221,221,221,221,221,221,221,221,222,222,222,222,222,222,222,222,
    223,223,223,223,223,223,223,224,224,224,224,224,224,224,224,225,
    225,225,225,225,225,225,225,226,226,226,226,226,226,226,227,227,
    227,227,227,227,227,227,228,228,228,228,228,228,228,228,229,229,
    229,229,229,229,229,229,230,230,230,230,230,230,230,230,231,231,
    231,231,231,231,231,231,232,232,232,232,232,232,232,232,233,233,
    233,233,233,233,233,233,234,234,234,234,234,234,234,234,235,235,
    235,235,235,235,235,235,236,236,236,236,236,236,236,236,236,237,
    237,237,237,237,237,237,237,238,238,238,238,238,238,238,238,239,
    239,239,239,239,239,239,239,239,240,240,240,240,240,240,240,240,
    241,241,241,241,241,241,241,241,241,242,242,242,242,242,242,242,
    242,243,243,243,243,243,243,243,243,243,244,244,244,244,244,244,
    244,244,245,245,245,245,245,245,245,245,245,246,246,246,246,246,
    246,246,246,246,247,247,247,247,247,247,247,247,248,248,248,248,
    248,248,248,248,248,249,249,249,249,249,249,249,249,249,250,250,
    250,250,250,250,250,250,250,251,251,251,251,251,251,251,251,251,
    252,252,252,252,252,252,252,252,252,253,253,253,253,253,253,253,
    253,253,254,254,254,254,254,254,254,254,254,255,255,255,255,255,
};

static int hevc_pq_channel(int e_q12)
{
    int idx = hevc_clip3(0, 4096, e_q12) * 1023 >> 12;
    /* luminance nits*16 -> linear Q12, 100 nit = 1 */
    return hevc_pq_lut[idx] * 256 / 100;
}
/* output one frame in presentation order as RGB565.
   SDR: legacy BT.601 limited-range conversion for
   unspecified/601 matrix (unchanged from VIDEO-S6
   at 8-bit; higher bit depths shift down), proper
   range expansion + coefficients for full-range
   or BT.709/BT.2020 matrix.  PQ (transfer 16 or
   alternative-transfer 16): HDR10 tone map above.
   HLG (18) is presented with the SDR matrix only,
   stated approximation.
   Returns 1 if a frame was produced. */
static int hevcdec_output(struct hevcdec *d,
                          hevc_u16 *rgb, int stride,
                          int *pts_ms, int *w, int *h,
                          int flush)
{
    int i, best = -1, best_poc = 0, n_pending = 0;
    int max_reorder = d->sps_cur
                          ? d->sps_cur->max_reorder
                          : 0;
    for (i = 0; i < HEVC_DPB; i++) {
        struct hevc_frame *f = &d->frames[i];
        if (f->used && f->output_needed &&
            !f->output_done &&
            !(d->pic_started && i == d->cur)) {
            n_pending++;
            if (best < 0 || f->poc < best_poc) {
                best = i;
                best_poc = f->poc;
            }
        }
    }
    if (best < 0)
        return 0;
    if (!flush && n_pending <= max_reorder &&
        d->pic_started)
        return 0;
    {
        struct hevc_frame *f = &d->frames[best];
        int x, y;
        int sub_w = f->chroma_format == 3 ? 1 : 2;
        int sub_h = f->chroma_format == 1 ? 2 : 1;
        int ox = d->sps_cur
                     ? d->sps_cur->conf_left * sub_w
                     : 0;
        int oy = d->sps_cur
                     ? d->sps_cur->conf_top * sub_h
                     : 0;
        int bd = f->bit_depth ? f->bit_depth : 8;
        int pq = f->transfer == 16 ||
                 f->alt_transfer == 16;
        int peak = f->max_cll > 0 ? f->max_cll
                   : f->mastering_max > 0
                       ? f->mastering_max / 10000
                       : 1000;
        if (peak < 100)
            peak = 100;
        if (peak > 10000)
            peak = 10000;
        for (y = 0; y < f->h; y++)
            for (x = 0; x < f->w; x++) {
                int yy = f->y[(y + oy) *
                                  HEVCDEC_MAXW +
                              x + ox];
                int uu = f->u[((y + oy) / sub_h) *
                                  HEVCDEC_MAXW +
                              (x + ox) / sub_w];
                int vv = f->v[((y + oy) / sub_h) *
                                  HEVCDEC_MAXW +
                              (x + ox) / sub_w];
                int r, g, b;
                if (pq) {
                    /* BT.2020 NCL, limited/full to
                       R'G'B' Q12, PQ EOTF, gamut
                       2020->709 linear, tone map */
                    int yq, cb, cr, rq, gq, bq;
                    int lr, lg, lb, m, md, white;
                    long long term;
                    if (f->full_range) {
                        int maxv = (1 << bd) - 1;
                        yq = yy * 4096 / maxv;
                        cb = (uu - (1 << (bd - 1))) *
                             4096 / maxv;
                        cr = (vv - (1 << (bd - 1))) *
                             4096 / maxv;
                    } else {
                        yq = (yy - (16 << (bd - 8))) *
                             4096 / (219 << (bd - 8));
                        cb = (uu - (128 << (bd - 8))) *
                             4096 / (224 << (bd - 8));
                        cr = (vv - (128 << (bd - 8))) *
                             4096 / (224 << (bd - 8));
                    }
                    rq = yq + (6040 * cr >> 12);
                    gq = yq - (674 * cb >> 12) -
                         (2340 * cr >> 12);
                    bq = yq + (7707 * cb >> 12);
                    lr = hevc_pq_channel(rq);
                    lg = hevc_pq_channel(gq);
                    lb = hevc_pq_channel(bq);
                    r = (6801 * lr - 2407 * lg -
                         298 * lb) >> 12;
                    g = (-510 * lr + 4640 * lg -
                         34 * lb) >> 12;
                    b = (-75 * lr - 412 * lg +
                         4582 * lb) >> 12;
                    if (r < 0) r = 0;
                    if (g < 0) g = 0;
                    if (b < 0) b = 0;
                    m = r > g ? r : g;
                    if (b > m) m = b;
                    if (m > 0) {
                        white = peak * 4096 / 100;
                        term = 4096 +
                            (long long)m * m * 4096 /
                                ((long long)white *
                                 white);
                        md = (int)((long long)m *
                                   term / (4096 + m));
                        r = (int)((long long)r * md /
                                  m);
                        g = (int)((long long)g * md /
                                  m);
                        b = (int)((long long)b * md /
                                  m);
                    }
                    r = hevc_srgb_lut[hevc_clip3(
                        0, 4096, r) * 1023 >> 12];
                    g = hevc_srgb_lut[hevc_clip3(
                        0, 4096, g) * 1023 >> 12];
                    b = hevc_srgb_lut[hevc_clip3(
                        0, 4096, b) * 1023 >> 12];
                } else if (!f->full_range &&
                           f->matrix != 1 &&
                           f->matrix != 9) {
                    /* legacy VIDEO-S6 path */
                    int y8 = yy >> (bd - 8);
                    int u8 = (uu >> (bd - 8)) - 128;
                    int v8 = (vv >> (bd - 8)) - 128;
                    r = y8 + ((359 * v8) >> 8);
                    g = y8 - ((88 * u8 + 183 * v8) >>
                              8);
                    b = y8 + ((454 * u8) >> 8);
                    r = hevc_clip3(0, 255, r);
                    g = hevc_clip3(0, 255, g);
                    b = hevc_clip3(0, 255, b);
                } else {
                    int y8, u8, v8, kr, kg1, kg2, kb;
                    if (f->full_range) {
                        y8 = yy * 255 /
                             ((1 << bd) - 1);
                        u8 = (uu - (1 << (bd - 1))) *
                             255 / ((1 << bd) - 1);
                        v8 = (vv - (1 << (bd - 1))) *
                             255 / ((1 << bd) - 1);
                    } else {
                        y8 = (yy - (16 << (bd - 8))) *
                             255 / (219 << (bd - 8));
                        u8 = (uu - (128 << (bd - 8))) *
                             255 / (224 << (bd - 8));
                        v8 = (vv - (128 << (bd - 8))) *
                             255 / (224 << (bd - 8));
                    }
                    if (f->matrix == 9) {
                        kr = 378; kg1 = 42;
                        kg2 = 146; kb = 481;
                    } else if (f->matrix == 1) {
                        kr = 403; kg1 = 48;
                        kg2 = 120; kb = 475;
                    } else {
                        kr = 359; kg1 = 88;
                        kg2 = 183; kb = 454;
                    }
                    r = y8 + ((kr * v8) >> 8);
                    g = y8 - ((kg1 * u8 + kg2 * v8) >>
                              8);
                    b = y8 + ((kb * u8) >> 8);
                    r = hevc_clip3(0, 255, r);
                    g = hevc_clip3(0, 255, g);
                    b = hevc_clip3(0, 255, b);
                }
                rgb[y * stride + x] =
                    (hevc_u16)(((r >> 3) << 11) |
                               ((g >> 2) << 5) |
                               (b >> 3));
            }
        f->output_done = 1;
        d->last_out_slot = best;
        d->last_out_poc = f->poc;
        if (pts_ms)
            *pts_ms = f->pts_ms;
        if (w)
            *w = f->w;
        if (h)
            *h = f->h;
        hevc_dpb_gc(d);
        return 1;
    }
}

#endif /* HEVCDEC_H */
