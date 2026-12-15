/* h264dec.h - H.264/AVC video decoder, VIDEO-S2.
 *
 * Written from ISO/IEC 14496-10.  Scope, stated:
 * Baseline / Main / Extended / High profiles, 8-bit
 * 4:2:0, frame pictures only (field pictures and
 * MBAFF refused), CAVLC and CABAC, I/P/B slices
 * (SP/SI refused), intra 4x4/8x8/16x16 + chroma,
 * inter partitions down to 4x4, quarter-pel luma /
 * eighth-pel chroma motion compensation, multiple
 * reference frames with sliding-window and adaptive
 * (MMCO) marking, long-term references, POC types
 * 0/1/2, explicit and implicit weighted prediction,
 * spatial and temporal direct mode, 8x8 transform,
 * scaling lists, deblocking filter, I_PCM.  Refused
 * explicitly (never misdecoded): FMO slice groups,
 * redundant pictures, separate colour planes,
 * monochrome / 4:2:2 / 4:4:4, bit depth over 8,
 * transform bypass, profiles beyond High.
 *
 * Normative constant tables (CABAC context init and
 * range/transition, CAVLC code lengths/codewords,
 * dequantisation init, chroma QP, deblock alpha/
 * beta, default scaling lists, me_cbp mapping) live
 * in h264tab.h, mechanically extracted from deb-src
 * packages by state/video-s2/gen-h264-tables.py -
 * constants only, no decoder code taken (the
 * MEDIA-S1 / AAC-S1 precedent).
 *
 * Integer-only, no malloc, no libc: all state lives
 * in struct h264dec (DPB included), allocated
 * statically by the caller.  Include exactly once.
 *
 * Input is one access unit (one MP4 sample) of
 * length-prefixed NAL units (length_size 1/2/4), or
 * Annex B when length_size is 0.  Output is one
 * RGB565 frame in presentation order per call when
 * the reorder buffer releases one (return 0, pts
 * reported), 1 when more input is needed, negative
 * on error.  Call with len 0 to drain at end of
 * stream / after a seek target is reached.
 *
 * Error discipline: a negative return leaves the
 * decoder needing a key frame (DPB cleared), so a
 * corrupt frame cannot poison later interframes
 * silently; h264dec_reset does the same on demand.
 * Dimensions over H264DEC_MAXW x H264DEC_MAXH are -4.
 */
#ifndef H264DEC_H
#define H264DEC_H

#include "h264tab.h"

#define H264DEC_MAXW 640
#define H264DEC_MAXH 480
#define H264_MB_W (H264DEC_MAXW / 16)   /* 40 */
#define H264_MB_H (H264DEC_MAXH / 16)   /* 30 */
#define H264_MAXMB (H264_MB_W * H264_MB_H)
#define H264_DPB 16          /* stored pictures */
#define H264_MAXREF 16
#define H264_RBSP_CAP (512 * 1024)

typedef unsigned char h264_u8;
typedef unsigned short h264_u16;
typedef unsigned int h264_u32;
typedef unsigned long long h264_u64;
typedef short h264_i16;
typedef signed char h264_i8;

static int h264_clip3(int lo, int hi, int v)
{
    return v < lo ? lo : v > hi ? hi : v;
}
static int h264_abs(int v) { return v < 0 ? -v : v; }

/* ---------- bit reader over one RBSP ---------- */
struct h264_br {
    const h264_u8 *p;
    const h264_u8 *end;
    h264_u32 cache;
    int bits;        /* valid bits in cache */
    int over;        /* read past end */
};
static void h264_br_init(struct h264_br *b,
                         const h264_u8 *p, int len)
{
    b->p = p;
    b->end = p + len;
    b->cache = 0;
    b->bits = 0;
    b->over = 0;
}
static int h264_br_bit(struct h264_br *b)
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
    return (int)((b->cache >> b->bits) & 1);
}
static h264_u32 h264_br_bits(struct h264_br *b, int n)
{
    h264_u32 v = 0;
    while (n-- > 0)
        v = (v << 1) | (h264_u32)h264_br_bit(b);
    return v;
}
static int h264_br_ue(struct h264_br *b)
{
    int zeros = 0;
    while (zeros < 31 && h264_br_bit(b) == 0)
        zeros++;
    if (zeros >= 31) {
        b->over = 1;
        return 0;
    }
    return (int)(((1u << zeros) - 1) +
                 h264_br_bits(b, zeros));
}
static int h264_br_se(struct h264_br *b)
{
    int v = h264_br_ue(b);
    return (v & 1) ? (v + 1) / 2 : -(v / 2);
}
/* byte position of the next unread bit, rounded up */
static int h264_br_bytepos(const struct h264_br *b,
                           const h264_u8 *base)
{
    return (int)(b->p - base);
}
static int h264_br_more(const struct h264_br *b)
{
    /* more_rbsp_data: bits remain beyond the stop
       bit and alignment zeros, i.e. at least two
       set bits remain */
    const h264_u8 *p = b->p;
    int set = 0, i;
    if (b->bits > 0) {
        h264_u32 rest = b->cache & ((1u << b->bits) - 1);
        while (rest) {
            set += (int)(rest & 1);
            rest >>= 1;
        }
    }
    for (i = 0; p + i < b->end && set <= 1; i++) {
        h264_u8 c = p[i];
        while (c) {
            set += c & 1;
            c >>= 1;
        }
    }
    return set > 1;
}
static int h264_bit(struct h264_br *b)
{
    return h264_br_bit(b);
}
static int h264_bits(struct h264_br *b, int n)
{
    return (int)h264_br_bits(b, n);
}
static int h264_ue(struct h264_br *b)
{
    return h264_br_ue(b);
}
static int h264_se(struct h264_br *b)
{
    return h264_br_se(b);
}
static int h264_more_rbsp_data(struct h264_br *b)
{
    return h264_br_more(b);
}
static int h264_te(struct h264_br *br, int max)
{
    if (max == 1)
        return !h264_br_bit(br);
    return h264_br_ue(br);
}

/* ---------- parameter sets ---------- */
struct h264_sps {
    int valid;
    int profile, level;
    int chroma_format;      /* 1 only */
    int log2_max_frame_num;
    int poc_type;
    int log2_max_poc_lsb;
    int delta_poc_always_zero;
    int offset_for_non_ref;
    int offset_for_top_to_bottom;
    int poc_cycle_len;
    int poc_cycle[256];
    int max_ref_frames;
    int gaps_allowed;
    int mb_w, mb_h;         /* coded size in MBs */
    int frame_mbs_only;
    int direct_8x8_inference;
    int crop_l, crop_r, crop_t, crop_b;
    int vui_reorder;        /* max_num_reorder, -1 */
    int vui_dpb;            /* max_dec_frame_buffering */
    h264_u8 scaling4[6][16];
    h264_u8 scaling8[2][64];
    int scaling_present;
};
struct h264_pps {
    int valid;
    int sps_id;
    int entropy_cabac;
    int bottom_field_poc_present;
    int num_ref_l0, num_ref_l1;
    int weighted_pred, weighted_bipred;
    int pic_init_qp;
    int chroma_qp_offset[2];
    int deblock_control_present;
    int constrained_intra;
    int redundant_pic_cnt_present;
    int transform_8x8;
    h264_u8 scaling4[6][16];
    h264_u8 scaling8[2][64];
    int scaling_present;
};

/* scaling list parse (spec 7.3.2.1.1); returns 0,
   or -2 when the list must be refused.  out receives
   the list in raster order (scan applied here). */
static const h264_u8 h264_zigzag4[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const h264_u8 h264_zigzag8[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14,
    21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60,
    61, 54, 47, 55, 62, 63
};
static int h264_scaling_list(struct h264_br *b,
                             h264_u8 *out, int size,
                             const h264_u8 *fallback,
                             const h264_u8 *deflt)
{
    int present = h264_br_bit(b);
    int last = 8, next = 8, i;
    const h264_u8 *scan = size == 16 ? h264_zigzag4
                                     : h264_zigzag8;
    if (!present) {
        for (i = 0; i < size; i++)
            out[i] = fallback[i];
        return 0;
    }
    for (i = 0; i < size; i++) {
        if (next != 0) {
            int delta = h264_br_se(b);
            next = (last + delta + 256) & 255;
            if (i == 0 && next == 0) {
                /* use default list */
                for (i = 0; i < size; i++)
                    out[i] = deflt[i];
                return 0;
            }
        }
        last = next ? next : last;
        out[scan[i]] = (h264_u8)last;
    }
    return 0;
}

/* VUI: only max_num_reorder_frames /
   max_dec_frame_buffering are wanted; the rest is
   parsed over.  Returns 0 or -1 malformed. */
static int h264_parse_vui(struct h264_br *b,
                          struct h264_sps *s)
{
    s->vui_reorder = -1;
    s->vui_dpb = -1;
    if (h264_br_bit(b)) {           /* aspect_ratio */
        int idc = (int)h264_br_bits(b, 8);
        if (idc == 255) {
            h264_br_bits(b, 16);
            h264_br_bits(b, 16);
        }
    }
    if (h264_br_bit(b))             /* overscan */
        h264_br_bit(b);
    if (h264_br_bit(b)) {           /* video_signal */
        h264_br_bits(b, 3);
        h264_br_bit(b);
        if (h264_br_bit(b)) {
            h264_br_bits(b, 8);
            h264_br_bits(b, 8);
            h264_br_bits(b, 8);
        }
    }
    if (h264_br_bit(b)) {           /* chroma_loc */
        h264_br_ue(b);
        h264_br_ue(b);
    }
    if (h264_br_bit(b)) {           /* timing */
        h264_br_bits(b, 32);
        h264_br_bits(b, 32);
        h264_br_bit(b);
    }
    /* nal_hrd / vcl_hrd */
    {
        int which;
        for (which = 0; which < 2; which++) {
            if (h264_br_bit(b)) {
                int cpb = h264_br_ue(b) + 1, i;
                if (cpb > 32)
                    return -1;
                h264_br_bits(b, 4);
                h264_br_bits(b, 4);
                for (i = 0; i < cpb; i++) {
                    h264_br_ue(b);
                    h264_br_ue(b);
                    h264_br_bit(b);
                }
                h264_br_bits(b, 5);
                h264_br_bits(b, 5);
                h264_br_bits(b, 5);
                h264_br_bits(b, 5);
            }
        }
    }
    if (h264_br_bit(b))             /* pic_struct */
        ;
    if (h264_br_bit(b)) {           /* bitstream_restr */
        h264_br_bit(b);             /* motion_vectors */
        h264_br_ue(b);              /* max_bytes_per_pic */
        h264_br_ue(b);              /* max_bits_per_mb */
        h264_br_ue(b);              /* log2_max_mv_length_h */
        h264_br_ue(b);              /* log2_max_mv_length_v */
        s->vui_reorder = h264_br_ue(b);
        s->vui_dpb = h264_br_ue(b);
    }
    return b->over ? -1 : 0;
}

static int h264_parse_sps(const h264_u8 *rbsp, int len,
                          struct h264_sps *s)
{
    struct h264_br b;
    int i;
    for (i = 0; i < (int)sizeof(*s); i++)
        ((h264_u8 *)s)[i] = 0;
    s->vui_reorder = -1;
    s->vui_dpb = -1;
    h264_br_init(&b, rbsp, len);
    s->profile = (int)h264_br_bits(&b, 8);
    h264_br_bits(&b, 8);            /* constraint flags */
    s->level = (int)h264_br_bits(&b, 8);
    h264_br_ue(&b);                 /* sps_id, caller
                                       checks range */
    if (s->profile != 66 && s->profile != 77 &&
        s->profile != 88 && s->profile != 100)
        return -2;
    s->chroma_format = 1;
    if (s->profile == 100) {
        s->chroma_format = h264_br_ue(&b);
        if (s->chroma_format == 3)
            h264_br_bit(&b);        /* separate planes */
        if (h264_br_ue(&b) != 0)    /* bit_depth_luma-8 */
            return -2;
        if (h264_br_ue(&b) != 0)    /* bit_depth_chroma */
            return -2;
        if (h264_br_bit(&b))        /* qpprime bypass */
            return -2;
        if (s->chroma_format != 1)
            return -2;
        s->scaling_present = h264_br_bit(&b);
        if (s->scaling_present) {
            /* 8 lists: 6x 4x4, 2x 8x8 */
            for (i = 0; i < 8; i++) {
                h264_u8 *out = i < 6 ? s->scaling4[i]
                                     : s->scaling8[i - 6];
                const h264_u8 *fb =
                    i == 0 ? h264_default_scaling4[0] :
                    i == 3 ? h264_default_scaling4[1] :
                    i == 6 ? h264_default_scaling8[0] :
                    i == 7 ? h264_default_scaling8[1] :
                    i < 6 ? s->scaling4[i - 1]
                          : s->scaling8[i - 7];
                const h264_u8 *df =
                    i < 3 ? h264_default_scaling4[0] :
                    i < 6 ? h264_default_scaling4[1] :
                    i == 6 ? h264_default_scaling8[0]
                           : h264_default_scaling8[1];
                h264_scaling_list(&b, out,
                                  i < 6 ? 16 : 64, fb, df);
            }
        }
    }
    if (!s->scaling_present) {
        int j;
        for (i = 0; i < 6; i++)
            for (j = 0; j < 16; j++)
                s->scaling4[i][j] = 16;
        for (i = 0; i < 2; i++)
            for (j = 0; j < 64; j++)
                s->scaling8[i][j] = 16;
    }
    s->log2_max_frame_num = h264_br_ue(&b) + 4;
    if (s->log2_max_frame_num > 16)
        return -2;
    s->poc_type = h264_br_ue(&b);
    if (s->poc_type == 0) {
        s->log2_max_poc_lsb = h264_br_ue(&b) + 4;
        if (s->log2_max_poc_lsb > 16)
            return -2;
    } else if (s->poc_type == 1) {
        s->delta_poc_always_zero = h264_br_bit(&b);
        s->offset_for_non_ref = h264_br_se(&b);
        s->offset_for_top_to_bottom = h264_br_se(&b);
        s->poc_cycle_len = h264_br_ue(&b);
        if (s->poc_cycle_len > 255)
            return -2;
        for (i = 0; i < s->poc_cycle_len; i++)
            s->poc_cycle[i] = h264_br_se(&b);
    } else if (s->poc_type != 2)
        return -2;
    s->max_ref_frames = h264_br_ue(&b);
    if (s->max_ref_frames > H264_MAXREF)
        return -2;
    s->gaps_allowed = h264_br_bit(&b);
    s->mb_w = h264_br_ue(&b) + 1;
    s->mb_h = h264_br_ue(&b) + 1;
    if (s->mb_w > H264_MB_W || s->mb_h > H264_MB_H)
        return -4;
    s->frame_mbs_only = h264_br_bit(&b);
    if (!s->frame_mbs_only) {
        h264_br_bit(&b);    /* mb_adaptive_frame_field */
        return -2;          /* field/MBAFF refused */
    }
    s->direct_8x8_inference = h264_br_bit(&b);
    if (h264_br_bit(&b)) {          /* frame_cropping */
        s->crop_l = h264_br_ue(&b);
        s->crop_r = h264_br_ue(&b);
        s->crop_t = h264_br_ue(&b);
        s->crop_b = h264_br_ue(&b);
    }
    if (h264_br_bit(&b))            /* vui */
        if (h264_parse_vui(&b, s) < 0)
            return -1;
    if (b.over)
        return -1;
    s->valid = 1;
    return 0;
}

static int h264_parse_pps(const h264_u8 *rbsp, int len,
                          struct h264_pps *p,
                          const struct h264_sps *sps)
{
    struct h264_br b;
    int i;
    for (i = 0; i < (int)sizeof(*p); i++)
        ((h264_u8 *)p)[i] = 0;
    h264_br_init(&b, rbsp, len);
    h264_br_ue(&b);                 /* pps_id */
    p->sps_id = h264_br_ue(&b);
    p->entropy_cabac = h264_br_bit(&b);
    p->bottom_field_poc_present = h264_br_bit(&b);
    if (h264_br_ue(&b) != 0)
        return -2;                  /* slice groups/FMO */
    p->num_ref_l0 = h264_br_ue(&b) + 1;
    p->num_ref_l1 = h264_br_ue(&b) + 1;
    if (p->num_ref_l0 > H264_MAXREF ||
        p->num_ref_l1 > H264_MAXREF)
        return -2;
    p->weighted_pred = h264_br_bit(&b);
    p->weighted_bipred = (int)h264_br_bits(&b, 2);
    p->pic_init_qp = h264_br_se(&b) + 26;
    h264_br_se(&b);                 /* pic_init_qs */
    p->chroma_qp_offset[0] = h264_br_se(&b);
    p->chroma_qp_offset[1] = p->chroma_qp_offset[0];
    p->deblock_control_present = h264_br_bit(&b);
    p->constrained_intra = h264_br_bit(&b);
    p->redundant_pic_cnt_present = h264_br_bit(&b);
    /* defaults from SPS scaling */
    if (sps) {
        int j;
        for (i = 0; i < 6; i++)
            for (j = 0; j < 16; j++)
                p->scaling4[i][j] = sps->scaling4[i][j];
        for (i = 0; i < 2; i++)
            for (j = 0; j < 64; j++)
                p->scaling8[i][j] = sps->scaling8[i][j];
    }
    if (h264_br_more(&b)) {
        int nlists;
        p->transform_8x8 = h264_br_bit(&b);
        p->scaling_present = h264_br_bit(&b);
        if (p->scaling_present) {
            nlists = 6 + (p->transform_8x8 ? 2 : 0);
            for (i = 0; i < nlists; i++) {
                h264_u8 *out = i < 6 ? p->scaling4[i]
                                     : p->scaling8[i - 6];
                /* pic list absent (spec 7.4.2.2):
                   SPS list when seq scaling is
                   present, else the default list
                   (i=0/3/6/7) or the previous pic
                   list - NOT flat 16 */
                const h264_u8 *fb =
                    (sps && sps->scaling_present)
                        ? (i < 6 ? sps->scaling4[i]
                                 : sps->scaling8[i - 6])
                    : i == 0 ? h264_default_scaling4[0]
                    : i == 3 ? h264_default_scaling4[1]
                    : i == 6 ? h264_default_scaling8[0]
                    : i == 7 ? h264_default_scaling8[1]
                    : i < 6 ? p->scaling4[i - 1]
                            : p->scaling8[i - 7];
                const h264_u8 *df =
                    i < 3 ? h264_default_scaling4[0] :
                    i < 6 ? h264_default_scaling4[1] :
                    i == 6 ? h264_default_scaling8[0]
                           : h264_default_scaling8[1];
                /* copy fallback first: out may alias
                   the SPS-derived default already in
                   place; scaling_list overwrites */
                {
                    h264_u8 fbc[64];
                    int j, sz = i < 6 ? 16 : 64;
                    for (j = 0; j < sz; j++)
                        fbc[j] = fb[j];
                    h264_scaling_list(&b, out, sz,
                                      fbc, df);
                }
            }
        }
        p->chroma_qp_offset[1] = h264_br_se(&b);
    }
    if (b.over)
        return -1;
    p->valid = 1;
    return 0;
}

/* ---------- picture / macroblock state ---------- */
/* Per-MB record kept with each stored picture: the
   deblocking filter, direct mode and MV prediction
   of later pictures read it.  mv/ref are per 4x4
   block (raster order within the MB), quarter-pel. */
struct h264_mbinfo {
    h264_i16 mv[2][16][2];
    h264_i8 ref[2][16];    /* ref list index, -1 none */
    h264_i8 refpic[2][16]; /* DPB slot, -1 none */
    h264_u8 type;          /* H264_MBT_* class */
    h264_u8 intra;         /* intra MB */
    h264_u8 skip;
    h264_i8 qp;
    h264_u8 cbp;           /* luma cbp bits + chroma<<4 */
    h264_u8 nz[24];        /* coeff counts: 16 luma,
                              4 Cb, 4 Cr (CAVLC nC /
                              CABAC cbf neighbours) */
    h264_u8 nz_dc[3];      /* DC block cbf: Y, Cb, Cr */
    h264_i8 intra_mode[16];/* 4x4/8x8 luma pred modes */
    h264_u8 transform8;
    h264_u8 direct;        /* B direct MB/sub parts */
    h264_u8 part_direct[16]; /* per-4x4 direct flag */
    h264_i8 chroma_mode;   /* intra chroma pred mode */
};
enum {
    H264_MBT_INTRA = 0,
    H264_MBT_P = 1,
    H264_MBT_B = 2,
    H264_MBT_SKIP = 3,
    H264_MBT_PCM = 4
};

struct h264_frame {
    h264_u8 y[H264DEC_MAXW * H264DEC_MAXH];
    h264_u8 u[(H264DEC_MAXW / 2) * (H264DEC_MAXH / 2)];
    h264_u8 v[(H264DEC_MAXW / 2) * (H264DEC_MAXH / 2)];
    struct h264_mbinfo mb[H264_MAXMB];
    int used;
    int ref;            /* 0 none, 1 short, 2 long */
    int long_term_idx;
    int frame_num;
    int frame_num_wrap;
    int poc;
    int poc_epoch;      /* increments at IDR/MMCO5
                           POC resets, for output
                           ordering across GOPs */
    int pts_ms;
    int output_needed;
    int mb_w, mb_h;
    int is_idr;
    int nal_ref_idc;
};

/* slice header, parsed */
struct h264_slice {
    int first_mb;
    int type;           /* 0 P, 1 B, 2 I */
    int pps_id;
    int frame_num;
    int idr;
    int poc_lsb;
    int delta_poc_bottom;
    int delta_poc[2];
    int direct_spatial;
    int num_ref[2];
    /* ref list modification: [list][i] idc/arg */
    int mod_n[2];
    int mod_idc[2][H264_MAXREF + 1];
    int mod_arg[2][H264_MAXREF + 1];
    /* weighted prediction */
    int luma_log2_denom, chroma_log2_denom;
    int weight[2][H264_MAXREF][3];
    int offset[2][H264_MAXREF][3];
    int weight_present[2][H264_MAXREF];
    /* dec_ref_pic_marking */
    int no_output_prior, long_term_ref_flag;
    int mmco_n;
    int mmco[32][3];    /* op, arg1, arg2 */
    int cabac_init_idc;
    int slice_qp;
    int deblock_disable;
    int deblock_alpha_off, deblock_beta_off;
    const struct h264_sps *sps;
    const struct h264_pps *pps;
};

/* CABAC engine (spec 9.3.3.2 arithmetic):
   codIRange/codIOffset in the 9-bit spec form. */
struct h264_cabac {
    const h264_u8 *p;
    const h264_u8 *end;
    int bitpos;         /* bits consumed in *p[-1].. */
    unsigned range;     /* codIRange */
    unsigned offset;    /* codIOffset */
    h264_u8 state[1024];/* (pStateIdx<<1)|valMPS */
    int over;
};
static int h264_cabac_nextbit(struct h264_cabac *c)
{
    int bit;
    if (c->p >= c->end) {
        c->over = 1;
        return 0;
    }
    bit = (*c->p >> (7 - c->bitpos)) & 1;
    if (++c->bitpos == 8) {
        c->bitpos = 0;
        c->p++;
    }
    return bit;
}
static void h264_cabac_init(struct h264_cabac *c,
                            const h264_u8 *p, int len,
                            const signed char (*init)[2],
                            int qp)
{
    int i;
    c->p = p;
    c->end = p + len;
    c->bitpos = 0;
    c->range = 510;
    c->offset = 0;
    c->over = 0;
    for (i = 0; i < 9; i++)
        c->offset = (c->offset << 1) |
                    (unsigned)h264_cabac_nextbit(c);
    for (i = 0; i < 1024; i++) {
        int m = init[i][0], n = init[i][1];
        int pre = h264_clip3(1, 126,
                             ((m * h264_clip3(0, 51, qp)) >> 4) + n);
        /* x264 state encoding (matches the
           transition / range_lps tables):
           pState = min(pre, 127-pre), MPS = pre>>6 */
        {
            int ps = pre < 127 - pre ? pre : 127 - pre;
            c->state[i] =
                (h264_u8)((ps << 1) | (pre >> 6));
        }
    }
}
static void h264_cabac_renorm(struct h264_cabac *c)
{
    while (c->range < 256) {
        c->range <<= 1;
        c->offset = ((c->offset << 1) |
                     (unsigned)h264_cabac_nextbit(c)) & 0x1FF;
    }
}
static int h264_cabac_bin(struct h264_cabac *c, int ctx)
{
    int state = c->state[ctx];
    int pstate = state >> 1;
    int mps = state & 1;
    int qidx = (int)(c->range >> 6) - 4;
    int range_lps, bin;
    if (qidx < 0)
        qidx = 0;
    if (qidx > 3)
        qidx = 3;
    range_lps = h264_cabac_range_lps[pstate][qidx];
    c->range -= (unsigned)range_lps;
    if (c->offset >= c->range) {
        bin = !mps;
        c->offset -= c->range;
        c->range = (unsigned)range_lps;
    } else {
        bin = mps;
    }
    c->state[ctx] = h264_cabac_transition[state][bin];
    h264_cabac_renorm(c);
#ifdef H264_DEBUG
    {
        static int cab_n;
        if (cab_n < 100000)
            fprintf(stderr, "cab %d ctx=%d bin=%d range=%u off=%u state=%d\n",
                    cab_n, ctx, bin, c->range, c->offset, state);
        cab_n++;
    }
#endif
    return bin;
}
static int h264_cabac_bypass(struct h264_cabac *c)
{
    int bin;
    c->offset = (c->offset << 1) |
                (unsigned)h264_cabac_nextbit(c);
    if (c->offset >= c->range) {
        bin = 1;
        c->offset -= c->range;
    } else {
        bin = 0;
    }
    return bin;
}
static int h264_cabac_bypass_sign(struct h264_cabac *c,
                                  int val)
{
    /* returns val or -val by one bypass bin */
    return h264_cabac_bypass(c) ? -val : val;
}
static int h264_cabac_terminate(struct h264_cabac *c)
{
    c->range -= 2;
    if (c->offset >= c->range)
        return 1;
    h264_cabac_renorm(c);
    return 0;
}

/* ---------- decoder state ---------- */
struct h264dec {
    struct h264_sps sps[32];
    struct h264_pps pps[64];
    struct h264_frame frames[H264_DPB + 1];
    int cur;            /* frames[] slot being decoded */
    int have_ref;       /* a reference picture exists */
    int need_key;       /* after error/reset */
    int base_poc;       /* POC of first IDR after reset */
    int have_base;
    int poc_epoch;      /* current output-order epoch */
    /* POC / frame_num history (previous reference) */
    int prev_poc_msb, prev_poc_lsb;
    int prev_frame_num, prev_frame_num_offset;
    int prev_ref_frame_num;
    /* current picture assembly */
    int pic_started;
    int pic_frame_num, pic_poc, pic_idr, pic_ref_idc;
    int pic_pts_ms;
    int pic_sps, pic_pps;
    int pic_mb_w, pic_mb_h;
    int pic_complete_mb;    /* MBs decoded so far */
    int pic_slice_type;     /* first slice type */
    struct h264_slice pic_slice; /* first slice hdr */
    h264_i16 slice_of_mb[H264_MAXMB];
    int slice_counter;
    /* per-slice deblock params [idc, alpha, beta] */
    h264_i8 slice_deblock[64][3];
    int last_out_slot;  /* most recent output frame */
    int last_out_poc;
    int out_w, out_h;   /* cropped output size */
    /* output queue (frame slots, POC order) */
    int out_queue[H264_DPB + 1];
    int out_n;
    int reorder;        /* max_num_reorder_frames */
    /* per-slice working state */
    struct h264_slice sl;
    int reflist[2][H264_MAXREF];
    int nref[2];
    int col_pic;        /* co-located frame slot, -1 */
    int qp;             /* current MB QP */
    int last_qp_delta;
    struct h264_cabac cabac;
    /* mvd values of the current picture per 4x4
       (CABAC mvd context neighbours) */
    h264_i16 mvd_cache[H264_MAXMB][2][16][2];
    h264_u8 rbsp[H264_RBSP_CAP];
    /* residual scratch */
    h264_i16 coeff[64];
    int err;
};

static void h264dec_init(struct h264dec *d)
{
    int i;
    for (i = 0; i < (int)sizeof(*d); i++)
        ((h264_u8 *)d)[i] = 0;
    d->cur = -1;
    d->col_pic = -1;
    d->need_key = 1;
    d->reorder = 4;
}
static void h264dec_reset(struct h264dec *d)
{
    int i;
    for (i = 0; i <= H264_DPB; i++) {
        d->frames[i].used = 0;
        d->frames[i].ref = 0;
        d->frames[i].output_needed = 0;
    }
    d->cur = -1;
    d->have_ref = 0;
    d->need_key = 1;
    d->have_base = 0;
    d->pic_started = 0;
    d->out_n = 0;
    d->prev_poc_msb = 0;
    d->prev_poc_lsb = 0;
    d->prev_frame_num = 0;
    d->prev_frame_num_offset = 0;
    d->prev_ref_frame_num = 0;
}

/* strip emulation-prevention bytes; returns RBSP
   length or -1 when over capacity */
static int h264_unescape(struct h264dec *d,
                         const h264_u8 *p, int len)
{
    int i, o = 0, zeros = 0;
    for (i = 0; i < len; i++) {
        h264_u8 c = p[i];
        if (zeros >= 2 && c == 3) {
            zeros = 0;
            continue;
        }
        if (o >= H264_RBSP_CAP)
            return -1;
        d->rbsp[o++] = c;
        zeros = c == 0 ? zeros + 1 : 0;
    }
    return o;
}

/* ---------- slice header ---------- */
static int h264_parse_slice_header(
    struct h264dec *d, const h264_u8 *rbsp, int len,
    int nal_type, int nal_ref_idc,
    struct h264_slice *sl, struct h264_br *br_out)
{
    struct h264_br b;
    int i, list;
    for (i = 0; i < (int)sizeof(*sl); i++)
        ((h264_u8 *)sl)[i] = 0;
    sl->idr = nal_type == 5;
    h264_br_init(&b, rbsp, len);
    sl->first_mb = h264_br_ue(&b);
    {
        int st = h264_br_ue(&b);
        if (st > 9)
            return -1;
        sl->type = st % 5;
        if (sl->type == 3 || sl->type == 4)
            return -2;      /* SP/SI refused */
    }
    sl->pps_id = h264_br_ue(&b);
    if (sl->pps_id >= 64 || !d->pps[sl->pps_id].valid)
        return -1;
    sl->pps = &d->pps[sl->pps_id];
    if (sl->pps->sps_id >= 32 ||
        !d->sps[sl->pps->sps_id].valid)
        return -1;
    sl->sps = &d->sps[sl->pps->sps_id];
    sl->frame_num = (int)h264_br_bits(
        &b, sl->sps->log2_max_frame_num);
    if (sl->idr)
        h264_br_ue(&b);             /* idr_pic_id */
    if (sl->sps->poc_type == 0) {
        sl->poc_lsb = (int)h264_br_bits(
            &b, sl->sps->log2_max_poc_lsb);
        if (sl->pps->bottom_field_poc_present)
            sl->delta_poc_bottom = h264_br_se(&b);
    } else if (sl->sps->poc_type == 1 &&
               !sl->sps->delta_poc_always_zero) {
        sl->delta_poc[0] = h264_br_se(&b);
        if (sl->pps->bottom_field_poc_present)
            sl->delta_poc[1] = h264_br_se(&b);
    }
    if (sl->pps->redundant_pic_cnt_present) {
        if (h264_br_ue(&b) != 0)
            return -2;      /* redundant pic refused */
    }
    if (sl->type == 1)              /* B */
        sl->direct_spatial = h264_br_bit(&b);
    sl->num_ref[0] = sl->pps->num_ref_l0;
    sl->num_ref[1] = sl->pps->num_ref_l1;
    if (sl->type == 0 || sl->type == 1) {
        if (h264_br_bit(&b)) {      /* override */
            sl->num_ref[0] = h264_br_ue(&b) + 1;
            if (sl->type == 1)
                sl->num_ref[1] = h264_br_ue(&b) + 1;
        }
        if (sl->num_ref[0] > H264_MAXREF ||
            sl->num_ref[1] > H264_MAXREF)
            return -2;
        /* ref_pic_list_modification */
        for (list = 0; list < 2; list++) {
            if (list == 1 && sl->type != 1)
                break;
            sl->mod_n[list] = 0;
            if (h264_br_bit(&b)) {
                for (;;) {
                    int idc = h264_br_ue(&b);
                    int arg = 0;
                    if (idc == 3)
                        break;
                    if (idc > 3)
                        return -1;
                    arg = h264_br_ue(&b);
                    if (sl->mod_n[list] >= H264_MAXREF)
                        return -1;
                    sl->mod_idc[list][sl->mod_n[list]] =
                        idc;
                    sl->mod_arg[list][sl->mod_n[list]] =
                        arg;
                    sl->mod_n[list]++;
                }
            }
        }
        /* pred_weight_table */
        if ((sl->pps->weighted_pred && sl->type == 0) ||
            (sl->pps->weighted_bipred == 1 &&
             sl->type == 1)) {
            sl->luma_log2_denom = h264_br_ue(&b);
            sl->chroma_log2_denom = h264_br_ue(&b);
            if (sl->luma_log2_denom > 7 ||
                sl->chroma_log2_denom > 7)
                return -2;
            for (list = 0; list < 2; list++) {
                if (list == 1 && sl->type != 1)
                    break;
                for (i = 0; i < sl->num_ref[list]; i++) {
                    int comp;
                    sl->weight_present[list][i] = 0;
                    for (comp = 0; comp < 3; comp++) {
                        sl->weight[list][i][comp] =
                            1 << (comp == 0
                                      ? sl->luma_log2_denom
                                      : sl->chroma_log2_denom);
                        sl->offset[list][i][comp] = 0;
                    }
                    if (h264_br_bit(&b)) {
                        sl->weight_present[list][i] = 1;
                        sl->weight[list][i][0] =
                            h264_br_se(&b);
                        sl->offset[list][i][0] =
                            h264_br_se(&b);
                    }
                    if (h264_br_bit(&b)) {
                        sl->weight_present[list][i] = 1;
                        for (comp = 1; comp < 3; comp++) {
                            sl->weight[list][i][comp] =
                                h264_br_se(&b);
                            sl->offset[list][i][comp] =
                                h264_br_se(&b);
                        }
                    }
                }
            }
        }
    }
    /* dec_ref_pic_marking */
    sl->mmco_n = 0;
    if (nal_ref_idc != 0) {
        if (sl->idr) {
            sl->no_output_prior = h264_br_bit(&b);
            sl->long_term_ref_flag = h264_br_bit(&b);
        } else if (h264_br_bit(&b)) {
            for (;;) {
                int op = h264_br_ue(&b);
                int a1 = 0, a2 = 0;
                if (op == 0)
                    break;
                if (op > 6)
                    return -1;
                if (op == 1 || op == 3)
                    a1 = h264_br_ue(&b);
                if (op == 2)
                    a1 = h264_br_ue(&b);
                if (op == 3 || op == 6)
                    a2 = h264_br_ue(&b);
                if (op == 4)
                    a1 = h264_br_ue(&b);
                if (sl->mmco_n >= 32)
                    return -1;
                sl->mmco[sl->mmco_n][0] = op;
                sl->mmco[sl->mmco_n][1] = a1;
                sl->mmco[sl->mmco_n][2] = a2;
                sl->mmco_n++;
            }
        }
    }
    if (sl->pps->entropy_cabac && sl->type != 2)
        sl->cabac_init_idc = h264_br_ue(&b);
    if (sl->cabac_init_idc > 2)
        return -1;
    sl->slice_qp = sl->pps->pic_init_qp +
                   h264_br_se(&b);
    if (sl->slice_qp < 0 || sl->slice_qp > 51)
        return -1;
    sl->deblock_disable = 0;
    sl->deblock_alpha_off = 0;
    sl->deblock_beta_off = 0;
    if (sl->pps->deblock_control_present) {
        sl->deblock_disable = h264_br_ue(&b);
        if (sl->deblock_disable > 2)
            return -1;
        if (sl->deblock_disable != 1) {
            sl->deblock_alpha_off = h264_br_se(&b) * 2;
            sl->deblock_beta_off = h264_br_se(&b) * 2;
        }
    }
    if (b.over)
        return -1;
    *br_out = b;
    return 0;
}

/* ---------- POC (spec 8.2.1) ---------- */
static int h264_compute_poc(struct h264dec *d,
                            const struct h264_slice *sl,
                            int nal_ref_idc)
{
    const struct h264_sps *sps = sl->sps;
    int poc;
    if (sps->poc_type == 0) {
        int max_lsb = 1 << sps->log2_max_poc_lsb;
        int prev_msb = sl->idr ? 0 : d->prev_poc_msb;
        int prev_lsb = sl->idr ? 0 : d->prev_poc_lsb;
        int msb;
        if (sl->poc_lsb < prev_lsb &&
            prev_lsb - sl->poc_lsb >= max_lsb / 2)
            msb = prev_msb + max_lsb;
        else if (sl->poc_lsb > prev_lsb &&
                 sl->poc_lsb - prev_lsb > max_lsb / 2)
            msb = prev_msb - max_lsb;
        else
            msb = prev_msb;
        poc = msb + sl->poc_lsb;
        if (nal_ref_idc != 0) {
            d->prev_poc_msb = msb;
            d->prev_poc_lsb = sl->poc_lsb;
        }
        return poc;
    }
    if (sps->poc_type == 1) {
        int max_fn = 1 << sps->log2_max_frame_num;
        int fn_offset;
        int abs_fn, poc_cycle_cnt, frame_num_in_cycle;
        int expected_poc = 0, i;
        if (sl->idr)
            fn_offset = 0;
        else if (d->prev_ref_frame_num > sl->frame_num)
            fn_offset = d->prev_frame_num_offset + max_fn;
        else
            fn_offset = d->prev_frame_num_offset;
        if (sps->poc_cycle_len != 0)
            abs_fn = fn_offset + sl->frame_num;
        else
            abs_fn = 0;
        if (nal_ref_idc == 0 && abs_fn > 0)
            abs_fn--;
        if (abs_fn > 0) {
            int cycle_poc = 0;
            poc_cycle_cnt = (abs_fn - 1) /
                            sps->poc_cycle_len;
            frame_num_in_cycle = (abs_fn - 1) %
                                 sps->poc_cycle_len;
            for (i = 0; i < sps->poc_cycle_len; i++)
                cycle_poc += sps->poc_cycle[i];
            expected_poc = poc_cycle_cnt * cycle_poc;
            for (i = 0; i <= frame_num_in_cycle; i++)
                expected_poc += sps->poc_cycle[i];
        }
        if (nal_ref_idc == 0)
            expected_poc += sps->offset_for_non_ref;
        poc = expected_poc + sl->delta_poc[0];
        if (nal_ref_idc != 0) {
            d->prev_frame_num_offset = fn_offset;
            d->prev_ref_frame_num = sl->frame_num;
        }
        return poc;
    }
    /* poc_type 2 */
    {
        int max_fn = 1 << sps->log2_max_frame_num;
        int fn_offset;
        if (sl->idr)
            fn_offset = 0;
        else if (d->prev_ref_frame_num > sl->frame_num)
            fn_offset = d->prev_frame_num_offset + max_fn;
        else
            fn_offset = d->prev_frame_num_offset;
        if (sl->idr)
            poc = 0;
        else if (nal_ref_idc == 0)
            poc = 2 * (fn_offset + sl->frame_num) - 1;
        else
            poc = 2 * (fn_offset + sl->frame_num);
        if (nal_ref_idc != 0) {
            d->prev_frame_num_offset = fn_offset;
            d->prev_ref_frame_num = sl->frame_num;
        }
        return poc;
    }
}

/* ---------- DPB ---------- */
static int h264_dpb_alloc(struct h264dec *d)
{
    int i;
    for (i = 0; i <= H264_DPB; i++)
        if (!d->frames[i].used)
            return i;
    return -1;
}
static int h264_ref_count(struct h264dec *d)
{
    int i, n = 0;
    for (i = 0; i <= H264_DPB; i++)
        if (d->frames[i].used && d->frames[i].ref)
            n++;
    return n;
}
/* remove output-done non-reference pictures */
static void h264_dpb_gc(struct h264dec *d)
{
    int i;
    for (i = 0; i <= H264_DPB; i++) {
        struct h264_frame *f = &d->frames[i];
        if (f->used && !f->ref && !f->output_needed &&
            i != d->cur)
            f->used = 0;
    }
}
/* queue a finished picture for output in POC order.
   POC resets at IDR (and MMCO 5), so order by
   (poc_epoch, poc): pictures queued from the
   previous GOP must output before the IDR that
   resets POC to 0, not after it. */
static void h264_output_queue(struct h264dec *d, int slot)
{
    int i = d->out_n;
    d->frames[slot].output_needed = 1;
    while (i > 0 &&
           (d->frames[d->out_queue[i - 1]].poc_epoch >
                d->frames[slot].poc_epoch ||
            (d->frames[d->out_queue[i - 1]].poc_epoch ==
                 d->frames[slot].poc_epoch &&
             d->frames[d->out_queue[i - 1]].poc >
                 d->frames[slot].poc))) {
        d->out_queue[i] = d->out_queue[i - 1];
        i--;
    }
    d->out_queue[i] = slot;
    d->out_n++;
}
/* sliding-window marking before storing current */
static void h264_sliding_window(struct h264dec *d,
                                const struct h264_sps *sps)
{
    while (h264_ref_count(d) >=
           (sps->max_ref_frames > 0
                ? sps->max_ref_frames : 1)) {
        /* unmark the short-term ref with the
           smallest frame_num_wrap */
        int i, best = -1;
        for (i = 0; i <= H264_DPB; i++) {
            struct h264_frame *f = &d->frames[i];
            if (f->used && f->ref == 1 &&
                (best < 0 ||
                 f->frame_num_wrap <
                     d->frames[best].frame_num_wrap))
                best = i;
        }
        if (best < 0)
            break;
        d->frames[best].ref = 0;
    }
    h264_dpb_gc(d);
}
static int h264_find_short_ref(struct h264dec *d,
                               int frame_num_wrap)
{
    int i;
    for (i = 0; i <= H264_DPB; i++) {
        struct h264_frame *f = &d->frames[i];
        if (f->used && f->ref == 1 &&
            f->frame_num_wrap == frame_num_wrap)
            return i;
    }
    return -1;
}
static int h264_find_long_ref(struct h264dec *d, int idx)
{
    int i;
    for (i = 0; i <= H264_DPB; i++) {
        struct h264_frame *f = &d->frames[i];
        if (f->used && f->ref == 2 &&
            f->long_term_idx == idx)
            return i;
    }
    return -1;
}
/* apply MMCO / IDR marking for the finished picture
   in slot cur; returns 0 or -1 */
static int h264_mark_picture(struct h264dec *d,
                             const struct h264_slice *sl,
                             int nal_ref_idc)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int i;
    if (sl->idr) {
        if (sl->no_output_prior) {
            for (i = 0; i <= H264_DPB; i++)
                if (i != d->cur)
                    d->frames[i].output_needed = 0;
            d->out_n = 0;
        }
        for (i = 0; i <= H264_DPB; i++)
            if (i != d->cur)
                d->frames[i].ref = 0;
        if (nal_ref_idc != 0) {
            if (sl->long_term_ref_flag) {
                cur->ref = 2;
                cur->long_term_idx = 0;
            } else {
                cur->ref = 1;
            }
        }
        h264_dpb_gc(d);
        return 0;
    }
    if (nal_ref_idc == 0)
        return 0;
    if (sl->mmco_n == 0) {
        h264_sliding_window(d, sl->sps);
        cur->ref = 1;
        return 0;
    }
    cur->ref = 1;   /* provisional; MMCO 6 may change */
    for (i = 0; i < sl->mmco_n; i++) {
        int op = sl->mmco[i][0];
        int a1 = sl->mmco[i][1], a2 = sl->mmco[i][2];
        int max_fn = 1 << sl->sps->log2_max_frame_num;
        int slot;
        switch (op) {
        case 1:     /* short -> unused */
            slot = h264_find_short_ref(
                d, cur->frame_num_wrap -
                       (a1 + 1));
            if (slot >= 0)
                d->frames[slot].ref = 0;
            break;
        case 2:     /* long -> unused */
            slot = h264_find_long_ref(d, a1);
            if (slot >= 0)
                d->frames[slot].ref = 0;
            break;
        case 3:     /* short -> long a2 */
            slot = h264_find_short_ref(
                d, cur->frame_num_wrap - (a1 + 1));
            {
                int old = h264_find_long_ref(d, a2);
                if (old >= 0 && old != slot)
                    d->frames[old].ref = 0;
            }
            if (slot >= 0) {
                d->frames[slot].ref = 2;
                d->frames[slot].long_term_idx = a2;
            }
            break;
        case 4: {   /* max long-term index = a1-1 */
            int j;
            for (j = 0; j <= H264_DPB; j++) {
                struct h264_frame *f = &d->frames[j];
                if (f->used && f->ref == 2 &&
                    f->long_term_idx >= a1)
                    f->ref = 0;
            }
            break;
        }
        case 5:     /* all unused, frame_num reset */
            for (slot = 0; slot <= H264_DPB; slot++)
                if (slot != d->cur)
                    d->frames[slot].ref = 0;
            cur->frame_num = 0;
            cur->frame_num_wrap = 0;
            cur->poc = 0;
            /* POC reset: new output-order epoch */
            cur->poc_epoch = ++d->poc_epoch;
            d->prev_poc_msb = 0;
            d->prev_poc_lsb = 0;
            break;
        case 6: {   /* current -> long a2 */
            int old = h264_find_long_ref(d, a2);
            if (old >= 0 && old != d->cur)
                d->frames[old].ref = 0;
            cur->ref = 2;
            cur->long_term_idx = a2;
            break;
        }
        default:
            return -1;
        }
        (void)max_fn;
    }
    h264_dpb_gc(d);
    return 0;
}

/* ---------- reference lists (spec 8.2.4) ---------- */
static int h264_build_ref_lists(struct h264dec *d,
                                const struct h264_slice *sl)
{
    int i, j, list;
    int cur_fn_wrap = d->frames[d->cur].frame_num_wrap;
    /* collect short-term refs sorted by frame_num_wrap
       descending (most recent first) and long-term
       by index ascending */
    int shorts[H264_DPB + 1], nshort = 0;
    int longs[H264_DPB + 1], nlong = 0;
    for (i = 0; i <= H264_DPB; i++) {
        struct h264_frame *f = &d->frames[i];
        if (!f->used || i == d->cur)
            continue;
        if (f->ref == 1)
            shorts[nshort++] = i;
        else if (f->ref == 2)
            longs[nlong++] = i;
    }
    for (i = 0; i < nshort; i++)
        for (j = i + 1; j < nshort; j++)
            if (d->frames[shorts[j]].frame_num_wrap >
                d->frames[shorts[i]].frame_num_wrap) {
                int t = shorts[i];
                shorts[i] = shorts[j];
                shorts[j] = t;
            }
#ifdef H264_DEBUG
    fprintf(stderr,
            "reflist type=%d nshort=%d nlong=%d numref=%d/%d mmco=%d\n",
            sl->type, nshort, nlong, sl->num_ref[0],
            sl->num_ref[1], sl->mmco_n);
    for (i = 0; i <= H264_DPB; i++) {
        struct h264_frame *f = &d->frames[i];
        if (f->used)
            fprintf(stderr,
                    " dpb %d%s poc=%d fn=%d wrap=%d ref=%d out=%d\n",
                    i, i == d->cur ? "*" : "", f->poc,
                    f->frame_num, f->frame_num_wrap,
                    f->ref, f->output_needed);
    }
#endif
    for (i = 0; i < nlong; i++)
        for (j = i + 1; j < nlong; j++)
            if (d->frames[longs[j]].long_term_idx <
                d->frames[longs[i]].long_term_idx) {
                int t = longs[i];
                longs[i] = longs[j];
                longs[j] = t;
            }
    if (sl->type == 0) {            /* P */
        int n = 0;
        for (i = 0; i < nshort && n < H264_MAXREF; i++)
            d->reflist[0][n++] = shorts[i];
        for (i = 0; i < nlong && n < H264_MAXREF; i++)
            d->reflist[0][n++] = longs[i];
        d->nref[0] = sl->num_ref[0];
        d->nref[1] = 0;
        if (n == 0)
            return -1;
        /* num_ref may exceed the available refs;
           list modification can then create
           duplicate entries (x264 does this) */
        for (i = n; i < H264_MAXREF; i++)
            d->reflist[0][i] = -1;
    } else if (sl->type == 1) {     /* B */
        int cur_poc = d->frames[d->cur].poc;
        int before[H264_DPB + 1], nb = 0;
        int after[H264_DPB + 1], na = 0;
        for (i = 0; i < nshort; i++) {
            if (d->frames[shorts[i]].poc < cur_poc)
                before[nb++] = shorts[i];
            else
                after[na++] = shorts[i];
        }
        /* before: POC descending; after: POC ascending */
        for (i = 0; i < nb; i++)
            for (j = i + 1; j < nb; j++)
                if (d->frames[before[j]].poc >
                    d->frames[before[i]].poc) {
                    int t = before[i];
                    before[i] = before[j];
                    before[j] = t;
                }
        for (i = 0; i < na; i++)
            for (j = i + 1; j < na; j++)
                if (d->frames[after[j]].poc <
                    d->frames[after[i]].poc) {
                    int t = after[i];
                    after[i] = after[j];
                    after[j] = t;
                }
        for (list = 0; list < 2; list++) {
            int n = 0;
            const int *first = list == 0 ? before : after;
            int nf = list == 0 ? nb : na;
            const int *second = list == 0 ? after : before;
            int ns = list == 0 ? na : nb;
            for (i = 0; i < nf && n < H264_MAXREF; i++)
                d->reflist[list][n++] = first[i];
            for (i = 0; i < ns && n < H264_MAXREF; i++)
                d->reflist[list][n++] = second[i];
            for (i = 0; i < nlong && n < H264_MAXREF; i++)
                d->reflist[list][n++] = longs[i];
            d->nref[list] = sl->num_ref[list];
            if (n == 0)
                return -1;
            for (i = n; i < H264_MAXREF; i++)
                d->reflist[list][i] = -1;
        }
        /* identical lists with >1 entry: swap first
           two of L1 (spec 8.2.4.2.3) */
        if (d->nref[1] > 1) {
            int same = 1;
            for (i = 0; i < d->nref[0] &&
                        i < d->nref[1]; i++)
                if (d->reflist[0][i] != d->reflist[1][i])
                    same = 0;
            if (same) {
                int t = d->reflist[1][0];
                d->reflist[1][0] = d->reflist[1][1];
                d->reflist[1][1] = t;
            }
        }
    } else {
        d->nref[0] = d->nref[1] = 0;
        return 0;
    }
    /* list modification */
    for (list = 0; list < 2; list++) {
        int ref_idx = 0;
        int pred_pic_num =
            d->frames[d->cur].frame_num;
        if (list == 1 && sl->type != 1)
            break;
        for (i = 0; i < sl->mod_n[list]; i++) {
            int idc = sl->mod_idc[list][i];
            int arg = sl->mod_arg[list][i];
            int slot = -1, k;
            if (idc == 0 || idc == 1) {
                int max_fn =
                    1 << sl->sps->log2_max_frame_num;
                int pic_num;
                if (idc == 0) {
                    pic_num = pred_pic_num - (arg + 1);
                    if (pic_num < 0)
                        pic_num += max_fn;
                } else {
                    pic_num = pred_pic_num + (arg + 1);
                    if (pic_num >= max_fn)
                        pic_num -= max_fn;
                }
                pred_pic_num = pic_num;
                /* pic_num is frame_num; find the
                   short-term ref with that frame_num
                   nearest below current wrap */
                for (k = 0; k <= H264_DPB; k++) {
                    struct h264_frame *f = &d->frames[k];
                    if (f->used && f->ref == 1 &&
                        f->frame_num == pic_num &&
                        f->frame_num_wrap <= cur_fn_wrap &&
                        (slot < 0 ||
                         f->frame_num_wrap >
                             d->frames[slot].frame_num_wrap))
                        slot = k;
                }
            } else if (idc == 2) {
                slot = h264_find_long_ref(d, arg);
            }
            if (slot < 0)
                return -1;
            /* insert slot at ref_idx: shift right
               up to its later duplicate if present,
               else to the end of the active list
               (dropping the last entry) */
            {
                int pos = d->nref[list] - 1;
                if (ref_idx >= d->nref[list])
                    return -1;
                for (k = ref_idx; k < d->nref[list]; k++)
                    if (d->reflist[list][k] == slot) {
                        pos = k;
                        break;
                    }
                for (k = pos; k > ref_idx; k--)
                    d->reflist[list][k] =
                        d->reflist[list][k - 1];
                d->reflist[list][ref_idx] = slot;
                ref_idx++;
            }
        }
    }
    /* fill any still-empty active entries with
       the first entry (missing-ref concealment,
       same as ffmpeg's default_ref fill) */
    for (list = 0; list < 2; list++) {
        if (list == 1 && sl->type != 1)
            break;
        if (d->nref[list] > 0 &&
            d->reflist[list][0] < 0)
            return -1;
        for (i = 1; i < d->nref[list]; i++)
            if (d->reflist[list][i] < 0)
                d->reflist[list][i] =
                    d->reflist[list][0];
    }
    /* co-located picture: first L1 entry for B */
    d->col_pic = -1;
    if (sl->type == 1 && d->nref[1] > 0)
        d->col_pic = d->reflist[1][0];
    return 0;
}

/* ---------- reconstruction helpers ---------- */
/* 4x4 luma block index (residual scan order) from
   raster (bx,by) within the MB */
static const h264_u8 h264_blk4_idx[16] = {
    0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15
};
/* raster (bx,by) from block index */
static const h264_u8 h264_blk4_xy[16][2] = {
    {0,0},{1,0},{0,1},{1,1},{2,0},{3,0},{2,1},{3,1},
    {0,2},{1,2},{0,3},{1,3},{2,2},{3,2},{2,3},{3,3}
};
static int h264_clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}
/* Is the sample at picture coords (x,y) available
   for intra prediction of MB (mbx,mby) whose current
   4x4 block scan index is cur_blk (16 = whole MB /
   chroma / 16x16, neighbour MBs only)? */
static int h264_sample_avail(struct h264dec *d,
                             int mbx, int mby,
                             int x, int y, int cur_blk)
{
    int mb_w = d->pic_mb_w, mb_h = d->pic_mb_h;
    int nmbx, nmby, nmb, cur_mb;
    if (x < 0 || y < 0 || x >= mb_w * 16 ||
        y >= mb_h * 16)
        return 0;
    nmbx = x >> 4;
    nmby = y >> 4;
    nmb = nmby * mb_w + nmbx;
    cur_mb = mby * mb_w + mbx;
    if (nmb == cur_mb) {
        int blk = h264_blk4_idx[((y & 15) >> 2) * 4 +
                                ((x & 15) >> 2)];
        return blk < cur_blk;
    }
    if (d->slice_of_mb[nmb] != d->slice_counter)
        return 0;
    if (d->sl.pps->constrained_intra &&
        !d->frames[d->cur].mb[nmb].intra)
        return 0;
    return 1;
}
/* gather intra reference samples for a 4x4 block at
   picture (x0,y0): p[-1..7] top row in top[0..8]
   (top[0] = corner p[-1][-1]), left[0..3].
   Unavailable handling per spec 8.3.1.2. */
static void h264_intra_refs4(struct h264dec *d,
                             int mbx, int mby,
                             int x0, int y0, int cur_blk,
                             const h264_u8 *plane,
                             int stride, int chroma,
                             int top[9], int left[4],
                             int *have_top, int *have_left)
{
    int i;
    *have_top = h264_sample_avail(d, mbx, mby, x0,
                                  y0 - 1, cur_blk);
    *have_left = h264_sample_avail(d, mbx, mby, x0 - 1,
                                   y0, cur_blk);
    (void)chroma;
    for (i = 0; i < 4; i++) {
        top[1 + i] = *have_top
            ? plane[(y0 - 1) * stride + x0 + i] : 0;
        left[i] = *have_left
            ? plane[(y0 + i) * stride + x0 - 1] : 0;
    }
    top[0] = h264_sample_avail(d, mbx, mby, x0 - 1,
                               y0 - 1, cur_blk)
        ? plane[(y0 - 1) * stride + x0 - 1]
        : (*have_top ? top[1] : *have_left ? left[0]
                                           : 128);
    /* top-right p[4..7][-1] */
    if (h264_sample_avail(d, mbx, mby, x0 + 4, y0 - 1,
                          cur_blk)) {
        for (i = 0; i < 4; i++)
            top[5 + i] =
                plane[(y0 - 1) * stride + x0 + 4 + i];
    } else {
        for (i = 0; i < 4; i++)
            top[5 + i] = top[4];
    }
    if (!*have_top)
        for (i = 0; i < 9; i++)
            top[i] = *have_left ? left[0] : 128;
    if (!*have_left)
        for (i = 0; i < 4; i++)
            left[i] = *have_top ? top[1] : 128;
}
/* 4x4 intra prediction, modes 0..8 (spec 8.3.1.2).
   top[0]=p[-1][-1], top[1..8]=p[0..7][-1],
   left[0..3]=p[-1][0..3].  Writes 4x4 at dst. */
static void h264_pred4(int mode, const int top[9],
                       const int left[4],
                       int have_top, int have_left,
                       h264_u8 *dst, int stride)
{
    int x, y;
    const int *T = top + 1;     /* T[0..7] */
    int left_ext[5];
    const int *L = left_ext + 1; /* L[-1] = corner */
    int corner = top[0];
    left_ext[0] = corner;
    for (x = 0; x < 4; x++)
        left_ext[1 + x] = left[x];
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            int v;
            switch (mode) {
            case 0:             /* Vertical */
                v = T[x];
                break;
            case 1:             /* Horizontal */
                v = L[y];
                break;
            case 2:             /* DC */
                if (have_top && have_left)
                    v = (T[0] + T[1] + T[2] + T[3] +
                         L[0] + L[1] + L[2] + L[3] + 4) >> 3;
                else if (have_top)
                    v = (T[0] + T[1] + T[2] + T[3] + 2) >> 2;
                else if (have_left)
                    v = (L[0] + L[1] + L[2] + L[3] + 2) >> 2;
                else
                    v = 128;
                break;
            case 3:             /* Diagonal Down-Left */
                if (x == 3 && y == 3)
                    v = (T[6] + 3 * T[7] + 2) >> 2;
                else
                    v = (T[x + y] + 2 * T[x + y + 1] +
                         T[x + y + 2] + 2) >> 2;
                break;
            case 4: {           /* Diagonal Down-Right */
                int dxy = x - y;
                if (dxy > 0)
                    v = (T[dxy - 2] + 2 * T[dxy - 1] +
                         T[dxy] + 2) >> 2;
                else if (dxy < 0)
                    v = (L[-dxy - 2] + 2 * L[-dxy - 1] +
                         L[-dxy] + 2) >> 2;
                else
                    v = (T[0] + 2 * corner + L[0] + 2) >> 2;
                break;
            }
            case 5: {           /* Vertical-Right */
                int z = 2 * x - y;
                if (z >= 0 && (z & 1) == 0)
                    v = (T[z / 2 - 1] + T[z / 2] + 1) >> 1;
                else if (z > 0)
                    v = (T[(z >> 1) - 1] +
                         2 * T[z >> 1] +
                         T[(z >> 1) + 1] + 2) >> 2;
                else if (z == -1)
                    v = (L[0] + 2 * corner + T[0] + 2) >> 2;
                else
                    v = (L[y - 3] + 2 * L[y - 2] +
                         L[y - 1] + 2) >> 2;
                break;
            }
            case 6: {           /* Horizontal-Down */
                int z = 2 * y - x;
                if (z >= 0 && (z & 1) == 0)
                    v = (L[z / 2 - 1] + L[z / 2] + 1) >> 1;
                else if (z > 0)
                    v = (L[(z >> 1) - 1] +
                         2 * L[z >> 1] +
                         L[(z >> 1) + 1] + 2) >> 2;
                else if (z == -1)
                    v = (T[0] + 2 * corner + L[0] + 2) >> 2;
                else
                    v = (T[x - 3] + 2 * T[x - 2] +
                         T[x - 1] + 2) >> 2;
                break;
            }
            case 7:             /* Vertical-Left */
                if ((y & 1) == 0)
                    v = (T[x + (y >> 1)] +
                         T[x + (y >> 1) + 1] + 1) >> 1;
                else
                    v = (T[x + (y >> 1)] +
                         2 * T[x + (y >> 1) + 1] +
                         T[x + (y >> 1) + 2] + 2) >> 2;
                break;
            default:            /* 8 Horizontal-Up */
                if (x + 2 * y == 5)
                    v = (L[2] + 3 * L[3] + 2) >> 2;
                else if (x + 2 * y < 5) {
                    int z = x + 2 * y;
                    if ((z & 1) == 0)
                        v = (L[y + (x >> 1)] +
                             L[y + (x >> 1) + 1] + 1) >> 1;
                    else
                        v = (L[y + (x >> 1)] +
                             2 * L[y + (x >> 1) + 1] +
                             L[y + (x >> 1) + 2] + 2) >> 2;
                } else
                    v = L[3];
                break;
            }
            dst[y * stride + x] = (h264_u8)v;
        }
}
/* 8x8 intra prediction with filtered references
   (spec 8.3.2).  top[0]=corner, top[1..16] top row,
   left[0..7]. */
static void h264_pred8(int mode, const int top[17],
                       const int left[8],
                       int have_top, int have_left,
                       h264_u8 *dst, int stride)
{
    int ft[17], fl[8];
    int x, y, i;
    /* filter: [1 2 1]/4, ends [3 1]/4 style */
    ft[0] = (left[0] + 2 * top[0] + top[1] + 2) >> 2;
    if (!have_left && have_top)
        ft[0] = (3 * top[0] + top[1] + 2) >> 2;
    if (!have_top && have_left)
        ft[0] = (left[0] + 3 * top[0] + 2) >> 2;
    if (!have_top && !have_left)
        ft[0] = top[0];
    for (i = 1; i < 16; i++)
        ft[i] = (top[i - 1] + 2 * top[i] + top[i + 1] +
                 2) >> 2;
    ft[16] = (top[15] + 3 * top[16] + 2) >> 2;
    fl[0] = (top[0] + 2 * left[0] + left[1] + 2) >> 2;
    if (!have_top && have_left)
        fl[0] = (3 * left[0] + left[1] + 2) >> 2;
    if (!have_left && have_top)
        fl[0] = (top[0] + 3 * left[0] + 2) >> 2;
    if (!have_top && !have_left)
        fl[0] = left[0];
    for (i = 1; i < 7; i++)
        fl[i] = (left[i - 1] + 2 * left[i] +
                 left[i + 1] + 2) >> 2;
    fl[7] = (left[6] + 3 * left[7] + 2) >> 2;
    {
        /* reuse the 4x4 formulas on the filtered
           references by treating the block as the
           same mode equations over 8x8: implement
           directly per spec 8.3.2.2 */
        const int *T = ft + 1;  /* T[0..15] */
        int fl_ext[9];
        const int *L = fl_ext + 1; /* L[-1] = corner */
        int corner = ft[0];
        fl_ext[0] = corner;
        for (i = 0; i < 8; i++)
            fl_ext[1 + i] = fl[i];
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++) {
                int v;
                switch (mode) {
                case 0:
                    v = T[x];
                    break;
                case 1:
                    v = L[y];
                    break;
                case 2:
                    if (have_top && have_left) {
                        int s = 0;
                        for (i = 0; i < 8; i++)
                            s += T[i] + L[i];
                        v = (s + 8) >> 4;
                    } else if (have_top) {
                        int s = 0;
                        for (i = 0; i < 8; i++)
                            s += T[i];
                        v = (s + 4) >> 3;
                    } else if (have_left) {
                        int s = 0;
                        for (i = 0; i < 8; i++)
                            s += L[i];
                        v = (s + 4) >> 3;
                    } else
                        v = 128;
                    break;
                case 3:
                    if (x == 7 && y == 7)
                        v = (T[14] + 3 * T[15] + 2) >> 2;
                    else
                        v = (T[x + y] + 2 * T[x + y + 1] +
                             T[x + y + 2] + 2) >> 2;
                    break;
                case 4: {
                    int dxy = x - y;
                    if (dxy > 0)
                        v = (T[dxy - 2] + 2 * T[dxy - 1] +
                             T[dxy] + 2) >> 2;
                    else if (dxy < 0)
                        v = (L[-dxy - 2] +
                             2 * L[-dxy - 1] +
                             L[-dxy] + 2) >> 2;
                    else
                        v = (T[0] + 2 * corner + L[0] +
                             2) >> 2;
                    break;
                }
                case 5: {
                    int z = 2 * x - y;
                    if (z >= 0 && (z & 1) == 0)
                        v = (T[z / 2 - 1] + T[z / 2] +
                             1) >> 1;
                    else if (z > 0)
                        v = (T[(z >> 1) - 1] +
                             2 * T[z >> 1] +
                             T[(z >> 1) + 1] + 2) >> 2;
                    else if (z == -1)
                        v = (L[0] + 2 * corner + T[0] +
                             2) >> 2;
                    else
                        v = (L[y - 3] + 2 * L[y - 2] +
                             L[y - 1] + 2) >> 2;
                    break;
                }
                case 6: {
                    int z = 2 * y - x;
                    if (z >= 0 && (z & 1) == 0)
                        v = (L[z / 2 - 1] + L[z / 2] +
                             1) >> 1;
                    else if (z > 0)
                        v = (L[(z >> 1) - 1] +
                             2 * L[z >> 1] +
                             L[(z >> 1) + 1] + 2) >> 2;
                    else if (z == -1)
                        v = (T[0] + 2 * corner + L[0] +
                             2) >> 2;
                    else
                        v = (T[x - 3] + 2 * T[x - 2] +
                             T[x - 1] + 2) >> 2;
                    break;
                }
                case 7:
                    if ((y & 1) == 0)
                        v = (T[x + (y >> 1)] +
                             T[x + (y >> 1) + 1] + 1) >> 1;
                    else
                        v = (T[x + (y >> 1)] +
                             2 * T[x + (y >> 1) + 1] +
                             T[x + (y >> 1) + 2] + 2) >> 2;
                    break;
                default:
                    if (x + 2 * y == 13)
                        v = (L[6] + 3 * L[7] + 2) >> 2;
                    else if (x + 2 * y < 13) {
                        int z = x + 2 * y;
                        if ((z & 1) == 0)
                            v = (L[y + (x >> 1)] +
                                 L[y + (x >> 1) + 1] +
                                 1) >> 1;
                        else
                            v = (L[y + (x >> 1)] +
                                 2 * L[y + (x >> 1) + 1] +
                                 L[y + (x >> 1) + 2] +
                                 2) >> 2;
                    } else
                        v = L[7];
                    break;
                }
                dst[y * stride + x] = (h264_u8)v;
            }
    }
}
/* 16x16 luma / 8x8 chroma plane-style prediction.
   size 16: modes 0 V,1 H,2 DC,3 Plane.
   size 8 (chroma): modes 0 DC,1 H,2 V,3 Plane. */
static void h264_pred_plane(int mode, int size,
                            const int *top,
                            const int *left, int corner,
                            int have_top, int have_left,
                            h264_u8 *dst, int stride)
{
    int x, y, i;
    int m = mode;
    if (size == 8) {
        /* remap chroma modes to luma numbering */
        m = mode == 0 ? 2 : mode == 1 ? 1 :
            mode == 2 ? 0 : 3;
    }
    for (y = 0; y < size; y++)
        for (x = 0; x < size; x++) {
            int v;
            if (m == 0)
                v = top[x];
            else if (m == 1)
                v = left[y];
            else if (m == 2) {
                if (size == 16) {
                    if (have_top && have_left) {
                        int s = 0;
                        for (i = 0; i < 16; i++)
                            s += top[i] + left[i];
                        v = (s + 16) >> 5;
                    } else if (have_top) {
                        int s = 0;
                        for (i = 0; i < 16; i++)
                            s += top[i];
                        v = (s + 8) >> 4;
                    } else if (have_left) {
                        int s = 0;
                        for (i = 0; i < 16; i++)
                            s += left[i];
                        v = (s + 8) >> 4;
                    } else
                        v = 128;
                } else {
                    /* chroma DC: per-4x4 quadrant
                       rules (spec 8.3.4.1) */
                    int qx = x >> 2, qy = y >> 2;
                    int s_top = 0, s_left = 0;
                    for (i = 0; i < 4; i++) {
                        s_top += top[qx * 4 + i];
                        s_left += left[qy * 4 + i];
                    }
                    if (qx == 0 && qy == 0) {
                        if (have_top && have_left)
                            v = (s_top + s_left + 4) >> 3;
                        else if (have_top)
                            v = (s_top + 2) >> 2;
                        else if (have_left)
                            v = (s_left + 2) >> 2;
                        else
                            v = 128;
                    } else if (qx == 1 && qy == 0) {
                        v = have_top ? (s_top + 2) >> 2
                            : have_left
                                ? (left[0] + left[1] +
                                   left[2] + left[3] + 2) >> 2
                                : 128;
                    } else if (qx == 0 && qy == 1) {
                        v = have_left ? (s_left + 2) >> 2
                            : have_top
                                ? (top[0] + top[1] +
                                   top[2] + top[3] + 2) >> 2
                                : 128;
                    } else {
                        if (have_top && have_left)
                            v = (s_top + s_left + 4) >> 3;
                        else if (have_top)
                            v = (s_top + 2) >> 2;
                        else if (have_left)
                            v = (s_left + 2) >> 2;
                        else
                            v = 128;
                    }
                }
            } else {
                /* Plane */
                int H = 0, V = 0;
                int a, bb, c, shift;
                if (size == 16) {
                    for (i = 0; i < 7; i++) {
                        H += (i + 1) * (top[8 + i] -
                                        top[6 - i]);
                        V += (i + 1) * (left[8 + i] -
                                        left[6 - i]);
                    }
                    H += 8 * (top[15] - corner);
                    V += 8 * (left[15] - corner);
                    a = 16 * (top[15] + left[15]);
                    bb = (5 * H + 32) >> 6;
                    c = (5 * V + 32) >> 6;
                    shift = 5;
                    v = (a + bb * (x - 7) + c * (y - 7) +
                         16) >> shift;
                } else {
                    for (i = 0; i < 3; i++) {
                        H += (i + 1) * (top[4 + i] -
                                        top[2 - i]);
                        V += (i + 1) * (left[4 + i] -
                                        left[2 - i]);
                    }
                    H += 4 * (top[7] - corner);
                    V += 4 * (left[7] - corner);
                    a = 16 * (top[7] + left[7]);
                    bb = (17 * H + 16) >> 5;
                    c = (17 * V + 16) >> 5;
                    v = (a + bb * (x - 3) + c * (y - 3) +
                         16) >> 5;
                }
                v = h264_clip8(v);
            }
            dst[y * stride + x] = (h264_u8)v;
        }
    (void)corner;
}

/* ---------- dequantisation + inverse transform ---- */
/* level scale class for 4x4 position (x,y) */
static int h264_ls4_class(int x, int y)
{
    /* 0 even/even, 1 mixed, 2 odd/odd */
    return (x & 1) + (y & 1);
}
/* dequantise one 4x4 block in place (coeff raster),
   qp, scaling list w (raster).  Spec 8.5.12. */
static void h264_dequant4(h264_i16 *c, int qp,
                          const h264_u8 *w)
{
    int x, y;
    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++) {
            int i = y * 4 + x;
            int ls = h264_dequant4_init[qp % 6]
                                        [h264_ls4_class(x, y)];
            int v = c[i] * ls * w[i];
            if (qp >= 24)
                v *= 1 << (qp / 6 - 4);
            else
                v = (v + (1 << (3 - qp / 6))) >>
                    (4 - qp / 6);
            c[i] = (h264_i16)v;
        }
}
static void h264_dequant8(h264_i16 *c, int qp,
                          const h264_u8 *w)
{
    int x, y;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            int i = y * 8 + x;
            int cls = h264_dequant8_scan[
                ((y & 3) << 2) + (x & 3)];
            int ls = h264_dequant8_init[qp % 6][cls];
            int v = c[i] * ls * w[i];
            /* 8x8 dequant shift is two bits more
               than 4x4 (spec 8.5.13.1: LevelScale
               shifted by qp/6-6, not qp/6-4) */
            if (qp >= 36)
                v *= 1 << (qp / 6 - 6);
            else
                v = (v + (1 << (5 - qp / 6))) >>
                    (6 - qp / 6);
            c[i] = (h264_i16)v;
        }
}
/* inverse 4x4 transform, add to dst (spec 8.5.12.2) */
static void h264_itransform4(const h264_i16 *c,
                             h264_u8 *dst, int stride)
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
        dst[0 * stride + x] = (h264_u8)h264_clip8(
            dst[0 * stride + x] + ((f0 + 32) >> 6));
        dst[1 * stride + x] = (h264_u8)h264_clip8(
            dst[1 * stride + x] + ((f1 + 32) >> 6));
        dst[2 * stride + x] = (h264_u8)h264_clip8(
            dst[2 * stride + x] + ((f2 + 32) >> 6));
        dst[3 * stride + x] = (h264_u8)h264_clip8(
            dst[3 * stride + x] + ((f3 + 32) >> 6));
    }
}
/* inverse 8x8 transform, add to dst (spec 8.5.13) */
static void h264_itransform8(const h264_i16 *c,
                             h264_u8 *dst, int stride)
{
    int tmp[64];
    int x, y;
    for (y = 0; y < 8; y++) {
        const h264_i16 *d = c + y * 8;
        int e[8], f[8];
        e[0] = d[0] + d[4];
        e[1] = -d[3] + d[5] - d[7] - (d[7] >> 1);
        e[2] = d[0] - d[4];
        e[3] = d[1] + d[7] - d[3] - (d[3] >> 1);
        e[4] = (d[2] >> 1) - d[6];
        e[5] = -d[1] + d[7] + d[5] + (d[5] >> 1);
        e[6] = d[2] + (d[6] >> 1);
        e[7] = d[3] + d[5] + d[1] + (d[1] >> 1);
        f[0] = e[0] + e[6];
        f[1] = e[1] + (e[7] >> 2);
        f[2] = e[2] + e[4];
        f[3] = e[3] + (e[5] >> 2);
        f[4] = e[2] - e[4];
        f[5] = (e[3] >> 2) - e[5];
        f[6] = e[0] - e[6];
        f[7] = e[7] - (e[1] >> 2);
        tmp[y * 8 + 0] = f[0] + f[7];
        tmp[y * 8 + 1] = f[2] + f[5];
        tmp[y * 8 + 2] = f[4] + f[3];
        tmp[y * 8 + 3] = f[6] + f[1];
        tmp[y * 8 + 4] = f[6] - f[1];
        tmp[y * 8 + 5] = f[4] - f[3];
        tmp[y * 8 + 6] = f[2] - f[5];
        tmp[y * 8 + 7] = f[0] - f[7];
    }
    for (x = 0; x < 8; x++) {
        int d[8], e[8], f[8], g[8];
        for (y = 0; y < 8; y++)
            d[y] = tmp[y * 8 + x];
        e[0] = d[0] + d[4];
        e[1] = -d[3] + d[5] - d[7] - (d[7] >> 1);
        e[2] = d[0] - d[4];
        e[3] = d[1] + d[7] - d[3] - (d[3] >> 1);
        e[4] = (d[2] >> 1) - d[6];
        e[5] = -d[1] + d[7] + d[5] + (d[5] >> 1);
        e[6] = d[2] + (d[6] >> 1);
        e[7] = d[3] + d[5] + d[1] + (d[1] >> 1);
        f[0] = e[0] + e[6];
        f[1] = e[1] + (e[7] >> 2);
        f[2] = e[2] + e[4];
        f[3] = e[3] + (e[5] >> 2);
        f[4] = e[2] - e[4];
        f[5] = (e[3] >> 2) - e[5];
        f[6] = e[0] - e[6];
        f[7] = e[7] - (e[1] >> 2);
        g[0] = f[0] + f[7];
        g[1] = f[2] + f[5];
        g[2] = f[4] + f[3];
        g[3] = f[6] + f[1];
        g[4] = f[6] - f[1];
        g[5] = f[4] - f[3];
        g[6] = f[2] - f[5];
        g[7] = f[0] - f[7];
        for (y = 0; y < 8; y++)
            dst[y * stride + x] = (h264_u8)h264_clip8(
                dst[y * stride + x] +
                ((g[y] + 32) >> 6));
    }
}
/* luma DC Hadamard (16x16 intra), in place on the
   4x4 array of DC coefficients; then dequantise
   with w[0].  Spec 8.5.10. */
static void h264_luma_dc(h264_i16 *c, int qp,
                         const h264_u8 *w)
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
            int v = f[y] * ls * w[0];
            if (qp >= 36)
                v <<= (qp / 6 - 6);
            else
                v = (v + (1 << (5 - qp / 6))) >>
                    (6 - qp / 6);
            c[y * 4 + x] = (h264_i16)v;
        }
    }
}
/* chroma DC Hadamard 2x2 + dequantise (spec 8.5.11);
   c is 2x2 raster, qp is chroma QP */
static void h264_chroma_dc(h264_i16 *c, int qp,
                           const h264_u8 *w)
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
        int v = f[i] * ls * w[0];
        if (qp >= 30)
            v <<= (qp / 6 - 5);
        else
            v = (v + (1 << (4 - qp / 6))) >>
                (5 - qp / 6);
        c[i] = (h264_i16)v;
    }
}

/* ---------- motion compensation ---------- */
/* one luma sample at quarter-pel (qx,qy) in a frame
   of coded size mb_w*16 x mb_h*16, edge-clipped */
static int h264_mc_luma_px(const struct h264_frame *f,
                           int qx, int qy)
{
    int W = f->mb_w * 16, H = f->mb_h * 16;
    int x = qx >> 2, y = qy >> 2;
    int dx = qx & 3, dy = qy & 3;
    /* integer positions needed: x-2..x+3, y-2..y+3 */
    int p[6][6];
    int i, j;
    if (dx == 0 && dy == 0) {
        int cx = h264_clip3(0, W - 1, x);
        int cy = h264_clip3(0, H - 1, y);
        return f->y[cy * H264DEC_MAXW + cx];
    }
    for (j = 0; j < 6; j++) {
        int cy = h264_clip3(0, H - 1, y - 2 + j);
        for (i = 0; i < 6; i++) {
            int cx = h264_clip3(0, W - 1, x - 2 + i);
            p[j][i] = f->y[cy * H264DEC_MAXW + cx];
        }
    }
    /* horizontal half-pel row values (unclipped sums)
       for each needed row: G is p[*][2] */
    {
        int hsum[6];
        int b[6];
        for (j = 0; j < 6; j++) {
            hsum[j] = p[j][0] - 5 * p[j][1] +
                      20 * p[j][2] + 20 * p[j][3] -
                      5 * p[j][4] + p[j][5];
            b[j] = h264_clip8((hsum[j] + 16) >> 5);
        }
        if (dy == 0) {
            if (dx == 2)
                return b[2];
            if (dx == 1)
                return (p[2][2] + b[2] + 1) >> 1;
            return (b[2] + p[2][3] + 1) >> 1;
        }
        /* vertical half-pel at column x */
        {
            int vsum = p[0][2] - 5 * p[1][2] +
                       20 * p[2][2] + 20 * p[3][2] -
                       5 * p[4][2] + p[5][2];
            int h = h264_clip8((vsum + 16) >> 5);
            /* centre j from unclipped horizontal sums */
            int jsum = hsum[0] - 5 * hsum[1] +
                       20 * hsum[2] + 20 * hsum[3] -
                       5 * hsum[4] + hsum[5];
            int jj = h264_clip8((jsum + 512) >> 10);
            if (dx == 0) {
                if (dy == 2)
                    return h;
                if (dy == 1)
                    return (p[2][2] + h + 1) >> 1;
                return (h + p[3][2] + 1) >> 1;
            }
            if (dx == 2) {
                if (dy == 2)
                    return jj;
                if (dy == 1)
                    return (b[2] + jj + 1) >> 1;
                return (jj + b[3] + 1) >> 1;
            }
            /* quarter positions: average of the two
               nearest half/integer samples */
            if (dy == 2) {
                if (dx == 1)
                    return (h + jj + 1) >> 1;
                /* dx==3: s = (j + m + 1)>>1 where m is
                   vertical half at x+1 */
                {
                    int vsum2 = p[0][3] - 5 * p[1][3] +
                                20 * p[2][3] +
                                20 * p[3][3] -
                                5 * p[4][3] + p[5][3];
                    int m = h264_clip8((vsum2 + 16) >> 5);
                    return (jj + m + 1) >> 1;
                }
            }
            /* diagonal quarter positions average the
               horizontal and vertical half samples
               (spec 8.4.2.2.1: e=(b+h+1)>>1 etc.),
               not integer + centre */
            {
                int vsum2 = p[0][3] - 5 * p[1][3] +
                            20 * p[2][3] +
                            20 * p[3][3] -
                            5 * p[4][3] + p[5][3];
                int m = h264_clip8((vsum2 + 16) >> 5);
                if (dy == 1) {
                    if (dx == 1)
                        return (b[2] + h + 1) >> 1;
                    return (b[2] + m + 1) >> 1;
                }
                /* dy == 3 */
                if (dx == 1)
                    return (b[3] + h + 1) >> 1;
                return (b[3] + m + 1) >> 1;
            }
        }
    }
}
/* predict a luma block w x h at MB-relative (bx,by)
   picture position (x0,y0) with MV (mvx,mvy)
   quarter-pel from frame f into dst */
static void h264_mc_luma(const struct h264_frame *f,
                         int x0, int y0, int w, int h,
                         int mvx, int mvy,
                         h264_u8 *dst, int stride)
{
    int x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            dst[y * stride + x] = (h264_u8)
                h264_mc_luma_px(f, (x0 + x) * 4 + mvx,
                                (y0 + y) * 4 + mvy);
}
/* chroma block 4x4/8x8 etc: MV is luma quarter-pel;
   chroma sample position in eighth-pel of chroma
   grid = luma pos/2 + mv/2 (spec 8.4.2.2.2) */
static void h264_mc_chroma(const struct h264_frame *f,
                           int comp, int x0, int y0,
                           int w, int h, int mvx, int mvy,
                           h264_u8 *dst, int stride)
{
    int W = f->mb_w * 8, H = f->mb_h * 8;
    const h264_u8 *plane = comp == 0 ? f->u : f->v;
    int x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            /* eighth-pel chroma coordinates */
            int qx = (x0 + x) * 8 + mvx;
            int qy = (y0 + y) * 8 + mvy;
            int ix = qx >> 3, iy = qy >> 3;
            int dx = qx & 7, dy = qy & 7;
            int x1 = h264_clip3(0, W - 1, ix);
            int x2 = h264_clip3(0, W - 1, ix + 1);
            int y1 = h264_clip3(0, H - 1, iy);
            int y2 = h264_clip3(0, H - 1, iy + 1);
            int A = plane[y1 * (H264DEC_MAXW / 2) + x1];
            int B = plane[y1 * (H264DEC_MAXW / 2) + x2];
            int C = plane[y2 * (H264DEC_MAXW / 2) + x1];
            int D = plane[y2 * (H264DEC_MAXW / 2) + x2];
            dst[y * stride + x] = (h264_u8)(
                ((8 - dx) * (8 - dy) * A +
                 dx * (8 - dy) * B +
                 (8 - dx) * dy * C +
                 dx * dy * D + 32) >> 6);
        }
}

/* ---------- residual: CAVLC (spec 9.2) ---------- */
/* VLC decode from len/bits tables (index tc*4+to);
   returns index or -1 */
static int h264_vlc(struct h264_br *b,
                    const h264_u8 *len,
                    const h264_u8 *bits, int n)
{
    int code = 0, l, i;
    for (l = 1; l <= 16; l++) {
        code = (code << 1) | h264_br_bit(b);
        for (i = 0; i < n; i++)
            if (len[i] == l && bits[i] == code)
                return i;
    }
    return -1;
}
/* decode one CAVLC residual block into coeff[]
   (scan order, max_coeff entries, zeroed by caller).
   nC selects the coeff_token table; chroma_dc uses
   the chroma DC tables.  Returns totalCoeff or -1. */
static int h264_cavlc_block(struct h264_br *b, int nC,
                            int max_coeff, int chroma_dc,
                            h264_i16 *coeff)
{
    int tc, to, i, idx;
    int levels[64];
    int runs[64];
    int suffix_length;
    int zeros_left;
    if (chroma_dc) {
        idx = h264_vlc(b, h264_cavlc_cdc_len,
                       h264_cavlc_cdc_bits, 20);
    } else {
        int table = nC < 2 ? 0 : nC < 4 ? 1 :
                    nC < 8 ? 2 : 3;
        idx = h264_vlc(b, h264_cavlc_ct_len[table],
                       h264_cavlc_ct_bits[table], 68);
    }
    if (idx < 0)
        return -1;
    tc = idx >> 2;
    to = idx & 3;
#ifdef H264_DEBUG
    fprintf(stderr, "  cavlc nC=%d max=%d cdc=%d tc=%d to=%d\n",
            nC, max_coeff, chroma_dc, tc, to);
#endif
    if (tc > max_coeff)
        return -1;
    if (tc == 0)
        return 0;
    /* trailing ones signs, reverse order */
    for (i = 0; i < to; i++)
        levels[i] = h264_br_bit(b) ? -1 : 1;
    suffix_length = (tc > 10 && to < 3) ? 1 : 0;
    for (i = to; i < tc; i++) {
        int prefix = 0, suffix_size, level_code, level;
        while (prefix < 32 && h264_br_bit(b) == 0)
            prefix++;
        if (prefix >= 32)
            return -1;
        if (prefix == 14 && suffix_length == 0)
            suffix_size = 4;
        else if (prefix >= 15)
            suffix_size = prefix - 3;
        else
            suffix_size = suffix_length;
        level_code = (prefix < 15 ? prefix : 15) <<
                     suffix_length;
        if (suffix_size > 0)
            level_code += (int)h264_br_bits(b,
                                            suffix_size);
        if (prefix >= 15)
            level_code += (1 << (prefix - 3)) - 4096 +
                          (suffix_length == 0 ? 15 : 0);
        if (i == to && to < 3)
            level_code += 2;
        if ((level_code & 1) == 0)
            level = (level_code + 2) >> 1;
        else
            level = -((level_code + 1) >> 1);
        levels[i] = level;
        if (suffix_length == 0)
            suffix_length = 1;
        if (h264_abs(level) >
                     (3 << (suffix_length - 1)) &&
                 suffix_length < 6)
            suffix_length++;
    }
    /* total zeros */
    if (tc < max_coeff) {
        if (chroma_dc) {
            idx = h264_vlc(b, h264_cavlc_cdc_tz_len[tc - 1],
                           h264_cavlc_cdc_tz_bits[tc - 1],
                           4);
            if (idx < 0)
                return -1;
            zeros_left = idx;
        } else {
            idx = h264_vlc(b, h264_cavlc_tz_len[tc - 1],
                           h264_cavlc_tz_bits[tc - 1], 16);
            if (idx < 0)
                return -1;
            zeros_left = idx;
        }
    } else {
        zeros_left = 0;
    }
    for (i = 0; i < tc - 1; i++) {
        if (zeros_left > 0) {
            int table = zeros_left > 7 ? 6
                                       : zeros_left - 1;
            idx = h264_vlc(b, h264_cavlc_run_len[table],
                           h264_cavlc_run_bits[table], 16);
            if (idx < 0)
                return -1;
            runs[i] = idx;
        } else {
            runs[i] = 0;
        }
        zeros_left -= runs[i];
        if (zeros_left < 0)
            return -1;
    }
    runs[tc - 1] = zeros_left;
#ifdef H264_DEBUG
    {
        int j;
        fprintf(stderr, "    levels:");
        for (j = 0; j < tc; j++)
            fprintf(stderr, " %d", levels[j]);
        fprintf(stderr, " runs:");
        for (j = 0; j < tc; j++)
            fprintf(stderr, " %d", runs[j]);
        fprintf(stderr, "\n");
    }
#endif
    /* place coefficients: levels[0] is the highest
       frequency coefficient */
    {
        int pos = -1;
        for (i = tc - 1; i >= 0; i--) {
            pos += runs[i] + 1;
            if (pos >= max_coeff)
                return -1;
            coeff[pos] = (h264_i16)levels[i];
        }
    }
    return tc;
}

/* ---------- residual: CABAC (spec 9.3.3.1.1.9/10) - */
static const h264_u16 h264_cbf_base[6] = {
    85, 89, 93, 97, 101, 1012
};
static const h264_u16 h264_sig_base[6] = {
    105, 120, 134, 149, 152, 402
};
static const h264_u16 h264_last_base[6] = {
    166, 181, 195, 210, 213, 417
};
static const h264_u16 h264_level_base[6] = {
    227, 237, 247, 257, 266, 426
};
/* decode one CABAC residual block.  cond_a/cond_b are
   the neighbouring coded_block_flags.  coeff[] in
   scan order, zeroed by caller.  Returns totalCoeff
   or -1.  When cbf_known is set the coded_block_flag
   is not read (8x8 luma with cbp bit set implies
   the block may still be all-zero?  No: for cat 5
   the flag is present in the stream; cbf_known is
   only for chroma DC in some profiles - unused). */
static int h264_cabac_block(struct h264_cabac *c,
                            int cat, int max_coeff,
                            int cond_a, int cond_b,
                            h264_i16 *coeff)
{
    int sig_pos[64];
    int nsig = 0, i, last = -1;
    int node_ctx = 0;
    /* coeff_abs_level context state machine
       (spec 9.3.3.1.3): node advances on every
       decoded level once a >1 level has been
       seen, not only on >1 levels */
    static const h264_u8 level1_ctx[8] =
        { 1, 2, 3, 4, 0, 0, 0, 0 };
    static const h264_u8 levelgt1_ctx[8] =
        { 5, 5, 5, 5, 6, 7, 8, 9 };
    static const h264_u8 level_trans[2][8] = {
        { 1, 2, 3, 3, 4, 5, 6, 7 },
        { 4, 4, 4, 4, 5, 6, 7, 7 }
    };
    /* cat 5 (luma 8x8, non-4:4:4): no
       coded_block_flag in stream; cbp bit
       implies the block is coded */
    if (cat != 5 &&
        !h264_cabac_bin(c, h264_cbf_base[cat] +
                           cond_a + 2 * cond_b))
        return 0;
    for (i = 0; i < max_coeff - 1; i++) {
        int sig_ctx, last_ctx;
        if (cat == 5) {
            sig_ctx = h264_sig_base[cat] +
                      h264_cabac_sig8_ctx[i];
            last_ctx = h264_last_base[cat] +
                       h264_cabac_last8_ctx[i];
        } else if (cat == 3) {
            sig_ctx = h264_sig_base[cat] +
                      (i < 2 ? i : 2);
            last_ctx = h264_last_base[cat] +
                       (i < 2 ? i : 2);
        } else {
            sig_ctx = h264_sig_base[cat] + i;
            last_ctx = h264_last_base[cat] + i;
        }
        if (h264_cabac_bin(c, sig_ctx)) {
            sig_pos[nsig++] = i;
            if (h264_cabac_bin(c, last_ctx)) {
                last = i;
                break;
            }
        }
    }
    if (last < 0)
        sig_pos[nsig++] = max_coeff - 1;
    /* levels in reverse scan order */
    for (i = nsig - 1; i >= 0; i--) {
        int abs_level, bin0;
        bin0 = h264_cabac_bin(
            c, h264_level_base[cat] +
                   level1_ctx[node_ctx]);
        if (!bin0) {
            abs_level = 1;
            node_ctx = level_trans[0][node_ctx];
        } else {
            int ctx = h264_level_base[cat] +
                      levelgt1_ctx[node_ctx];
            node_ctx = level_trans[1][node_ctx];
            int prefix = 1;
            while (prefix < 14 &&
                   h264_cabac_bin(c, ctx))
                prefix++;
            abs_level = prefix + 1;
            if (prefix == 14) {
                /* exp-golomb bypass suffix */
                int k = 0, suffix;
                while (k < 24 && h264_cabac_bypass(c))
                    k++;
                suffix = (1 << k) - 1;
                while (k-- > 0)
                    suffix += h264_cabac_bypass(c) << k;
                abs_level += suffix;
            }
        }
        coeff[sig_pos[i]] = (h264_i16)
            h264_cabac_bypass_sign(c, abs_level);
    }
#ifdef H264_DEBUG
    {
        int j;
        fprintf(stderr, "cabres cat=%d max=%d nsig=%d idx:",
                cat, max_coeff, nsig);
        for (j = 0; j < nsig; j++)
            fprintf(stderr, " %d:%d", sig_pos[j],
                    coeff[sig_pos[j]]);
        fprintf(stderr, "\n");
    }
#endif
    return nsig;
}

/* ---------- macroblock layer helpers ---------- */
/* neighbour MB info or NULL when unavailable (out of
   picture or different slice) */
static struct h264_mbinfo *h264_nb_mb(struct h264dec *d,
                                      int mbx, int mby)
{
    int mb;
    if (mbx < 0 || mby < 0 || mbx >= d->pic_mb_w ||
        mby >= d->pic_mb_h)
        return 0;
    mb = mby * d->pic_mb_w + mbx;
    if (d->slice_of_mb[mb] != d->slice_counter)
        return 0;
    return &d->frames[d->cur].mb[mb];
}
/* 4x4 block neighbour info: block coords (bx,by) in
   4x4 units relative to MB (mbx,mby); may fall into
   neighbouring MBs.  Returns mbinfo and sets *blk
   (raster 4x4 index in that MB), or NULL. */
static struct h264_mbinfo *h264_nb_blk(
    struct h264dec *d, int mbx, int mby, int bx, int by,
    int *blk)
{
    int gx = mbx * 4 + bx, gy = mby * 4 + by;
    struct h264_mbinfo *m;
    if (gx < 0 || gy < 0 ||
        gx >= d->pic_mb_w * 4 || gy >= d->pic_mb_h * 4)
        return 0;
    m = h264_nb_mb(d, gx >> 2, gy >> 2);
    if (!m)
        return 0;
    *blk = (gy & 3) * 4 + (gx & 3);
    return m;
}
/* MV predictor (spec 8.4.1.3).  Partition rect in
   4x4 units (px,py,pw,ph) within MB (mbx,mby);
   list/refidx = current partition's list and
   refIdx.  Neighbour matching is by refIdx, not by
   reference picture: a list may contain the same
   picture twice (list modification), and the spec
   predictor compares refIdxLX values. */
static void h264_mv_pred(struct h264dec *d,
                         int mbx, int mby,
                         int px, int py, int pw, int ph,
                         int list, int refidx,
                         int *pmvx, int *pmvy)
{
    /* neighbour partitions A (left), B (top),
       C (top-right) or D (top-left) */
    struct {
        int avail, refidx, mvx, mvy;
    } nb[3];
    int coords[3][2];
    int i;
    coords[0][0] = px - 1;
    coords[0][1] = py;
    coords[1][0] = px;
    coords[1][1] = py - 1;
    coords[2][0] = px + pw;
    coords[2][1] = py - 1;
    for (i = 0; i < 3; i++) {
        int blk;
        struct h264_mbinfo *m = h264_nb_blk(
            d, mbx, mby, coords[i][0], coords[i][1],
            &blk);
        if (!m && i == 2) {
            /* C unavailable: use D */
            m = h264_nb_blk(d, mbx, mby, px - 1,
                            py - 1, &blk);
        }
        nb[i].avail = m != 0;
        if (m) {
            nb[i].refidx = m->ref[list][blk];
            nb[i].mvx = m->mv[list][blk][0];
            nb[i].mvy = m->mv[list][blk][1];
            if (m->intra || m->ref[list][blk] < 0) {
                nb[i].refidx = -1;
                nb[i].mvx = nb[i].mvy = 0;
            }
        } else {
            nb[i].refidx = -1;
            nb[i].mvx = nb[i].mvy = 0;
        }
    }
    /* B and C unavailable but A available: B = C = A */
    if (!nb[1].avail && !nb[2].avail && nb[0].avail) {
        nb[1] = nb[0];
        nb[2] = nb[0];
    }
    /* directional partitions */
    if (pw == 4 && ph == 2) {       /* 16x8 */
        if (py == 0 && nb[1].refidx == refidx) {
            *pmvx = nb[1].mvx;
            *pmvy = nb[1].mvy;
            return;
        }
        if (py == 2 && nb[0].refidx == refidx) {
            *pmvx = nb[0].mvx;
            *pmvy = nb[0].mvy;
            return;
        }
    }
    if (pw == 2 && ph == 4) {       /* 8x16 */
        if (px == 0 && nb[0].refidx == refidx) {
            *pmvx = nb[0].mvx;
            *pmvy = nb[0].mvy;
            return;
        }
        if (px == 2 && nb[2].refidx == refidx) {
            *pmvx = nb[2].mvx;
            *pmvy = nb[2].mvy;
            return;
        }
    }
    /* single neighbour with matching ref */
    {
        int match = -1, nmatch = 0;
        for (i = 0; i < 3; i++)
            if (nb[i].refidx == refidx && refidx >= 0) {
                match = i;
                nmatch++;
            }
        if (nmatch == 1) {
            *pmvx = nb[match].mvx;
            *pmvy = nb[match].mvy;
            return;
        }
    }
    /* median */
    {
        int xs[3], ys[3];
        for (i = 0; i < 3; i++) {
            xs[i] = nb[i].mvx;
            ys[i] = nb[i].mvy;
        }
        /* sort 3 */
        {
            int a = xs[0], b = xs[1], c = xs[2];
            *pmvx = a + b + c -
                    (a > b ? (a > c ? a : c)
                           : (b > c ? b : c)) -
                    (a < b ? (a < c ? a : c)
                           : (b < c ? b : c));
            a = ys[0]; b = ys[1]; c = ys[2];
            *pmvy = a + b + c -
                    (a > b ? (a > c ? a : c)
                           : (b > c ? b : c)) -
                    (a < b ? (a < c ? a : c)
                           : (b < c ? b : c));
        }
    }
    (void)ph;
}
/* weighted prediction combination into dst.
   p0/p1 are prediction blocks (p1 NULL for single
   list).  w/o per list for this component; denom
   log2; implicit bipred uses w0/w1 with denom 6
   convention handled by caller via mode:
   mode 0 = default average / copy
   mode 1 = explicit weights
   mode 2 = implicit bipred weights (w0, 64-w0) */
static void h264_combine(h264_u8 *dst, int stride,
                         const h264_u8 *p0, int s0,
                         const h264_u8 *p1, int s1,
                         int w, int h, int mode,
                         int w0, int o0, int w1, int o1,
                         int denom)
{
    int x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            int a = p0[y * s0 + x];
            int v;
            if (!p1) {
                if (mode == 1) {
                    if (denom >= 1)
                        v = ((w0 * a +
                              (1 << (denom - 1))) >>
                             denom) + o0;
                    else
                        v = w0 * a + o0;
                } else
                    v = a;
            } else {
                int b = p1[y * s1 + x];
                if (mode == 1) {
                    v = ((w0 * a + w1 * b +
                          (1 << denom)) >>
                         (denom + 1)) +
                        ((o0 + o1 + 1) >> 1);
                } else if (mode == 2) {
                    v = (w0 * a + w1 * b + 32) >> 6;
                } else {
                    v = (a + b + 1) >> 1;
                }
            }
            dst[y * stride + x] = (h264_u8)h264_clip8(v);
        }
}
/* implicit bipred weight for L0 (spec 8.4.2.3.2);
   returns w0 (w1 = 64-w0), or 32 for default */
static int h264_implicit_weight(struct h264dec *d,
                                int ref0_slot,
                                int ref1_slot)
{
    int poc_cur = d->frames[d->cur].poc;
    int poc0 = d->frames[ref0_slot].poc;
    int poc1 = d->frames[ref1_slot].poc;
    int td, tb, tx, dist;
    if (d->frames[ref0_slot].ref == 2 ||
        d->frames[ref1_slot].ref == 2)
        return 32;
    td = h264_clip3(-128, 127, poc1 - poc0);
    if (td == 0)
        return 32;
    tb = h264_clip3(-128, 127, poc_cur - poc0);
    tx = (16384 + (h264_abs(td) >> 1)) / td;
    dist = h264_clip3(-1024, 1023, (tb * tx + 32) >> 6);
    if (dist < -256 || dist > 256)
        return 32;
    return 64 - (dist >> 2);
}

/* ---------- CABAC syntax elements ---------- */
static int h264_cabac_skip(struct h264dec *d,
                           int mbx, int mby)
{
    struct h264_mbinfo *a = h264_nb_mb(d, mbx - 1, mby);
    struct h264_mbinfo *b = h264_nb_mb(d, mbx, mby - 1);
    int ctx = (a && !a->skip) + (b && !b->skip);
    int base = d->sl.type == 1 ? 24 : 11;
    return h264_cabac_bin(&d->cabac, base + ctx);
}
static int h264_cabac_intra_mb_type(struct h264dec *d,
                                    int mbx, int mby)
{
    struct h264_cabac *c = &d->cabac;
    int base, intra_slice = d->sl.type == 2;
    int mb_type;
    if (intra_slice) {
        struct h264_mbinfo *a =
            h264_nb_mb(d, mbx - 1, mby);
        struct h264_mbinfo *b =
            h264_nb_mb(d, mbx, mby - 1);
        int ctx = 0;
        /* cond: neighbour is I_16x16 or I_PCM;
           mbinfo.type H264_MBT_INTRA with cbp/
           intra_mode marker: use type==PCM or
           (intra && transform8==0 && intra_mode[0]
           == 16 sentinel for 16x16) */
        if (a && a->intra &&
            (a->type == H264_MBT_PCM ||
             a->intra_mode[0] == 16))
            ctx++;
        if (b && b->intra &&
            (b->type == H264_MBT_PCM ||
             b->intra_mode[0] == 16))
            ctx++;
        if (!h264_cabac_bin(c, 3 + ctx))
            return 0;               /* I_NxN */
        base = 5;
    } else {
        base = d->sl.type == 0 ? 17 : 32;
        if (!h264_cabac_bin(c, base))
            return 0;
    }
    if (h264_cabac_terminate(c))
        return 25;                  /* I_PCM */
    mb_type = 1;
    if (h264_cabac_bin(c, base + 1))
        mb_type += 12;              /* cbp luma */
    if (h264_cabac_bin(c, base + 2)) {
        mb_type += 4;
        if (h264_cabac_bin(c, base + 2 + intra_slice))
            mb_type += 4;           /* cbp chroma 2 */
    }
    if (h264_cabac_bin(c, base + 3 + intra_slice))
        mb_type += 2;
    if (h264_cabac_bin(c, base + 3 + 2 * intra_slice))
        mb_type += 1;
    return mb_type;
}
static int h264_cabac_mb_type(struct h264dec *d,
                              int mbx, int mby)
{
    struct h264_cabac *c = &d->cabac;
    if (d->sl.type == 2)
        return h264_cabac_intra_mb_type(d, mbx, mby);
    if (d->sl.type == 0) {          /* P */
        if (!h264_cabac_bin(c, 14)) {
            if (!h264_cabac_bin(c, 15))
                return 3 * h264_cabac_bin(c, 16);
            return 2 - h264_cabac_bin(c, 17);
        }
        return 5 + h264_cabac_intra_mb_type(d, mbx, mby);
    }
    /* B */
    {
        struct h264_mbinfo *a =
            h264_nb_mb(d, mbx - 1, mby);
        struct h264_mbinfo *b =
            h264_nb_mb(d, mbx, mby - 1);
        int ctx = (a && !a->skip && a->type !=
                   H264_MBT_B) +
                  (b && !b->skip && b->type !=
                   H264_MBT_B);
        /* cond: neighbour not B_Direct/B_Skip;
           direct flag marks direct MBs */
        ctx = (a && !(a->skip || a->direct)) +
              (b && !(b->skip || b->direct));
        if (!h264_cabac_bin(c, 27 + ctx))
            return 0;               /* B_Direct_16x16 */
        if (!h264_cabac_bin(c, 30))
            return 1 + h264_cabac_bin(c, 32);
        {
            int bits = h264_cabac_bin(c, 31) << 3;
            bits += h264_cabac_bin(c, 32) << 2;
            bits += h264_cabac_bin(c, 32) << 1;
            bits += h264_cabac_bin(c, 32);
            if (bits < 8)
                return bits + 3;
            if (bits == 13)
                return 23 + h264_cabac_intra_mb_type(
                                d, mbx, mby);
            if (bits == 14)
                return 11;
            if (bits == 15)
                return 22;
            bits = (bits << 1) + h264_cabac_bin(c, 32);
            return bits - 4;
        }
    }
}
static int h264_cabac_sub_mb_type(struct h264dec *d)
{
    struct h264_cabac *c = &d->cabac;
    if (d->sl.type == 0) {
        if (h264_cabac_bin(c, 21))
            return 0;               /* 8x8 */
        if (!h264_cabac_bin(c, 22))
            return 1;               /* 8x4 */
        if (h264_cabac_bin(c, 23))
            return 2;               /* 4x8 */
        return 3;                   /* 4x4 */
    }
    if (!h264_cabac_bin(c, 36))
        return 0;                   /* B_Direct_8x8 */
    if (!h264_cabac_bin(c, 37))
        return 1 + h264_cabac_bin(c, 39);
    {
        int type = 3;
        if (h264_cabac_bin(c, 38)) {
            if (h264_cabac_bin(c, 39))
                return 11 + h264_cabac_bin(c, 39);
            type += 4;
        }
        type += 2 * h264_cabac_bin(c, 39);
        type += h264_cabac_bin(c, 39);
        return type;
    }
}
/* ref_idx: neighbour partitions A/B refIdx>0 cond */
static int h264_cabac_ref_idx(struct h264dec *d,
                              int mbx, int mby,
                              int px, int py, int list)
{
    int blk, ctx = 0, val = 0;
    struct h264_mbinfo *a =
        h264_nb_blk(d, mbx, mby, px - 1, py, &blk);
    if (a && !a->intra && a->ref[list][blk] > 0 &&
        !(d->sl.type == 1 && a->part_direct[blk]))
        ctx++;
    {
        struct h264_mbinfo *b =
            h264_nb_blk(d, mbx, mby, px, py - 1, &blk);
        if (b && !b->intra && b->ref[list][blk] > 0 &&
            !(d->sl.type == 1 && b->part_direct[blk]))
            ctx += 2;
    }
    while (h264_cabac_bin(&d->cabac, 54 + ctx)) {
        val++;
        if (val > 32)
            break;
        ctx = (ctx >> 2) + 4;
    }
    return val;
}
/* mvd component: ctxbase 40 (x) / 47 (y) */
static int h264_cabac_mvd(struct h264dec *d,
                          int mbx, int mby,
                          int px, int py, int list,
                          int comp)
{
    int blk_a, blk_b, amvd = 0, prefix = 0, abs_val;
    struct h264_mbinfo *a =
        h264_nb_blk(d, mbx, mby, px - 1, py, &blk_a);
    struct h264_mbinfo *b =
        h264_nb_blk(d, mbx, mby, px, py - 1, &blk_b);
    if (a && !a->intra && !a->skip &&
        !a->part_direct[blk_a] &&
        a->ref[list][blk_a] >= 0) {
        int gx = mbx * 4 + px - 1, gy = mby * 4 + py;
        int nmb = (gy >> 2) * d->pic_mb_w + (gx >> 2);
        amvd += h264_abs(
            d->mvd_cache[nmb][list][blk_a][comp]);
    }
    if (b && !b->intra && !b->skip &&
        !b->part_direct[blk_b] &&
        b->ref[list][blk_b] >= 0) {
        int gx = mbx * 4 + px, gy = mby * 4 + py - 1;
        int nmb = (gy >> 2) * d->pic_mb_w + (gx >> 2);
        amvd += h264_abs(
            d->mvd_cache[nmb][list][blk_b][comp]);
    }
    {
        int ctxbase = comp == 0 ? 40 : 47;
        int ctx = (amvd > 2) + (amvd > 32);
        if (!h264_cabac_bin(&d->cabac, ctxbase + ctx))
            return 0;
        prefix = 1;
        while (prefix < 9 &&
               h264_cabac_bin(&d->cabac,
                   ctxbase + 3 +
                   (prefix - 1 < 3 ? prefix - 1 : 3))) {
            prefix++;
        }
        abs_val = prefix;
        if (prefix == 9) {
            /* EG3 suffix */
            int k = 3, suffix;
            while (h264_cabac_bypass(&d->cabac))
                k++;
            suffix = (1 << k) - (1 << 3);
            while (--k >= 3)
                suffix += h264_cabac_bypass(&d->cabac)
                          << k;
            /* remaining 3 bits */
            {
                int i;
                for (i = 2; i >= 0; i--)
                    suffix +=
                        h264_cabac_bypass(&d->cabac) << i;
            }
            abs_val += suffix;
        }
        return h264_cabac_bypass_sign(&d->cabac,
                                      abs_val);
    }
}

#ifdef H264_DEBUG
#include <stdio.h>
#endif
/* ---------- macroblock decode ---------- */
struct h264_part {
    int px, py, pw, ph;     /* 4x4 units */
    int uses[2];
    int refidx[2];
    int mv[2][2];
    int direct;
    int quad;               /* 8x8 quadrant 0..3 */
};
/* neighbour nz count for a 4x4 block; *avail set */
static int h264_nb_nz(struct h264dec *d, int mbx,
                      int mby, int bx, int by,
                      int *avail)
{
    int blk;
    struct h264_mbinfo *m =
        h264_nb_blk(d, mbx, mby, bx, by, &blk);
    *avail = m != 0;
    return m ? m->nz[blk] : 0;
}
static int h264_nc(struct h264dec *d, int mbx, int mby,
                   int bx, int by)
{
    int aa, ab;
    int na = h264_nb_nz(d, mbx, mby, bx - 1, by, &aa);
    int nb = h264_nb_nz(d, mbx, mby, bx, by - 1, &ab);
    if (aa && ab)
        return (na + nb + 1) >> 1;
    if (aa)
        return na;
    if (ab)
        return nb;
    return 0;
}
static int h264_cbf_cond(struct h264dec *d, int mbx,
                         int mby, int bx, int by)
{
    int avail;
    int nz = h264_nb_nz(d, mbx, mby, bx, by, &avail);
    if (!avail) {
        /* unavailable neighbour: condTermFlag is 1
           when the current MB is intra, else 0
           (spec Table 9-5) */
        struct h264_frame *cur = &d->frames[d->cur];
        return cur->mb[mby * d->pic_mb_w + mbx].intra;
    }
    return nz > 0;
}
/* direct mode MV/ref for one partition (spec
   8.4.1.2).  Fills part uses/refidx/mv. */
static void h264_direct_part(struct h264dec *d,
                             int mbx, int mby,
                             struct h264_part *pt)
{
    int list;
    /* co-located block for this partition: 16x16
       uses block 0, an 8x8 quadrant uses its
       bottom-right 4x4 block (direct_8x8_inference
       mapping), a 4x4 partition uses itself */
    int col_blk = pt->pw >= 4 ? 0 :
                  pt->pw == 2 ? (pt->py + 1) * 4 + pt->px + 1 :
                                pt->py * 4 + pt->px;
    pt->direct = 1;
    if (d->sl.direct_spatial) {
        /* Spatial direct ref/MV are derived once per
           MB from the neighbours of the MB top-left
           corner (A left, B top, C top-right or D
           top-left), then applied to every direct
           partition; only colZeroFlag is per 8x8
           quadrant (spec 8.4.1.2.1). */
        int coords[3][2] = {{-1, 0}, {0, -1}, {4, -1}};
        int i;
        for (list = 0; list < 2; list++) {
            int refs[3], mvs[3][2], best = -1, match = 0;
            for (i = 0; i < 3; i++) {
                int blk;
                struct h264_mbinfo *m = h264_nb_blk(
                    d, mbx, mby, coords[i][0],
                    coords[i][1], &blk);
                if (!m && i == 2)
                    m = h264_nb_blk(d, mbx, mby, -1, -1,
                                    &blk);
                if (m && !m->intra &&
                    m->ref[list][blk] >= 0) {
                    refs[i] = m->ref[list][blk];
                    mvs[i][0] = m->mv[list][blk][0];
                    mvs[i][1] = m->mv[list][blk][1];
                } else {
                    refs[i] = -1;
                    mvs[i][0] = mvs[i][1] = 0;
                }
                if (refs[i] >= 0 &&
                    (best < 0 || refs[i] < best))
                    best = refs[i];
            }
            pt->refidx[list] = best;
            pt->uses[list] = best >= 0;
            pt->mv[list][0] = pt->mv[list][1] = 0;
            if (best >= 0) {
                for (i = 0; i < 3; i++)
                    if (refs[i] == best)
                        match++;
                if (match > 1) {
                    int a = mvs[0][0], b = mvs[1][0],
                        c = mvs[2][0];
                    pt->mv[list][0] =
                        a + b + c -
                        (a < b ? (a < c ? a : c)
                               : (b < c ? b : c)) -
                        (a > b ? (a > c ? a : c)
                               : (b > c ? b : c));
                    a = mvs[0][1]; b = mvs[1][1];
                    c = mvs[2][1];
                    pt->mv[list][1] =
                        a + b + c -
                        (a < b ? (a < c ? a : c)
                               : (b < c ? b : c)) -
                        (a > b ? (a > c ? a : c)
                               : (b > c ? b : c));
                } else {
                    for (i = 0; i < 3; i++)
                        if (refs[i] == best) {
                            pt->mv[list][0] = mvs[i][0];
                            pt->mv[list][1] = mvs[i][1];
                        }
                }
            }
        }
        if (pt->refidx[0] < 0 && pt->refidx[1] < 0) {
            pt->refidx[0] = pt->refidx[1] = 0;
            pt->uses[0] = pt->uses[1] = 1;
        }
        /* colZeroFlag, per list: zero that list's MV
           when its refIdx is 0 and the co-located
           block is intra or has refIdx 0 (in either
           list, L0 first) with a near-zero MV */
        if (d->col_pic >= 0 &&
            d->frames[d->col_pic].ref != 2) {
            struct h264_mbinfo *cm =
                &d->frames[d->col_pic]
                     .mb[mby * d->pic_mb_w + mbx];
            int col_zero = 0;
            if (!cm->intra) {
                if (cm->ref[0][col_blk] == 0 &&
                    h264_abs(cm->mv[0][col_blk][0]) <= 1 &&
                    h264_abs(cm->mv[0][col_blk][1]) <= 1)
                    col_zero = 1;
                else if (cm->ref[0][col_blk] < 0 &&
                         cm->ref[1][col_blk] == 0 &&
                         h264_abs(cm->mv[1][col_blk][0]) <= 1 &&
                         h264_abs(cm->mv[1][col_blk][1]) <= 1)
                    col_zero = 1;
            }
            if (col_zero)
                for (list = 0; list < 2; list++)
                    if (pt->refidx[list] == 0)
                        pt->mv[list][0] =
                            pt->mv[list][1] = 0;
        }
    } else {
        /* temporal direct */
        int mv_col[2] = {0, 0};
        int refidx0 = 0;
        int col_refpic = -1;
        if (d->col_pic >= 0) {
            struct h264_mbinfo *cm =
                &d->frames[d->col_pic]
                     .mb[mby * d->pic_mb_w + mbx];
            if (!cm->intra) {
                int cl = cm->ref[0][col_blk] >= 0 ? 0 : 1;
                if (cm->ref[cl][col_blk] >= 0) {
                    mv_col[0] = cm->mv[cl][col_blk][0];
                    mv_col[1] = cm->mv[cl][col_blk][1];
                    col_refpic = cm->refpic[cl][col_blk];
                }
            }
        }
        if (col_refpic >= 0) {
            int i;
            refidx0 = 0;
            for (i = 0; i < d->nref[0]; i++)
                if (d->reflist[0][i] == col_refpic)
                    refidx0 = i;
        }
        pt->uses[0] = pt->uses[1] = 1;
        pt->refidx[0] = refidx0;
        pt->refidx[1] = 0;
        if (col_refpic < 0 ||
            d->frames[col_refpic].ref == 2) {
            pt->mv[0][0] = mv_col[0];
            pt->mv[0][1] = mv_col[1];
            pt->mv[1][0] = pt->mv[1][1] = 0;
        } else {
            int poc_cur = d->frames[d->cur].poc;
            int poc0 = d->frames[col_refpic].poc;
            int poc1 = d->frames[d->reflist[1][0]].poc;
            int td = h264_clip3(-128, 127, poc1 - poc0);
            int tb = h264_clip3(-128, 127,
                                poc_cur - poc0);
            if (td == 0) {
                pt->mv[0][0] = mv_col[0];
                pt->mv[0][1] = mv_col[1];
                pt->mv[1][0] = pt->mv[1][1] = 0;
            } else {
                int tx = (16384 + (h264_abs(td) >> 1)) /
                         td;
                int dist = h264_clip3(
                    -1024, 1023, (tb * tx + 32) >> 6);
                pt->mv[0][0] =
                    (dist * mv_col[0] + 128) >> 8;
                pt->mv[0][1] =
                    (dist * mv_col[1] + 128) >> 8;
                pt->mv[1][0] = pt->mv[0][0] - mv_col[0];
                pt->mv[1][1] = pt->mv[0][1] - mv_col[1];
            }
        }
    }
}
/* fill mbinfo mv/ref for a partition's 4x4 blocks */
static void h264_fill_part(struct h264dec *d, int mb,
                           const struct h264_part *pt)
{
    struct h264_mbinfo *mi = &d->frames[d->cur].mb[mb];
    int x, y, list;
    for (y = pt->py; y < pt->py + pt->ph; y++)
        for (x = pt->px; x < pt->px + pt->pw; x++) {
            int blk = y * 4 + x;
            mi->part_direct[blk] =
                (h264_u8)pt->direct;
            if (pt->direct) {
                d->mvd_cache[mb][0][blk][0] = 0;
                d->mvd_cache[mb][0][blk][1] = 0;
                d->mvd_cache[mb][1][blk][0] = 0;
                d->mvd_cache[mb][1][blk][1] = 0;
            }
            for (list = 0; list < 2; list++) {
                if (pt->uses[list]) {
                    mi->ref[list][blk] =
                        (h264_i8)pt->refidx[list];
                    mi->refpic[list][blk] = (h264_i8)
                        d->reflist[list][pt->refidx[list]];
                    mi->mv[list][blk][0] =
                        (h264_i16)pt->mv[list][0];
                    mi->mv[list][blk][1] =
                        (h264_i16)pt->mv[list][1];
                } else {
                    mi->ref[list][blk] = -1;
                    mi->refpic[list][blk] = -1;
                    mi->mv[list][blk][0] = 0;
                    mi->mv[list][blk][1] = 0;
                }
            }
        }
}
/* motion-compensate one partition (luma+chroma)
   into the current frame */
static void h264_mc_part(struct h264dec *d, int mbx,
                         int mby,
                         const struct h264_part *pt)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int x0 = mbx * 16 + pt->px * 4;
    int y0 = mby * 16 + pt->py * 4;
    int w = pt->pw * 4, h = pt->ph * 4;
    h264_u8 pred[2][16 * 16];
    h264_u8 cpred[2][2][8 * 8];
    int list, comp;
    int mode = 0, wgt[2][3], off[2][3], denom[3];
    for (list = 0; list < 2; list++)
        for (comp = 0; comp < 3; comp++) {
            wgt[list][comp] = 1;
            off[list][comp] = 0;
        }
    denom[0] = d->sl.luma_log2_denom;
    denom[1] = denom[2] = d->sl.chroma_log2_denom;
    if (pt->uses[0] && pt->uses[1] &&
        d->sl.pps->weighted_bipred == 2) {
        int w0 = h264_implicit_weight(
            d, d->reflist[0][pt->refidx[0]],
            d->reflist[1][pt->refidx[1]]);
        mode = 2;
        for (comp = 0; comp < 3; comp++) {
            wgt[0][comp] = w0;
            wgt[1][comp] = 64 - w0;
        }
    } else if ((d->sl.type == 0 &&
                d->sl.pps->weighted_pred) ||
               (d->sl.type == 1 &&
                d->sl.pps->weighted_bipred == 1)) {
        mode = 1;
        for (list = 0; list < 2; list++)
            if (pt->uses[list])
                for (comp = 0; comp < 3; comp++) {
                    wgt[list][comp] =
                        d->sl.weight[list]
                                    [pt->refidx[list]]
                                    [comp];
                    off[list][comp] =
                        d->sl.offset[list]
                                    [pt->refidx[list]]
                                    [comp];
                }
    }
    for (list = 0; list < 2; list++) {
        const struct h264_frame *ref;
        if (!pt->uses[list])
            continue;
        ref = &d->frames[d->reflist[list][pt->refidx[list]]];
        h264_mc_luma(ref, x0, y0, w, h,
                     pt->mv[list][0], pt->mv[list][1],
                     pred[list], 16);
        for (comp = 0; comp < 2; comp++)
            h264_mc_chroma(ref, comp, x0 / 2, y0 / 2,
                           w / 2, h / 2,
                           pt->mv[list][0],
                           pt->mv[list][1],
                           cpred[list][comp], 8);
    }
    if (pt->uses[0] && pt->uses[1]) {
        h264_combine(cur->y + y0 * H264DEC_MAXW + x0,
                     H264DEC_MAXW, pred[0], 16,
                     pred[1], 16, w, h, mode,
                     wgt[0][0], off[0][0],
                     wgt[1][0], off[1][0], denom[0]);
        for (comp = 0; comp < 2; comp++) {
            h264_u8 *plane = comp == 0 ? cur->u : cur->v;
            h264_combine(
                plane + (y0 / 2) * (H264DEC_MAXW / 2) +
                    x0 / 2,
                H264DEC_MAXW / 2, cpred[0][comp], 8,
                cpred[1][comp], 8, w / 2, h / 2, mode,
                wgt[0][comp + 1], off[0][comp + 1],
                wgt[1][comp + 1], off[1][comp + 1],
                denom[comp + 1]);
        }
    } else {
        list = pt->uses[0] ? 0 : 1;
        h264_combine(cur->y + y0 * H264DEC_MAXW + x0,
                     H264DEC_MAXW, pred[list], 16,
                     0, 0, w, h, mode,
                     wgt[list][0], off[list][0],
                     0, 0, denom[0]);
        for (comp = 0; comp < 2; comp++) {
            h264_u8 *plane = comp == 0 ? cur->u : cur->v;
            h264_combine(
                plane + (y0 / 2) * (H264DEC_MAXW / 2) +
                    x0 / 2,
                H264DEC_MAXW / 2, cpred[list][comp], 8,
                0, 0, w / 2, h / 2, mode,
                wgt[list][comp + 1],
                off[list][comp + 1], 0, 0,
                denom[comp + 1]);
        }
    }
}

/* decode + apply residual for one MB.  cbp:
   luma bits 0..3, chroma in bits 4..5.
   intra16: luma DC block present.
   Returns 0 or -1. */
/* when store4/store8/storec are non-NULL the
   dequantised coefficients are stored there instead
   of being inverse-transformed into the frame
   (intra MBs reconstruct block by block) */
static int h264_residual_mb(struct h264dec *d,
                            struct h264_br *br,
                            int mbx, int mby,
                            int cbp, int intra,
                            int intra16, int transform8,
                            h264_i16 *store4,
                            h264_i16 *store8,
                            h264_i16 *storec)
{
    struct h264_frame *cur = &d->frames[d->cur];
    struct h264_mbinfo *mi =
        &cur->mb[mby * d->pic_mb_w + mbx];
    int cabac = d->sl.pps->entropy_cabac;
    int qp = d->qp;
    int cbp_luma = cbp & 15;
    int cbp_chroma = (cbp >> 4) & 3;
    const h264_u8 *wlist_y =
        d->sl.pps->scaling4[intra ? 0 : 3];
    int quad, blk, comp;
    mi->cbp = (h264_u8)cbp;
    mi->transform8 = (h264_u8)transform8;
    /* DC cbf flags are neighbour context for later
       MBs: clear all three up front so a non-intra16
       MB (or cbp_chroma==0) does not leak a stale
       flag from the DPB slot's previous picture.
       The DC stages below set the ones present. */
    mi->nz_dc[0] = mi->nz_dc[1] = mi->nz_dc[2] = 0;
    /* luma DC (intra 16x16) */
    if (intra16) {
        h264_i16 dc[16];
        int tc, i;
        for (i = 0; i < 16; i++)
            dc[i] = 0;
        if (cabac) {
            int ca = 0, cb = 0;
            struct h264_mbinfo *a =
                h264_nb_mb(d, mbx - 1, mby);
            struct h264_mbinfo *b =
                h264_nb_mb(d, mbx, mby - 1);
            ca = a ? a->nz_dc[0] > 0 : intra;
            cb = b ? b->nz_dc[0] > 0 : intra;
            tc = h264_cabac_block(&d->cabac, 0, 16,
                                  ca, cb, dc);
        } else {
            /* nC neighbours for the luma DC block
               are the spatially adjacent 4x4 blocks:
               left MB block (3,0), top MB block
               (0,3) (spec 9.2.1), not the DC blocks
               of the neighbouring MBs */
            int aa, ab, na = 0, nb = 0, nc;
            struct h264_mbinfo *a =
                h264_nb_mb(d, mbx - 1, mby);
            struct h264_mbinfo *b =
                h264_nb_mb(d, mbx, mby - 1);
            aa = a != 0;
            ab = b != 0;
            if (a)
                na = a->nz[3];
            if (b)
                nb = b->nz[12];
            nc = aa && ab ? (na + nb + 1) >> 1 :
                 aa ? na : ab ? nb : 0;
            tc = h264_cavlc_block(br, nc, 16, 0, dc);
        }
        if (tc < 0)
            return -1;
        mi->nz_dc[0] = (h264_u8)tc;
        /* dc[] is in scan order; unscan to raster
           4x4 of DC values, Hadamard + dequant */
        {
            h264_i16 raster[16];
            int x, y;
            for (i = 0; i < 16; i++)
                raster[h264_zigzag4[i]] = dc[i];
            h264_luma_dc(raster, qp, wlist_y);
            /* store DC residual per 4x4 block into
               the AC stage via a side array in
               coeff scratch: reuse d->coeff[0..15]
               indexed by raster block */
            for (y = 0; y < 4; y++)
                for (x = 0; x < 4; x++)
                    d->coeff[y * 4 + x] =
                        raster[y * 4 + x];
        }
    }
    /* luma blocks */
    for (quad = 0; quad < 4; quad++) {
        int qx = (quad & 1) * 2, qy = (quad >> 1) * 2;
#ifdef H264_DEBUG
        if (mbx == 0 && mby == 2)
            fprintf(stderr, "quad %d start modes11=%d 15=%d\n",
                    quad, mi->intra_mode[11],
                    mi->intra_mode[15]);
#endif
        if (!(cbp_luma & (1 << quad))) {
            /* zero nz for the quadrant blocks
               (DC-only intra16 still adds DC) */
            int bx, by;
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++) {
                    int rblk = (qy + by) * 4 + qx + bx;
                    mi->nz[rblk] = 0;
                    if (intra16) {
                        h264_i16 c[16];
                        int i;
                        for (i = 0; i < 16; i++)
                            c[i] = 0;
                        c[0] = d->coeff[rblk];
                        if (store4) {
                            for (i = 0; i < 16; i++)
                                store4[rblk * 16 + i] =
                                    c[i];
                        } else {
                            h264_itransform4(
                                c,
                                cur->y +
                                    (mby * 16 +
                                     (qy + by) * 4) *
                                        H264DEC_MAXW +
                                    mbx * 16 +
                                    (qx + bx) * 4,
                                H264DEC_MAXW);
                        }
                    } else if (store4) {
                        int i;
                        for (i = 0; i < 16; i++)
                            store4[rblk * 16 + i] = 0;
                    }
                }
            continue;
        }
        if (transform8) {
            h264_i16 c8[64];
            int tc = 0, i;
            for (i = 0; i < 64; i++)
                c8[i] = 0;
            if (cabac) {
                int ca = 0, cb = 0;
                struct h264_mbinfo *a;
                /* left 8x8 block */
                if (qx > 0)
                    ca = (cbp_luma &
                          (1 << (quad - 1))) != 0;
                else if ((a = h264_nb_mb(d, mbx - 1,
                                         mby)) != 0)
                    ca = (a->cbp &
                          (1 << (quad + 1))) != 0;
                else
                    ca = intra;
                if (qy > 0)
                    cb = (cbp_luma &
                          (1 << (quad - 2))) != 0;
                else if ((a = h264_nb_mb(d, mbx,
                                         mby - 1)) != 0)
                    cb = (a->cbp &
                          (1 << (quad + 2))) != 0;
                else
                    cb = intra;
                {
                    h264_i16 scan[64];
                    for (i = 0; i < 64; i++)
                        scan[i] = 0;
                    tc = h264_cabac_block(
                        &d->cabac, 5, 64, ca, cb, scan);
                    if (tc < 0)
                        return -1;
                    for (i = 0; i < 64; i++)
                        c8[h264_zigzag8[i]] = scan[i];
                }
            } else {
                int sub;
                for (sub = 0; sub < 4; sub++) {
                    int sx = sub & 1, sy = sub >> 1;
                    int bx = qx + sx, by = qy + sy;
                    h264_i16 c4[16];
                    int nc = h264_nc(d, mbx, mby,
                                     bx, by);
                    int t;
                    for (i = 0; i < 16; i++)
                        c4[i] = 0;
                    t = h264_cavlc_block(br, nc, 16,
                                         0, c4);
                    if (t < 0)
                        return -1;
                    mi->nz[by * 4 + bx] = (h264_u8)t;
                    tc += t;
                    for (i = 0; i < 16; i++) {
                        c8[h264_zigzag8[sub + 4 * i]] = /* CAVLC 8x8 interleaved scan: sub-block sub holds scan positions sub, sub+4, ... */
                            c4[i];
                    }
                }
            }
            if (cabac) {
                int bx, by;
                for (by = 0; by < 2; by++)
                    for (bx = 0; bx < 2; bx++)
                        mi->nz[(qy + by) * 4 + qx + bx] =
                            tc > 0 ? 1 : 0;
            }
            h264_dequant8(c8, qp,
                          d->sl.pps->scaling8[intra
                                                  ? 0
                                                  : 1]);
            if (store8) {
                for (i = 0; i < 64; i++)
                    store8[quad * 64 + i] = c8[i];
            } else {
                h264_itransform8(
                    c8,
                    cur->y + (mby * 16 + qy * 4) *
                                 H264DEC_MAXW +
                        mbx * 16 + qx * 4,
                    H264DEC_MAXW);
            }
        } else {
            int bx, by;
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++) {
                    int rblk = (qy + by) * 4 + qx + bx;
                    h264_i16 c[16];
                    int tc, i;
                    for (i = 0; i < 16; i++)
                        c[i] = 0;
                    if (cabac) {
                        int cat = intra16 ? 1 : 2;
                        int maxc = intra16 ? 15 : 16;
                        int ca = h264_cbf_cond(
                            d, mbx, mby, qx + bx - 1,
                            qy + by);
                        int cb = h264_cbf_cond(
                            d, mbx, mby, qx + bx,
                            qy + by - 1);
                        h264_i16 scan[16];
                        for (i = 0; i < 16; i++)
                            scan[i] = 0;
                        tc = h264_cabac_block(
                            &d->cabac, cat, maxc,
                            ca, cb, scan);
                        if (tc < 0)
                            return -1;
                        for (i = 0; i < maxc; i++)
                            c[h264_zigzag4[intra16
                                               ? i + 1
                                               : i]] =
                                scan[i];
                    } else {
                        int nc = h264_nc(d, mbx, mby,
                                         qx + bx,
                                         qy + by);
                        h264_i16 scan[16];
                        for (i = 0; i < 16; i++)
                            scan[i] = 0;
                        tc = h264_cavlc_block(
                            br, nc, intra16 ? 15 : 16,
                            0, scan);
                        if (tc < 0)
                            return -1;
                        for (i = 0;
                             i < (intra16 ? 15 : 16);
                             i++)
                            c[h264_zigzag4[intra16
                                               ? i + 1
                                               : i]] =
                                scan[i];
                    }
                    mi->nz[rblk] = (h264_u8)tc;
                    if (intra16) {
                        /* DC already dequantised by
                           h264_luma_dc: save/restore
                           around the AC dequant */
                        h264_i16 save_dc = d->coeff[rblk];
                        h264_dequant4(c, qp, wlist_y);
                        c[0] = save_dc;
                    } else {
                        h264_dequant4(c, qp, wlist_y);
                    }
                    if (store4) {
                        for (i = 0; i < 16; i++)
                            store4[rblk * 16 + i] = c[i];
                    } else {
                        h264_itransform4(
                            c,
                            cur->y + (mby * 16 +
                                      (qy + by) * 4) *
                                         H264DEC_MAXW +
                                mbx * 16 + (qx + bx) * 4,
                            H264DEC_MAXW);
                    }
                }
        }
    }
#ifdef H264_DEBUG
    if (mbx == 0 && mby == 2)
        fprintf(stderr, "residual after luma modes11=%d 15=%d\n",
                mi->intra_mode[11], mi->intra_mode[15]);
#endif
    /* chroma */
    if (cbp_chroma >= 1) {
        for (comp = 0; comp < 2; comp++) {
            h264_i16 dc[4];
            int tc, i;
            int qpc = h264_chroma_qp[h264_clip3(
                0, 51,
                qp + d->sl.pps->chroma_qp_offset[comp])];
            const h264_u8 *wlist =
                d->sl.pps->scaling4[intra ? 1 + comp
                                          : 4 + comp];
            for (i = 0; i < 4; i++)
                dc[i] = 0;
            if (cabac) {
                int ca = 0, cb = 0;
                struct h264_mbinfo *a =
                    h264_nb_mb(d, mbx - 1, mby);
                struct h264_mbinfo *b =
                    h264_nb_mb(d, mbx, mby - 1);
                ca = a ? a->nz_dc[1 + comp] > 0 : intra;
                cb = b ? b->nz_dc[1 + comp] > 0 : intra;
                tc = h264_cabac_block(&d->cabac, 3, 4,
                                      ca, cb, dc);
            } else {
                tc = h264_cavlc_block(br, 0, 4, 1, dc);
            }
            if (tc < 0)
                return -1;
            mi->nz_dc[1 + comp] = (h264_u8)tc;
            /* dc scan order -> raster 2x2:
               scan positions 0,1,2,3 map to
               (0,0),(1,0),(0,1),(1,1) */
            {
                h264_i16 raster[4];
                raster[0] = dc[0];
                raster[1] = dc[1];
                raster[2] = dc[2];
                raster[3] = dc[3];
                h264_chroma_dc(raster, qpc, wlist);
                d->coeff[16 + comp * 4 + 0] = raster[0];
                d->coeff[16 + comp * 4 + 1] = raster[1];
                d->coeff[16 + comp * 4 + 2] = raster[2];
                d->coeff[16 + comp * 4 + 3] = raster[3];
            }
        }
        /* AC blocks: both components after both DCs
           (spec 7.3.5.2) */
        for (comp = 0; comp < 2; comp++) {
            int qpc = h264_chroma_qp[h264_clip3(
                0, 51,
                qp + d->sl.pps->chroma_qp_offset[comp])];
            const h264_u8 *wlist =
                d->sl.pps->scaling4[intra ? 1 + comp
                                          : 4 + comp];
            {
                int bx, by;
                for (by = 0; by < 2; by++)
                    for (bx = 0; bx < 2; bx++) {
                        int rblk = by * 2 + bx;
                        h264_i16 c[16];
                        int t2, i2;
                        for (i2 = 0; i2 < 16; i2++)
                            c[i2] = 0;
                        if (cbp_chroma == 2) {
                            if (cabac) {
                                /* neighbour chroma
                                   block cbf */
                                int ca = 0, cb = 0;
                                if (bx > 0)
                                    ca = mi->nz[16 +
                                                comp * 4 +
                                                rblk - 1] > 0;
                                else {
                                    struct h264_mbinfo *a =
                                        h264_nb_mb(
                                            d, mbx - 1,
                                            mby);
                                    ca = a ? a->nz[16 +
                                                   comp * 4 +
                                                   by * 2 +
                                                   1] > 0
                                           : intra;
                                }
                                if (by > 0)
                                    cb = mi->nz[16 +
                                                comp * 4 +
                                                rblk - 2] > 0;
                                else {
                                    struct h264_mbinfo *b =
                                        h264_nb_mb(
                                            d, mbx,
                                            mby - 1);
                                    cb = b ? b->nz[16 +
                                                   comp * 4 +
                                                   2 + bx] > 0
                                           : intra;
                                }
                                {
                                    h264_i16 scan[16];
                                    for (i2 = 0; i2 < 16;
                                         i2++)
                                        scan[i2] = 0;
                                    t2 = h264_cabac_block(
                                        &d->cabac, 4, 15,
                                        ca, cb, scan);
                                    if (t2 < 0)
                                        return -1;
                                    for (i2 = 0; i2 < 15;
                                         i2++)
                                        c[h264_zigzag4
                                              [i2 + 1]] =
                                            scan[i2];
                                }
                            } else {
                                /* nC from neighbour
                                   chroma blocks */
                                int na = -1, nb = -1, nc;
                                if (bx > 0)
                                    na = mi->nz[16 +
                                                comp * 4 +
                                                rblk - 1];
                                else {
                                    struct h264_mbinfo *a =
                                        h264_nb_mb(
                                            d, mbx - 1,
                                            mby);
                                    if (a)
                                        na = a->nz[16 +
                                                   comp * 4 +
                                                   by * 2 +
                                                   1];
                                }
                                if (by > 0)
                                    nb = mi->nz[16 +
                                                comp * 4 +
                                                rblk - 2];
                                else {
                                    struct h264_mbinfo *b =
                                        h264_nb_mb(
                                            d, mbx,
                                            mby - 1);
                                    if (b)
                                        nb = b->nz[16 +
                                                   comp * 4 +
                                                   2 + bx];
                                }
                                nc = na >= 0 && nb >= 0
                                    ? (na + nb + 1) >> 1
                                    : na >= 0 ? na
                                    : nb >= 0 ? nb : 0;
                                {
                                    h264_i16 scan[16];
                                    for (i2 = 0; i2 < 16;
                                         i2++)
                                        scan[i2] = 0;
                                    t2 = h264_cavlc_block(
                                        br, nc, 15, 0,
                                        scan);
                                    if (t2 < 0)
                                        return -1;
                                    for (i2 = 0; i2 < 15;
                                         i2++)
                                        c[h264_zigzag4
                                              [i2 + 1]] =
                                            scan[i2];
                                }
                            }
                        } else {
                            t2 = 0;
                        }
                        mi->nz[16 + comp * 4 + rblk] =
                            (h264_u8)t2;
                        c[0] = d->coeff[16 + comp * 4 +
                                        rblk];
                        {
                            /* dequant AC only: save
                               DC, dequant, restore */
                            h264_i16 save_dc = c[0];
                            h264_dequant4(c, qpc, wlist);
                            c[0] = save_dc;
                        }
                        if (storec) {
                            int i3;
                            for (i3 = 0; i3 < 16; i3++)
                                storec[(comp * 4 +
                                        rblk) * 16 + i3] =
                                    c[i3];
                        } else {
                            h264_u8 *plane =
                                comp == 0 ? cur->u
                                          : cur->v;
                            h264_itransform4(
                                c,
                                plane +
                                    (mby * 8 + by * 4) *
                                        (H264DEC_MAXW / 2) +
                                    mbx * 8 + bx * 4,
                                H264DEC_MAXW / 2);
                        }
                    }
            }
        }
    } else {
        int i;
        mi->nz_dc[1] = mi->nz_dc[2] = 0;
        for (i = 0; i < 8; i++)
            mi->nz[16 + i] = 0;
        if (storec)
            for (i = 0; i < 8 * 16; i++)
                storec[i] = 0;
    }
    (void)blk;
    return 0;
}

/* ---------- MB syntax elements (both entropies) ---------- */
static int h264_read_cbp(struct h264dec *d,
                         struct h264_br *br,
                         int mbx, int mby, int intra)
{
    if (!d->sl.pps->entropy_cabac) {
        int code = h264_ue(br);
        if (code > 47)
            return -1;
        return intra ? h264_me_intra_cbp[code]
                     : h264_me_inter_cbp[code];
    }
    {
        struct h264_mbinfo *a =
            h264_nb_mb(d, mbx - 1, mby);
        struct h264_mbinfo *b =
            h264_nb_mb(d, mbx, mby - 1);
        int left_cbp = a ? a->cbp : 0xF;
        int top_cbp = b ? b->cbp : 0xF;
        int cbp = 0, i;
        for (i = 0; i < 4; i++) {
            int ctx;
            switch (i) {
            case 0:
                ctx = !(left_cbp & 2) +
                      2 * !(top_cbp & 4);
                break;
            case 1:
                ctx = !(cbp & 1) + 2 * !(top_cbp & 8);
                break;
            case 2:
                ctx = !(left_cbp & 8) + 2 * !(cbp & 1);
                break;
            default:
                ctx = !(cbp & 4) + 2 * !(cbp & 2);
                break;
            }
            if (h264_cabac_bin(&d->cabac, 73 + ctx))
                cbp |= 1 << i;
        }
        {
            int ctx = (a && ((a->cbp >> 4) & 3) > 0) +
                      2 * (b && ((b->cbp >> 4) & 3) > 0);
            if (h264_cabac_bin(&d->cabac, 77 + ctx)) {
                int ctx2 =
                    (a && ((a->cbp >> 4) & 3) == 2) +
                    2 * (b && ((b->cbp >> 4) & 3) == 2);
                cbp |= (h264_cabac_bin(&d->cabac,
                                       81 + ctx2)
                            ? 2
                            : 1)
                       << 4;
            }
        }
        return cbp;
    }
}
static int h264_read_qp_delta(struct h264dec *d,
                              struct h264_br *br)
{
    int delta;
    if (!d->sl.pps->entropy_cabac) {
        delta = h264_se(br);
    } else {
        int val = 0;
        if (h264_cabac_bin(&d->cabac,
                           60 + (d->last_qp_delta != 0))) {
            val = 1;
            while (h264_cabac_bin(
                &d->cabac, val == 1 ? 62 : 63)) {
                val++;
                if (val > 60)
                    break;
            }
        }
        delta = (val + 1) >> 1;
        if (!(val & 1))
            delta = -delta;
    }
    d->last_qp_delta = delta;
    d->qp = (d->qp + delta + 52) % 52;
    if (d->qp < 0)
        d->qp += 52;
    return delta;
}
static int h264_read_transform8(struct h264dec *d,
                                struct h264_br *br,
                                int mbx, int mby)
{
    if (!d->sl.pps->entropy_cabac)
        return h264_bit(br);
    {
        struct h264_mbinfo *a =
            h264_nb_mb(d, mbx - 1, mby);
        struct h264_mbinfo *b =
            h264_nb_mb(d, mbx, mby - 1);
        int ctx = (a && a->transform8) +
                  (b && b->transform8);
        return h264_cabac_bin(&d->cabac, 399 + ctx);
    }
}
static int h264_read_chroma_mode(struct h264dec *d,
                                 struct h264_br *br,
                                 int mbx, int mby)
{
    if (!d->sl.pps->entropy_cabac)
        return h264_ue(br);
    {
        struct h264_mbinfo *a =
            h264_nb_mb(d, mbx - 1, mby);
        struct h264_mbinfo *b =
            h264_nb_mb(d, mbx, mby - 1);
        /* ctxInc = condA + condB (not weighted) */
        int ctx = (a && a->intra &&
                   a->chroma_mode != 0) +
                  (b && b->intra &&
                   b->chroma_mode != 0);
        if (!h264_cabac_bin(&d->cabac, 64 + ctx))
            return 0;
        if (!h264_cabac_bin(&d->cabac, 67))
            return 1;
        return 2 + h264_cabac_bin(&d->cabac, 67);
    }
}
/* most probable intra mode for block (bx,by) 4x4
   units (or 8x8 when step=2).  Neighbours are the
   adjacent 4x4 blocks (bx-1,by) and (bx,by-1)
   even for 8x8 blocks (spec 8.3.2.1 derives from
   the 4x4 neighbour modes), not a whole 8x8 step
   away. */
static int h264_pred_intra_mode(struct h264dec *d,
                                int mbx, int mby,
                                int bx, int by, int step)
{
    int blk_a, blk_b;
    int mode_a = 2, mode_b = 2;
    struct h264_mbinfo *a;
    struct h264_mbinfo *b;
    (void)step;
    a = h264_nb_blk(d, mbx, mby, bx - 1, by, &blk_a);
    b = h264_nb_blk(d, mbx, mby, bx, by - 1, &blk_b);
    /* spec 8.3.1.1: if either neighbour is not
       available the predicted mode is DC */
    if (!a || !b)
        return 2;
    if (d->sl.pps->constrained_intra &&
        (!a->intra || !b->intra))
        return 2;
    if (a->intra && a->type != H264_MBT_PCM &&
        a->intra_mode[blk_a] < 9)
        mode_a = a->intra_mode[blk_a];
    if (b->intra && b->type != H264_MBT_PCM &&
        b->intra_mode[blk_b] < 9)
        mode_b = b->intra_mode[blk_b];
#ifdef H264_DEBUG
    if (mbx == 1 && mby == 2)
        fprintf(stderr, "pred %d,%d a=%p blk_a=%d mode_a=%d "
                "b=%p blk_b=%d mode_b=%d\n",
                bx, by, (void *)a, blk_a, mode_a,
                (void *)b, blk_b, mode_b);
#endif
    return mode_a < mode_b ? mode_a : mode_b;
}
static int h264_read_intra_mode(struct h264dec *d,
                                struct h264_br *br,
                                int pred_mode)
{
    int prev, rem;
    if (!d->sl.pps->entropy_cabac) {
        prev = h264_bit(br);
        if (prev)
            return pred_mode;
        rem = h264_bits(br, 3);
    } else {
        prev = h264_cabac_bin(&d->cabac, 68);
        if (prev)
            return pred_mode;
        /* CABAC rem_intra_pred_mode bins are
           LSB first (spec Table 9-38) */
        rem = h264_cabac_bin(&d->cabac, 69) |
              (h264_cabac_bin(&d->cabac, 69) << 1) |
              (h264_cabac_bin(&d->cabac, 69) << 2);
    }
    return rem < pred_mode ? rem : rem + 1;
}

/* collect plane-prediction references for a whole
   MB (luma 16 or chroma 8) and predict */
static void h264_pred_plane_mb(struct h264dec *d,
                               h264_u8 *plane,
                               int stride, int x0, int y0,
                               int size, int mode,
                               int mbx, int mby)
{
    int top[16], left[16], i;
    int have_top = 0, have_left = 0;
    int corner;
    if (mby > 0) {
        int nmb = (mby - 1) * d->pic_mb_w + mbx;
        have_top =
            d->slice_of_mb[nmb] == d->slice_counter &&
            !(d->sl.pps->constrained_intra &&
              !d->frames[d->cur].mb[nmb].intra);
    }
    if (mbx > 0) {
        int nmb = mby * d->pic_mb_w + mbx - 1;
        have_left =
            d->slice_of_mb[nmb] == d->slice_counter &&
            !(d->sl.pps->constrained_intra &&
              !d->frames[d->cur].mb[nmb].intra);
    }
    for (i = 0; i < size; i++) {
        top[i] = have_top
            ? plane[(y0 - 1) * stride + x0 + i] : 128;
        left[i] = have_left
            ? plane[(y0 + i) * stride + x0 - 1] : 128;
    }
    corner = have_top && have_left
        ? plane[(y0 - 1) * stride + x0 - 1]
        : have_top ? top[0]
        : have_left ? left[0] : 128;
    h264_pred_plane(mode, size, top, left, corner,
                    have_top, have_left,
                    plane + y0 * stride + x0, stride);
}
static void h264_pred8_mb(struct h264dec *d,
                          int mbx, int mby,
                          int x0, int y0, int cur_blk,
                          int mode)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int top[17], left[8], i;
    int have_top = h264_sample_avail(d, mbx, mby, x0,
                                     y0 - 1, cur_blk);
    int have_left = h264_sample_avail(d, mbx, mby,
                                      x0 - 1, y0,
                                      cur_blk);
    for (i = 0; i < 8; i++) {
        top[1 + i] = have_top
            ? cur->y[(y0 - 1) * H264DEC_MAXW + x0 + i]
            : 0;
        left[i] = have_left
            ? cur->y[(y0 + i) * H264DEC_MAXW + x0 - 1]
            : 0;
    }
    top[0] = h264_sample_avail(d, mbx, mby, x0 - 1,
                               y0 - 1, cur_blk)
        ? cur->y[(y0 - 1) * H264DEC_MAXW + x0 - 1]
        : (have_top ? top[1]
           : have_left ? left[0] : 128);
    if (h264_sample_avail(d, mbx, mby, x0 + 8, y0 - 1,
                          cur_blk)) {
        for (i = 0; i < 8; i++)
            top[9 + i] =
                cur->y[(y0 - 1) * H264DEC_MAXW + x0 + 8 +
                       i];
    } else {
        for (i = 0; i < 8; i++)
            top[9 + i] = top[8];
    }
    if (!have_top)
        for (i = 0; i < 17; i++)
            top[i] = have_left ? left[0] : 128;
    if (!have_left)
        for (i = 0; i < 8; i++)
            left[i] = have_top ? top[1] : 128;
    h264_pred8(mode, top, left, have_top, have_left,
               cur->y + y0 * H264DEC_MAXW + x0,
               H264DEC_MAXW);
}
/* intra MB body; itype 0=I_NxN, 1..24=I_16x16,
   25=I_PCM.  br positioned after mb_type. */
static int h264_decode_intra_mb(struct h264dec *d,
                                struct h264_br *br,
                                int mbx, int mby,
                                int itype)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int mb = mby * d->pic_mb_w + mbx;
    struct h264_mbinfo *mi = &cur->mb[mb];
    int x0 = mbx * 16, y0 = mby * 16;
    int i, cbp, transform8 = 0, chroma_mode;
    h264_i16 store4[16 * 16];
    h264_i16 store8[4 * 64];
    h264_i16 storec[8 * 16];
    mi->intra = 1;
    mi->skip = 0;
    mi->direct = 0;
    for (i = 0; i < 16; i++) {
        mi->part_direct[i] = 0;
        mi->ref[0][i] = mi->ref[1][i] = -1;
        mi->refpic[0][i] = mi->refpic[1][i] = -1;
        mi->mv[0][i][0] = mi->mv[0][i][1] = 0;
        mi->mv[1][i][0] = mi->mv[1][i][1] = 0;
    }
    if (itype == 25) {
        /* I_PCM: align, copy samples, reinit CABAC */
        int x, y;
        mi->type = H264_MBT_PCM;
        while (br->bits > 0) {
            if (h264_bit(br) != 0)
                return -1;
        }
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++)
                cur->y[(y0 + y) * H264DEC_MAXW + x0 + x] =
                    (h264_u8)h264_bits(br, 8);
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                cur->u[(y0 / 2 + y) *
                           (H264DEC_MAXW / 2) +
                       x0 / 2 + x] =
                    (h264_u8)h264_bits(br, 8);
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                cur->v[(y0 / 2 + y) *
                           (H264DEC_MAXW / 2) +
                       x0 / 2 + x] =
                    (h264_u8)h264_bits(br, 8);
        if (br->over)
            return -1;
        mi->cbp = 47;
        mi->chroma_mode = 0;
        mi->nz_dc[0] = mi->nz_dc[1] = mi->nz_dc[2] = 1;
        for (i = 0; i < 24; i++)
            mi->nz[i] = 16;
        for (i = 0; i < 16; i++)
            mi->intra_mode[i] = 2;
        if (d->sl.pps->entropy_cabac) {
            /* CABAC reinit at next byte boundary */
            int bytepos = (int)(br->p - d->rbsp);
            const signed char (*init)[2] =
                d->sl.type == 2
                    ? h264_cabac_init_i
                    : h264_cabac_init_pb
                          [d->sl.cabac_init_idc];
            h264_cabac_init(&d->cabac,
                            d->rbsp + bytepos,
                            (int)(br->end - d->rbsp) -
                                bytepos,
                            init, d->sl.slice_qp);
        }
        return 0;
    }
    mi->type = H264_MBT_INTRA;
    if (itype == 0) {
        if (d->sl.pps->transform_8x8)
            transform8 = h264_read_transform8(
                d, br, mbx, mby);
        if (transform8) {
            int q;
            for (q = 0; q < 4; q++) {
                int bx = (q & 1) * 2, by = (q >> 1) * 2;
                int pred = h264_pred_intra_mode(
                    d, mbx, mby, bx, by, 2);
                int mode = h264_read_intra_mode(
                    d, br, pred);
                int sub;
                for (sub = 0; sub < 4; sub++)
                    mi->intra_mode[(by + (sub >> 1)) *
                                       4 +
                                   bx + (sub & 1)] =
                        (h264_i8)mode;
            }
        } else {
            int s;
            for (s = 0; s < 16; s++) {
                int bx = h264_blk4_xy[s][0];
                int by = h264_blk4_xy[s][1];
                int pred = h264_pred_intra_mode(
                    d, mbx, mby, bx, by, 1);
                int mode = h264_read_intra_mode(
                    d, br, pred);
                mi->intra_mode[by * 4 + bx] =
                    (h264_i8)mode;
            }
        }
    } else {
        for (i = 0; i < 16; i++)
            mi->intra_mode[i] = 16; /* 16x16 marker */
    }
    chroma_mode = h264_read_chroma_mode(d, br, mbx, mby);
    if (chroma_mode > 3)
        return -1;
    mi->chroma_mode = (h264_i8)chroma_mode;
    if (itype == 0) {
        cbp = h264_read_cbp(d, br, mbx, mby, 1);
        if (cbp < 0)
            return -1;
    } else {
        int t = itype - 1;
        cbp = (t > 11 ? 15 : 0) | (((t % 12) / 4) << 4);
    }
    if (cbp != 0 || itype != 0)
        h264_read_qp_delta(d, br);
    else
        d->last_qp_delta = 0;
    mi->qp = (h264_i8)d->qp;
#ifdef H264_DEBUG
    fprintf(stderr, "intra mb %d,%d itype=%d t8=%d "
            "chroma=%d cbp=%d qp=%d modes=",
            mbx, mby, itype, transform8, chroma_mode,
            cbp, d->qp);
    {
        int j;
        for (j = 0; j < 16; j++)
            fprintf(stderr, "%d", mi->intra_mode[j]);
        fprintf(stderr, "\n");
    }
#endif
    if (h264_residual_mb(d, br, mbx, mby, cbp, 1,
                         itype != 0, transform8,
                         store4, store8, storec) < 0)
        return -1;
#ifdef H264_DEBUG
    if (mbx == 0 && mby == 2)
        fprintf(stderr, "after residual modes11=%d 15=%d\n",
                mi->intra_mode[11], mi->intra_mode[15]);
#endif
    /* reconstruction */
    if (itype != 0) {
        int mode = (itype - 1) % 4;
        h264_pred_plane_mb(d, cur->y, H264DEC_MAXW,
                           x0, y0, 16, mode, mbx, mby);
        for (i = 0; i < 16; i++) {
            int bx = i & 3, by = i >> 2;
            h264_itransform4(
                store4 + i * 16,
                cur->y + (y0 + by * 4) * H264DEC_MAXW +
                    x0 + bx * 4,
                H264DEC_MAXW);
        }
    } else if (transform8) {
        int q;
        for (q = 0; q < 4; q++) {
            int bx = (q & 1) * 2, by = (q >> 1) * 2;
            int mode = mi->intra_mode[by * 4 + bx];
            h264_pred8_mb(d, mbx, mby,
                          x0 + bx * 4, y0 + by * 4,
                          q * 4, mode);
            if (cbp & (1 << q))
                h264_itransform8(
                    store8 + q * 64,
                    cur->y + (y0 + by * 4) *
                                 H264DEC_MAXW +
                        x0 + bx * 4,
                    H264DEC_MAXW);
        }
    } else {
        int s;
        for (s = 0; s < 16; s++) {
            int bx = h264_blk4_xy[s][0];
            int by = h264_blk4_xy[s][1];
            int rblk = by * 4 + bx;
            {
                int top[9], left[4], ht, hl;
                h264_intra_refs4(
                    d, mbx, mby, x0 + bx * 4,
                    y0 + by * 4, s, cur->y,
                    H264DEC_MAXW, 0, top, left, &ht, &hl);
                h264_pred4(mi->intra_mode[rblk], top,
                           left, ht, hl,
                           cur->y + (y0 + by * 4) *
                                        H264DEC_MAXW +
                               x0 + bx * 4,
                           H264DEC_MAXW);
            }
            if (cbp & (1 << ((by >> 1) * 2 + (bx >> 1))))
                h264_itransform4(
                    store4 + rblk * 16,
                    cur->y + (y0 + by * 4) *
                                 H264DEC_MAXW +
                        x0 + bx * 4,
                    H264DEC_MAXW);
        }
    }
    /* chroma prediction + residual */
    {
        int comp;
        for (comp = 0; comp < 2; comp++) {
            h264_u8 *plane = comp == 0 ? cur->u : cur->v;
            int bx, by;
            h264_pred_plane_mb(d, plane,
                               H264DEC_MAXW / 2,
                               x0 / 2, y0 / 2, 8,
                               chroma_mode, mbx, mby);
            if (((cbp >> 4) & 3) >= 1)
                for (by = 0; by < 2; by++)
                    for (bx = 0; bx < 2; bx++)
                        h264_itransform4(
                            storec + (comp * 4 +
                                      by * 2 + bx) * 16,
                            plane +
                                (y0 / 2 + by * 4) *
                                    (H264DEC_MAXW / 2) +
                                x0 / 2 + bx * 4,
                            H264DEC_MAXW / 2);
        }
    }
#ifdef H264_DEBUG
    if (mbx == 0 && mby == 2)
        fprintf(stderr, "after recon modes11=%d 15=%d\n",
                mi->intra_mode[11], mi->intra_mode[15]);
#endif
    return br->over ? -1 : 0;
}

/* inter MB body; type is the raw mb_type for P/B */
static int h264_decode_inter_mb(struct h264dec *d,
                                struct h264_br *br,
                                int mbx, int mby,
                                int type)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int mb = mby * d->pic_mb_w + mbx;
    struct h264_mbinfo *mi = &cur->mb[mb];
    struct h264_part parts[16];
    int npart = 0;
    int cabac = d->sl.pps->entropy_cabac;
    int is_b = d->sl.type == 1;
    int i, list, cbp, transform8 = 0;
    int ref_per_quad = 0;   /* 8x8 types */
    int quad_ref[2][4];
    int no_ref_syntax = 0;  /* P_8x8ref0 */
    for (i = 0; i < 16; i++) {
        int j;
        parts[i].px = parts[i].py = 0;
        parts[i].pw = parts[i].ph = 0;
        parts[i].quad = -1;
        parts[i].direct = 0;
        for (j = 0; j < 2; j++) {
            parts[i].uses[j] = 0;
            parts[i].refidx[j] = -1;
            parts[i].mv[j][0] = parts[i].mv[j][1] = 0;
        }
    }
    mi->intra = 0;
    mi->skip = 0;
    mi->direct = (is_b && type == 0);
    mi->type = is_b ? H264_MBT_B : H264_MBT_P;
    mi->chroma_mode = 0;
    for (i = 0; i < 16; i++) {
        mi->intra_mode[i] = 2;
        /* clear stale neighbour state from a
           previous picture in this DPB slot;
           ref_idx/mvd contexts read these before
           fill_part runs for this MB */
        mi->part_direct[i] = 0;
        mi->ref[0][i] = mi->ref[1][i] = -1;
        mi->refpic[0][i] = mi->refpic[1][i] = -1;
        mi->mv[0][i][0] = mi->mv[0][i][1] = 0;
        mi->mv[1][i][0] = mi->mv[1][i][1] = 0;
    }
    for (list = 0; list < 2; list++)
        for (i = 0; i < 4; i++)
            quad_ref[list][i] = 0;
    /* build partitions */
    if (!is_b && type <= 2) {
        static const h264_i8 shapes[3][2][4] = {
            {{0,0,4,4},{0,0,0,0}},
            {{0,0,4,2},{0,2,4,2}},
            {{0,0,2,4},{2,0,2,4}},
        };
        int n = type == 0 ? 1 : 2;
        for (i = 0; i < n; i++) {
            struct h264_part *pt = &parts[npart++];
            pt->px = shapes[type][i][0];
            pt->py = shapes[type][i][1];
            pt->pw = shapes[type][i][2];
            pt->ph = shapes[type][i][3];
            pt->uses[0] = 1;
            pt->uses[1] = 0;
            pt->direct = 0;
            pt->quad = -1;
        }
    } else if (is_b && type >= 1 && type <= 21) {
        /* uses encoding: 1=L0 2=L1 3=Bi */
        static const h264_i8 btypes[21][3] = {
            {1,1,0},{2,2,0},{3,3,0},        /* 16x16 */
            {1,1,1},{1,1,2},{2,2,1},{2,2,2},
            {1,2,1},{1,2,2},{2,1,1},{2,1,2},
            {1,3,1},{1,3,2},{2,3,1},{2,3,2},
            {3,1,1},{3,1,2},{3,2,1},{3,2,2},
            {3,3,1},{3,3,2},
        };
        const h264_i8 *bt = btypes[type - 1];
        int n = bt[2] == 0 ? 1 : 2;
        for (i = 0; i < n; i++) {
            struct h264_part *pt = &parts[npart++];
            if (bt[2] == 0) {
                pt->px = pt->py = 0;
                pt->pw = pt->ph = 4;
            } else if (bt[2] == 1) {    /* 16x8 */
                pt->px = 0;
                pt->py = i * 2;
                pt->pw = 4;
                pt->ph = 2;
            } else {                    /* 8x16 */
                pt->px = i * 2;
                pt->py = 0;
                pt->pw = 2;
                pt->ph = 4;
            }
            pt->uses[0] = bt[i] == 1 || bt[i] == 3;
            pt->uses[1] = bt[i] == 2 || bt[i] == 3;
            pt->direct = 0;
            pt->quad = -1;
        }
    } else {
        /* 8x8 types: P_8x8/P_8x8ref0/B_8x8/B_Direct */
        int sub[4];
        ref_per_quad = 1;
        if (!is_b && type == 4)
            no_ref_syntax = 1;
        for (i = 0; i < 4; i++) {
            if (is_b && type == 0)
                sub[i] = 0;         /* direct */
            else if (cabac)
                sub[i] = h264_cabac_sub_mb_type(d);
            else
                sub[i] = h264_ue(br);
        }
        for (i = 0; i < 4; i++) {
            int qx = (i & 1) * 2, qy = (i >> 1) * 2;
            int st = sub[i];
            int uses0 = 1, uses1 = 0, direct = 0;
            int shape = 0;  /* 0 8x8 1 8x4 2 4x8 3 4x4 */
            if (!is_b) {
                if (st > 3)
                    return -1;
                shape = st;
            } else {
                static const h264_i8 bsub[13][3] = {
                    {1,1,0},{1,0,0},{0,1,0},{1,1,0},
                    {1,0,1},{1,0,2},{0,1,1},{0,1,2},
                    {1,1,1},{1,1,2},{1,0,3},{0,1,3},
                    {1,1,3},
                };
                if (st > 12)
                    return -1;
                uses0 = bsub[st][0];
                uses1 = bsub[st][1];
                shape = bsub[st][2];
                direct = st == 0;
            }
            if (direct &&
                !d->sl.sps->direct_8x8_inference) {
                /* 4x4 direct partitions */
                int sx, sy;
                for (sy = 0; sy < 2; sy++)
                    for (sx = 0; sx < 2; sx++) {
                        struct h264_part *pt =
                            &parts[npart++];
                        pt->px = qx + sx;
                        pt->py = qy + sy;
                        pt->pw = pt->ph = 1;
                        pt->uses[0] = pt->uses[1] = 1;
                        pt->direct = 1;
                        pt->quad = i;
                    }
                continue;
            }
            {
                int nsub = shape == 0 ? 1 :
                           shape == 3 ? 4 : 2;
                int s;
                for (s = 0; s < nsub; s++) {
                    struct h264_part *pt =
                        &parts[npart++];
                    if (shape == 0) {
                        pt->px = qx; pt->py = qy;
                        pt->pw = pt->ph = 2;
                    } else if (shape == 1) {
                        pt->px = qx; pt->py = qy + s;
                        pt->pw = 2; pt->ph = 1;
                    } else if (shape == 2) {
                        pt->px = qx + s; pt->py = qy;
                        pt->pw = 1; pt->ph = 2;
                    } else {
                        pt->px = qx + (s & 1);
                        pt->py = qy + (s >> 1);
                        pt->pw = pt->ph = 1;
                    }
                    pt->uses[0] = uses0;
                    pt->uses[1] = uses1;
                    pt->direct = direct;
                    pt->quad = i;
                }
            }
        }
    }
    /* ref_idx syntax */
    for (list = 0; list < 2; list++) {
        if (d->nref[list] <= 1 || no_ref_syntax)
            continue;
        if (ref_per_quad) {
            int q;
            for (q = 0; q < 4; q++) {
                /* only if some partition in quad
                   uses this list non-direct */
                int need = 0;
                for (i = 0; i < npart; i++)
                    if (parts[i].quad == q &&
                        parts[i].uses[list] &&
                        !parts[i].direct)
                        need = 1;
                if (!need)
                    continue;
                if (cabac)
                    quad_ref[list][q] =
                        h264_cabac_ref_idx(
                            d, mbx, mby,
                            (q & 1) * 2, (q >> 1) * 2,
                            list);
                else
                    quad_ref[list][q] = h264_te(
                        br, d->nref[list] - 1);
                if (quad_ref[list][q] >= d->nref[list])
                    return -1;
                /* publish into mbinfo so the next
                   quad's ref_idx context sees this
                   quad as its left/top neighbour */
                {
                    int bx, by;
                    for (by = 0; by < 2; by++)
                        for (bx = 0; bx < 2; bx++) {
                            int blk = ((q >> 1) * 2 + by) * 4 +
                                      (q & 1) * 2 + bx;
                            mi->ref[list][blk] =
                                (h264_i8)quad_ref[list][q];
                            mi->part_direct[blk] = 0;
                        }
                }
            }
        } else {
            for (i = 0; i < npart; i++) {
                if (!parts[i].uses[list] ||
                    parts[i].direct)
                    continue;
                if (cabac)
                    parts[i].refidx[list] =
                        h264_cabac_ref_idx(
                            d, mbx, mby, parts[i].px,
                            parts[i].py, list);
                else
                    parts[i].refidx[list] = h264_te(
                        br, d->nref[list] - 1);
                if (parts[i].refidx[list] >=
                    d->nref[list])
                    return -1;
                {
                    int bx, by;
                    for (by = parts[i].py;
                         by < parts[i].py + parts[i].ph;
                         by++)
                        for (bx = parts[i].px;
                             bx < parts[i].px + parts[i].pw;
                             bx++) {
                            int blk = by * 4 + bx;
                            mi->ref[list][blk] =
                                (h264_i8)parts[i].refidx[list];
                            mi->part_direct[blk] = 0;
                        }
                }
            }
        }
    }
    for (i = 0; i < npart; i++)
        for (list = 0; list < 2; list++) {
            if (!parts[i].uses[list])
                parts[i].refidx[list] = -1;
            else if (ref_per_quad && !parts[i].direct)
                parts[i].refidx[list] =
                    quad_ref[list][parts[i].quad];
            else if (d->nref[list] <= 1 ||
                     no_ref_syntax)
                parts[i].refidx[list] = 0;
        }
    /* direct partitions first (mv pred neighbours
       may include them), then mvd per list */
    for (i = 0; i < npart; i++)
        if (parts[i].direct) {
            h264_direct_part(d, mbx, mby, &parts[i]);
            h264_fill_part(d, mb, &parts[i]);
        }
    for (list = 0; list < 2; list++) {
        for (i = 0; i < npart; i++) {
            struct h264_part *pt = &parts[i];
            int pmvx, pmvy, mvdx, mvdy;
            int refpic;
            if (!pt->uses[list] || pt->direct)
                continue;
            h264_mv_pred(d, mbx, mby, pt->px, pt->py,
                         pt->pw, pt->ph, list,
                         pt->refidx[list],
                         &pmvx, &pmvy);
            if (cabac) {
                mvdx = h264_cabac_mvd(d, mbx, mby,
                                      pt->px, pt->py,
                                      list, 0);
                mvdy = h264_cabac_mvd(d, mbx, mby,
                                      pt->px, pt->py,
                                      list, 1);
            } else {
                mvdx = h264_se(br);
                mvdy = h264_se(br);
            }
            pt->mv[list][0] = pmvx + mvdx;
            pt->mv[list][1] = pmvy + mvdy;
            /* record mvd for CABAC contexts */
            {
                int bx, by;
                for (by = pt->py; by < pt->py + pt->ph;
                     by++)
                    for (bx = pt->px;
                         bx < pt->px + pt->pw; bx++) {
                        d->mvd_cache[mb][list]
                                    [by * 4 + bx][0] =
                            (h264_i16)mvdx;
                        d->mvd_cache[mb][list]
                                    [by * 4 + bx][1] =
                            (h264_i16)mvdy;
                    }
            }
            h264_fill_part(d, mb, pt);
        }
    }
    /* cbp + transform8 + qp_delta */
    cbp = h264_read_cbp(d, br, mbx, mby, 0);
    if (cbp < 0)
        return -1;
    if (d->sl.pps->transform_8x8 &&
        (cbp & 15) != 0) {
        /* no sub-8x8 partitions (direct counts when
           inference on) */
        int ok = 1;
        for (i = 0; i < npart; i++)
            if (parts[i].pw < 2 || parts[i].ph < 2)
                ok = 0;
        if (ok)
            transform8 = h264_read_transform8(
                d, br, mbx, mby);
    }
    if (cbp != 0)
        h264_read_qp_delta(d, br);
    else
        d->last_qp_delta = 0;
    mi->qp = (h264_i8)d->qp;
#ifdef H264_DEBUG
    fprintf(stderr, "inter mb %d,%d type=%d npart=%d "
            "nref=%d/%d cbp=%d qp=%d mv0=%d,%d ref0=%d\n",
            mbx, mby, type, npart, d->nref[0],
            d->nref[1], cbp, d->qp,
            npart ? parts[0].mv[0][0] : 0,
            npart ? parts[0].mv[0][1] : 0,
            npart ? parts[0].refidx[0] : -9);
    for (i = 0; i < npart; i++)
        fprintf(stderr,
                " part %d,%d %dx%d u=%d/%d r=%d/%d "
                "mv=%d,%d/%d,%d dir=%d\n",
                parts[i].px, parts[i].py, parts[i].pw,
                parts[i].ph, parts[i].uses[0],
                parts[i].uses[1], parts[i].refidx[0],
                parts[i].refidx[1], parts[i].mv[0][0],
                parts[i].mv[0][1], parts[i].mv[1][0],
                parts[i].mv[1][1], parts[i].direct);
#endif
    /* motion compensation */
    for (i = 0; i < npart; i++)
        h264_mc_part(d, mbx, mby, &parts[i]);
    if (h264_residual_mb(d, br, mbx, mby, cbp, 0, 0,
                         transform8, 0, 0, 0) < 0)
        return -1;
    return br->over ? -1 : 0;
}
/* P_Skip / B_Skip */
static int h264_decode_skip_mb(struct h264dec *d,
                               int mbx, int mby)
{
    struct h264_frame *cur = &d->frames[d->cur];
    int mb = mby * d->pic_mb_w + mbx;
    struct h264_mbinfo *mi = &cur->mb[mb];
    int i;
    mi->intra = 0;
    mi->skip = 1;
    mi->direct = d->sl.type == 1;
    mi->type = d->sl.type == 1 ? H264_MBT_B
                               : H264_MBT_P;
    mi->cbp = 0;
    mi->transform8 = 0;
    mi->qp = (h264_i8)d->qp;
    mi->chroma_mode = 0;
    mi->nz_dc[0] = mi->nz_dc[1] = mi->nz_dc[2] = 0;
    for (i = 0; i < 24; i++)
        mi->nz[i] = 0;
    for (i = 0; i < 16; i++)
        mi->intra_mode[i] = 2;
    d->last_qp_delta = 0;
    if (d->sl.type == 0) {
        struct h264_part pt;
        int blk;
        struct h264_mbinfo *a =
            h264_nb_blk(d, mbx, mby, -1, 0, &blk);
        struct h264_mbinfo *b =
            h264_nb_blk(d, mbx, mby, 0, -1, &blk);
        pt.px = pt.py = 0;
        pt.pw = pt.ph = 4;
        pt.uses[0] = 1;
        pt.uses[1] = 0;
        pt.refidx[0] = 0;
        pt.refidx[1] = -1;
        pt.direct = 0;
        pt.quad = -1;
        if (!a || !b ||
            (!a->intra && a->ref[0][3] == 0 &&
             a->mv[0][3][0] == 0 && a->mv[0][3][1] == 0) ||
            (!b->intra && b->ref[0][12] == 0 &&
             b->mv[0][12][0] == 0 &&
             b->mv[0][12][1] == 0)) {
            pt.mv[0][0] = pt.mv[0][1] = 0;
        } else {
            h264_mv_pred(d, mbx, mby, 0, 0, 4, 4, 0,
                         0, &pt.mv[0][0],
                         &pt.mv[0][1]);
        }
        h264_fill_part(d, mb, &pt);
        h264_mc_part(d, mbx, mby, &pt);
    } else {
        /* B_Skip = direct 16x16 */
        int q;
        if (d->sl.sps->direct_8x8_inference) {
            for (q = 0; q < 4; q++) {
                struct h264_part pt;
                pt.px = (q & 1) * 2;
                pt.py = (q >> 1) * 2;
                pt.pw = pt.ph = 2;
                pt.quad = q;
                h264_direct_part(d, mbx, mby, &pt);
                h264_fill_part(d, mb, &pt);
                h264_mc_part(d, mbx, mby, &pt);
            }
        } else {
            int bx, by;
            for (by = 0; by < 4; by++)
                for (bx = 0; bx < 4; bx++) {
                    struct h264_part pt;
                    pt.px = bx;
                    pt.py = by;
                    pt.pw = pt.ph = 1;
                    pt.quad = (by >> 1) * 2 + (bx >> 1);
                    h264_direct_part(d, mbx, mby, &pt);
                    h264_fill_part(d, mb, &pt);
                    h264_mc_part(d, mbx, mby, &pt);
                }
        }
    }
    return 0;
}

/* ---------- deblocking filter (spec 8.7) ---------- */
static void h264_filter_edge(h264_u8 *pix, int xstride,
                             int ystride, int nsamples,
                             int alpha, int beta,
                             const int tc0[4], int chroma,
                             int intra_edge)
{
    int i, d;
    if (alpha == 0 || beta == 0)
        return;
    for (i = 0; i < 4; i++) {
        int seg = nsamples / 4;
        if (!intra_edge && tc0[i] < 0)
            continue;
        for (d = 0; d < seg; d++) {
            h264_u8 *p = pix + (i * seg + d) * ystride;
            int p0 = p[-1 * xstride];
            int p1 = p[-2 * xstride];
            int q0 = p[0];
            int q1 = p[1 * xstride];
            if (h264_abs(p0 - q0) >= alpha ||
                h264_abs(p1 - p0) >= beta ||
                h264_abs(q1 - q0) >= beta)
                continue;
            if (intra_edge) {
                if (chroma) {
                    p[-1 * xstride] = (h264_u8)
                        ((2 * p1 + p0 + q1 + 2) >> 2);
                    p[0] = (h264_u8)
                        ((2 * q1 + q0 + p1 + 2) >> 2);
                } else if (h264_abs(p0 - q0) <
                           ((alpha >> 2) + 2)) {
                    int p2 = p[-3 * xstride];
                    int q2 = p[2 * xstride];
                    if (h264_abs(p2 - p0) < beta) {
                        int p3 = p[-4 * xstride];
                        p[-1 * xstride] = (h264_u8)
                            ((p2 + 2 * p1 + 2 * p0 +
                              2 * q0 + q1 + 4) >> 3);
                        p[-2 * xstride] = (h264_u8)
                            ((p2 + p1 + p0 + q0 + 2) >> 2);
                        p[-3 * xstride] = (h264_u8)
                            ((2 * p3 + 3 * p2 + p1 + p0 +
                              q0 + 4) >> 3);
                    } else {
                        p[-1 * xstride] = (h264_u8)
                            ((2 * p1 + p0 + q1 + 2) >> 2);
                    }
                    if (h264_abs(q2 - q0) < beta) {
                        int q3 = p[3 * xstride];
                        p[0] = (h264_u8)
                            ((p1 + 2 * p0 + 2 * q0 +
                              2 * q1 + q2 + 4) >> 3);
                        p[1 * xstride] = (h264_u8)
                            ((p0 + q0 + q1 + q2 + 2) >> 2);
                        p[2 * xstride] = (h264_u8)
                            ((2 * q3 + 3 * q2 + q1 + q0 +
                              p0 + 4) >> 3);
                    } else {
                        p[0] = (h264_u8)
                            ((2 * q1 + q0 + p1 + 2) >> 2);
                    }
                } else {
                    p[-1 * xstride] = (h264_u8)
                        ((2 * p1 + p0 + q1 + 2) >> 2);
                    p[0] = (h264_u8)
                        ((2 * q1 + q0 + p1 + 2) >> 2);
                }
            } else if (chroma) {
                int tc = tc0[i];
                int delta = h264_clip3(
                    -tc, tc,
                    ((q0 - p0) * 4 + (p1 - q1) + 4) >> 3);
                p[-1 * xstride] =
                    (h264_u8)h264_clip8(p0 + delta);
                p[0] = (h264_u8)h264_clip8(q0 - delta);
            } else {
                int tc = tc0[i];
                int p2 = p[-3 * xstride];
                int q2 = p[2 * xstride];
                int delta;
                if (h264_abs(p2 - p0) < beta) {
                    if (tc)
                        p[-2 * xstride] = (h264_u8)
                            (p1 + h264_clip3(
                                -tc, tc,
                                ((p2 + ((p0 + q0 + 1) >>
                                        1)) >> 1) - p1));
                    tc++;
                }
                if (h264_abs(q2 - q0) < beta) {
                    if (tc0[i])
                        p[1 * xstride] = (h264_u8)
                            (q1 + h264_clip3(
                                -tc0[i], tc0[i],
                                ((q2 + ((p0 + q0 + 1) >>
                                        1)) >> 1) - q1));
                    tc++;
                }
                delta = h264_clip3(
                    -tc, tc,
                    ((q0 - p0) * 4 + (p1 - q1) + 4) >> 3);
                p[-1 * xstride] =
                    (h264_u8)h264_clip8(p0 + delta);
                p[0] = (h264_u8)h264_clip8(q0 - delta);
            }
        }
    }
}
/* bS for one segment between blocks p and q
   (mbinfo + raster blk each); edge0 = MB boundary */
static int h264_bs(struct h264dec *d,
                   struct h264_mbinfo *pm, int pblk,
                   struct h264_mbinfo *qm, int qblk,
                   int edge0, int vert)
{
    int list;
    if (pm->intra || qm->intra)
        return edge0 ? 4 : 3;
    if (pm->nz[pblk] > 0 || qm->nz[qblk] > 0)
        return 2;
    /* reference / MV difference (spec 8.7.2.1):
       different ref pics or MV diff >= 4 (1 pel)
       in either component, considering both lists
       and the swapped-list equivalence for B */
    {
        int diff = 0;
        for (list = 0; list < 2; list++) {
            int pr = pm->refpic[list][pblk];
            int qr = qm->refpic[list][qblk];
            if (pr != qr)
                diff = 1;
            else if (pr >= 0 &&
                     (h264_abs(pm->mv[list][pblk][0] -
                               qm->mv[list][qblk][0]) >= 4 ||
                      h264_abs(pm->mv[list][pblk][1] -
                               qm->mv[list][qblk][1]) >= 4))
                diff = 1;
        }
        if (diff && d->sl.type == 1) {
            /* swapped lists may still be identical */
            int same = 1;
            for (list = 0; list < 2; list++) {
                int pr = pm->refpic[list][pblk];
                int qr = qm->refpic[1 - list][qblk];
                if (pr != qr)
                    same = 0;
                else if (pr >= 0 &&
                         (h264_abs(pm->mv[list][pblk][0] -
                                   qm->mv[1 - list]
                                         [qblk][0]) >= 4 ||
                          h264_abs(pm->mv[list][pblk][1] -
                                   qm->mv[1 - list]
                                         [qblk][1]) >= 4))
                    same = 0;
            }
            if (same)
                diff = 0;
        }
        (void)vert;
        return diff ? 1 : 0;
    }
}
static void h264_deblock(struct h264dec *d)
{
#ifdef H264_NODEBLOCK
    (void)d;
    return;
#endif
    struct h264_frame *cur = &d->frames[d->cur];
    int mbx, mby, dir, edge, seg, comp;
    for (mby = 0; mby < d->pic_mb_h; mby++)
        for (mbx = 0; mbx < d->pic_mb_w; mbx++) {
            int mb = mby * d->pic_mb_w + mbx;
            struct h264_mbinfo *mi = &cur->mb[mb];
            int sid = d->slice_of_mb[mb];
            int idc = d->slice_deblock[sid][0];
            int alpha_off = d->slice_deblock[sid][1];
            int beta_off = d->slice_deblock[sid][2];
            if (idc == 1)
                continue;
            for (dir = 0; dir < 2; dir++) {
                for (edge = 0; edge < 4; edge++) {
                    struct h264_mbinfo *nm = mi;
                    int bs[4], tc0[4];
                    int qp_avg, index_a, alpha, beta;
                    int intra_edge;
                    if (mi->transform8 && (edge & 1))
                        continue;
                    if (edge == 0) {
                        int nmbx = dir == 0 ? mbx - 1 : mbx;
                        int nmby = dir == 0 ? mby : mby - 1;
                        int nmb;
                        if (nmbx < 0 || nmby < 0)
                            continue;
                        nmb = nmby * d->pic_mb_w + nmbx;
                        if (idc == 2 &&
                            d->slice_of_mb[nmb] != sid)
                            continue;
                        nm = &cur->mb[nmb];
                    }
                    for (seg = 0; seg < 4; seg++) {
                        struct h264_mbinfo *pm, *qm;
                        int pblk, qblk;
                        if (dir == 0) {
                            qm = mi;
                            qblk = seg * 4 + edge;
                            if (edge == 0) {
                                pm = nm;
                                pblk = seg * 4 + 3;
                            } else {
                                pm = mi;
                                pblk = seg * 4 + edge - 1;
                            }
                        } else {
                            qm = mi;
                            qblk = edge * 4 + seg;
                            if (edge == 0) {
                                pm = nm;
                                pblk = 12 + seg;
                            } else {
                                pm = mi;
                                pblk = (edge - 1) * 4 + seg;
                            }
                        }
                        bs[seg] = h264_bs(d, pm, pblk,
                                          qm, qblk,
                                          edge == 0,
                                          dir == 0);
                    }
                    if (!bs[0] && !bs[1] && !bs[2] &&
                        !bs[3])
                        continue;
                    qp_avg = edge == 0
                        ? (mi->qp + nm->qp + 1) >> 1
                        : mi->qp;
                    index_a = qp_avg + 52 + alpha_off;
                    alpha = h264_deblock_alpha[index_a];
                    beta = h264_deblock_beta
                        [qp_avg + 52 + beta_off];
                    intra_edge = bs[0] == 4;
                    for (seg = 0; seg < 4; seg++)
                        tc0[seg] = bs[seg] < 4
                            ? h264_deblock_tc0[index_a]
                                              [bs[seg]]
                            : -1;
                    if (dir == 0) {
                        h264_filter_edge(
                            cur->y + mby * 16 *
                                         H264DEC_MAXW +
                                mbx * 16 + edge * 4,
                            1, H264DEC_MAXW, 16,
                            alpha, beta, tc0, 0,
                            intra_edge);
                    } else {
                        h264_filter_edge(
                            cur->y + (mby * 16 +
                                      edge * 4) *
                                         H264DEC_MAXW +
                                mbx * 16,
                            H264DEC_MAXW, 1, 16,
                            alpha, beta, tc0, 0,
                            intra_edge);
                    }
                    if (edge & 1)
                        continue;
                    /* chroma edges at half position */
                    for (comp = 0; comp < 2; comp++) {
                        h264_u8 *plane = comp == 0
                            ? cur->u : cur->v;
                        int off = d->sl.pps
                            ->chroma_qp_offset[comp];
                        int qpc = h264_chroma_qp
                            [h264_clip3(0, 51,
                                        mi->qp + off)];
                        int qpc_avg = qpc;
                        int cindex, calpha, cbeta;
                        int ctc0[4];
                        if (edge == 0) {
                            int qpc_n = h264_chroma_qp
                                [h264_clip3(
                                    0, 51, nm->qp + off)];
                            qpc_avg =
                                (qpc + qpc_n + 1) >> 1;
                        }
                        cindex = qpc_avg + 52 + alpha_off;
                        calpha =
                            h264_deblock_alpha[cindex];
                        cbeta = h264_deblock_beta
                            [qpc_avg + 52 + beta_off];
                        for (seg = 0; seg < 4; seg++)
                            ctc0[seg] = bs[seg] < 4
                                ? h264_deblock_tc0[cindex]
                                                  [bs[seg]] +
                                      1
                                : -1;
                        if (dir == 0) {
                            h264_filter_edge(
                                plane + mby * 8 *
                                            (H264DEC_MAXW /
                                             2) +
                                    mbx * 8 + edge * 2,
                                1, H264DEC_MAXW / 2, 8,
                                calpha, cbeta, ctc0, 1,
                                intra_edge);
                        } else {
                            h264_filter_edge(
                                plane + (mby * 8 +
                                         edge * 2) *
                                            (H264DEC_MAXW /
                                             2) +
                                    mbx * 8,
                                H264DEC_MAXW / 2, 1, 8,
                                calpha, cbeta, ctc0, 1,
                                intra_edge);
                        }
                    }
                }
            }
        }
}

/* ---------- slice / picture decode ---------- */
static int h264_decode_slice(struct h264dec *d,
                             struct h264_br *br)
{
    int total = d->pic_mb_w * d->pic_mb_h;
    int mb = d->sl.first_mb;
    int cabac = d->sl.pps->entropy_cabac;
    int skip_run = 0;
    if (mb < 0 || mb >= total)
        return -1;
    if (h264_build_ref_lists(d, &d->sl) < 0)
        return -1;
    d->qp = d->sl.slice_qp;
    d->last_qp_delta = 0;
    if (cabac) {
        int bytepos = (int)(br->p - d->rbsp);
        const signed char (*init)[2] =
            d->sl.type == 2
                ? h264_cabac_init_i
                : h264_cabac_init_pb[d->sl.cabac_init_idc];
        h264_cabac_init(&d->cabac, d->rbsp + bytepos,
                        (int)(br->end - d->rbsp) - bytepos,
                        init, d->sl.slice_qp);
    }
    if (d->slice_counter < 64) {
        d->slice_deblock[d->slice_counter][0] =
            (h264_i8)d->sl.deblock_disable;
        d->slice_deblock[d->slice_counter][1] =
            (h264_i8)d->sl.deblock_alpha_off;
        d->slice_deblock[d->slice_counter][2] =
            (h264_i8)d->sl.deblock_beta_off;
    }
    while (mb < total) {
        int mbx = mb % d->pic_mb_w;
        int mby = mb / d->pic_mb_w;
        int type;
        if (d->slice_of_mb[mb] >= 0 &&
            d->slice_of_mb[mb] != d->slice_counter)
            break;          /* next slice's MB */
        d->slice_of_mb[mb] = (h264_i16)d->slice_counter;
        /* skip handling */
        if (d->sl.type != 2) {
            if (cabac) {
                if (h264_cabac_skip(d, mbx, mby)) {
                    if (h264_decode_skip_mb(d, mbx,
                                            mby) < 0)
                        return -1;
                    mb++;
                    d->pic_complete_mb++;
                    if (mb < total &&
                        h264_cabac_terminate(&d->cabac))
                        break;
                    continue;
                }
            } else if (skip_run >= 0) {
                /* mb_skip_run precedes each coded MB
                   (spec 7.3.4): read a run, emit that
                   many skip MBs, then decode one coded
                   MB.  skip_run == -1 marks the coded
                   MB position. */
                if (skip_run == 0) {
                    skip_run = h264_ue(br);
                    if (skip_run < 0 ||
                        skip_run > total - mb)
                        return -1;
                    if (skip_run == 0) {
                        skip_run = -1;
                    } else {
                        skip_run--;
                        if (h264_decode_skip_mb(
                                d, mbx, mby) < 0)
                            return -1;
                        mb++;
                        d->pic_complete_mb++;
                        if (skip_run == 0)
                            skip_run = -1;
                        continue;
                    }
                } else {
                    skip_run--;
                    if (h264_decode_skip_mb(d, mbx,
                                            mby) < 0)
                        return -1;
                    mb++;
                    d->pic_complete_mb++;
                    if (skip_run == 0)
                        skip_run = -1;
                    continue;
                }
            }
        }
        if (cabac)
            type = h264_cabac_mb_type(d, mbx, mby);
        else
            type = h264_ue(br);
#ifdef H264_DEBUG
        fprintf(stderr, "mb %d,%d type=%d over=%d "
                "byte=%ld bits=%d end=%ld\n",
                mbx, mby, type, br->over,
                (long)(br->p - d->rbsp), br->bits,
                (long)(br->end - d->rbsp));
#endif
        if (d->sl.type == 2) {
            if (type > 25)
                return -1;
            if (h264_decode_intra_mb(d, br, mbx, mby,
                                     type) < 0)
                return -1;
        } else if (d->sl.type == 0) {
            if (type >= 5) {
                if (type - 5 > 25)
                    return -1;
                if (h264_decode_intra_mb(
                        d, br, mbx, mby, type - 5) < 0)
                    return -1;
            } else {
                if (h264_decode_inter_mb(d, br, mbx,
                                         mby, type) < 0)
                    return -1;
            }
        } else {
            if (type >= 23) {
                if (type - 23 > 25)
                    return -1;
                if (h264_decode_intra_mb(
                        d, br, mbx, mby, type - 23) < 0)
                    return -1;
            } else {
                if (h264_decode_inter_mb(d, br, mbx,
                                         mby, type) < 0)
                    return -1;
            }
        }
        mb++;
        d->pic_complete_mb++;
        skip_run = 0;
        if (br->over)
            return -1;
        if (cabac && mb < total &&
            h264_cabac_terminate(&d->cabac))
            break;
        if (!cabac && !h264_more_rbsp_data(br))
            break;
    }
    return 0;
}
/* finish the current picture: deblock, mark, queue */
static int h264_finish_picture(struct h264dec *d)
{
    struct h264_frame *cur = &d->frames[d->cur];
    if (!d->pic_started)
        return 0;
    d->pic_started = 0;
    h264_deblock(d);
    if (h264_mark_picture(d, &d->pic_slice,
                          d->pic_ref_idc) < 0)
        return -1;
    if (d->pic_ref_idc != 0)
        d->have_ref = 1;
    h264_output_queue(d, d->cur);
    d->cur = -1;
    (void)cur;
    return 0;
}
static int h264_start_picture(struct h264dec *d,
                              const struct h264_slice *sl,
                              int nal_ref_idc, int pts_ms)
{
    int slot, i;
    int max_fn = 1 << sl->sps->log2_max_frame_num;
    if (d->pic_started) {
        if (h264_finish_picture(d) < 0)
            return -1;
    }
    /* gaps in frame_num: insert non-existing
       reference pictures (copies of the previous
       reference) when allowed */
    if (!sl->idr && d->have_ref &&
        sl->sps->gaps_allowed) {
        int expected = (d->prev_ref_frame_num + 1) %
                       max_fn;
        int guard = 0;
        while (expected != sl->frame_num &&
               guard++ < 32) {
            int gs = h264_dpb_alloc(d);
            struct h264_frame *gf;
            int src = -1;
            for (i = 0; i <= H264_DPB; i++)
                if (d->frames[i].used &&
                    d->frames[i].ref == 1)
                    src = i;
            if (gs < 0 || src < 0)
                break;
            gf = &d->frames[gs];
            *gf = d->frames[src];
            gf->used = 1;
            gf->ref = 1;
            gf->frame_num = expected;
            gf->frame_num_wrap =
                d->frames[src].frame_num_wrap + 1;
            gf->poc = d->frames[src].poc + 2;
            gf->output_needed = 0;
            d->prev_ref_frame_num = expected;
            expected = (expected + 1) % max_fn;
        }
    }
    slot = h264_dpb_alloc(d);
    if (slot < 0) {
        /* force-release oldest output */
        if (d->out_n > 0) {
            int s0 = d->out_queue[0];
            d->frames[s0].output_needed = 0;
            for (i = 1; i < d->out_n; i++)
                d->out_queue[i - 1] = d->out_queue[i];
            d->out_n--;
            h264_dpb_gc(d);
            slot = h264_dpb_alloc(d);
        }
        if (slot < 0)
            return -1;
    }
    d->cur = slot;
    {
        struct h264_frame *f = &d->frames[slot];
        f->used = 1;
        f->ref = 0;
        f->long_term_idx = -1;
        f->frame_num = sl->frame_num;
        /* frame_num_wrap: absolute value */
        if (sl->idr) {
            f->frame_num_wrap = sl->frame_num;
            d->prev_frame_num_offset = 0;
        } else if (d->prev_ref_frame_num >
                   sl->frame_num &&
                   nal_ref_idc != 0) {
            f->frame_num_wrap =
                d->prev_frame_num_offset + max_fn +
                sl->frame_num;
        } else {
            f->frame_num_wrap =
                d->prev_frame_num_offset +
                sl->frame_num;
            if (nal_ref_idc == 0 &&
                d->prev_ref_frame_num > sl->frame_num)
                f->frame_num_wrap += max_fn;
        }
        f->poc = h264_compute_poc(d, sl, nal_ref_idc);
        /* an IDR after the first starts a new POC
           epoch for output ordering */
        if (sl->idr && d->have_base)
            d->poc_epoch++;
        f->poc_epoch = d->poc_epoch;
        if (nal_ref_idc != 0 &&
            sl->sps->poc_type == 0) {
            /* keep frame_num history for wrap */
            if (!sl->idr &&
                d->prev_ref_frame_num > sl->frame_num)
                d->prev_frame_num_offset += max_fn;
            d->prev_ref_frame_num = sl->frame_num;
        }
        f->pts_ms = pts_ms;
        f->output_needed = 0;
        f->mb_w = sl->sps->mb_w;
        f->mb_h = sl->sps->mb_h;
        f->is_idr = sl->idr;
        f->nal_ref_idc = nal_ref_idc;
    }
    d->pic_started = 1;
    d->pic_frame_num = sl->frame_num;
    d->pic_poc = d->frames[slot].poc;
    d->pic_idr = sl->idr;
    d->pic_ref_idc = nal_ref_idc;
    d->pic_pts_ms = pts_ms;
    d->pic_sps = sl->pps->sps_id;
    d->pic_pps = sl->pps_id;
    d->pic_mb_w = sl->sps->mb_w;
    d->pic_mb_h = sl->sps->mb_h;
    d->pic_complete_mb = 0;
    d->pic_slice_type = sl->type;
    d->pic_slice = *sl;
    d->slice_counter = 0;
    for (i = 0; i < H264_MAXMB; i++) {
        d->slice_of_mb[i] = -1;
        /* stale mbinfo from a previous picture in
           this DPB slot must not leak into CABAC
           neighbour contexts: mark every MB skip
           until decoded in this picture */
        d->frames[slot].mb[i].skip = 1;
        d->frames[slot].mb[i].intra = 0;
        d->frames[slot].mb[i].direct = 0;
        d->frames[slot].mb[i].cbp = 0;
        d->frames[slot].mb[i].transform8 = 0;
    }
    for (i = 0; i < (int)sizeof(d->mvd_cache); i++)
        ((h264_u8 *)d->mvd_cache)[i] = 0;
    if (sl->sps->vui_reorder >= 0)
        d->reorder = sl->sps->vui_reorder;
    if (sl->idr) {
        d->base_poc = d->pic_poc;
        d->have_base = 1;
        d->need_key = 0;
    }
    return 0;
}

/* ---------- public API ---------- */
/* parse one NAL unit (without start code / length
   prefix).  Returns 0 ok, negative on error/refusal.
   pts_ms applies to slice NALs of a new picture. */
static int h264dec_nal(struct h264dec *d,
                       const h264_u8 *nal, int len,
                       int pts_ms)
{
    int nal_type, nal_ref_idc, rbsp_len;
    if (len < 1)
        return -1;
    if (nal[0] & 0x80)
        return -1;          /* forbidden_zero_bit */
    nal_ref_idc = (nal[0] >> 5) & 3;
    nal_type = nal[0] & 31;
    if (nal_type == 9 || nal_type == 12 ||
        nal_type == 6 || nal_type == 10 ||
        nal_type == 11)
        return 0;           /* AUD/filler/SEI/end */
    rbsp_len = h264_unescape(d, nal + 1, len - 1);
    if (rbsp_len < 0)
        return -4;
    if (nal_type == 7) {
        struct h264_br b;
        int id;
        h264_br_init(&b, d->rbsp, rbsp_len);
        h264_br_bits(&b, 24);
        id = h264_br_ue(&b);
        if (id >= 32)
            return -1;
        return h264_parse_sps(d->rbsp, rbsp_len,
                              &d->sps[id]);
    }
    if (nal_type == 8) {
        struct h264_br b;
        int id, sps_id;
        h264_br_init(&b, d->rbsp, rbsp_len);
        id = h264_br_ue(&b);
        sps_id = h264_br_ue(&b);
        if (id >= 64 || sps_id >= 32 ||
            !d->sps[sps_id].valid)
            return -1;
        return h264_parse_pps(d->rbsp, rbsp_len,
                              &d->pps[id],
                              &d->sps[sps_id]);
    }
    if (nal_type == 1 || nal_type == 5) {
        struct h264_slice sl;
        struct h264_br br;
        int is_new_pic;
        int rc = h264_parse_slice_header(
            d, d->rbsp, rbsp_len, nal_type,
            nal_ref_idc, &sl, &br);
        if (rc < 0)
            return rc;
        is_new_pic = !d->pic_started ||
                     sl.frame_num != d->pic_frame_num ||
                     sl.idr != d->pic_idr ||
                     sl.pps_id != d->pic_pps ||
                     sl.first_mb == 0;
        if (is_new_pic) {
            if (d->need_key && !sl.idr) {
                /* open-GOP leading pictures after a
                   seek: silently skip until IDR */
                return 0;
            }
            if (h264_start_picture(d, &sl,
                                   nal_ref_idc,
                                   pts_ms) < 0)
                return -1;
        } else {
            d->slice_counter++;
            if (d->slice_counter >= 64)
                return -2;
        }
        d->sl = sl;
        rc = h264_decode_slice(d, &br);
        if (rc < 0) {
            /* drop the broken picture, need key */
            d->frames[d->cur].used = 0;
            d->frames[d->cur].ref = 0;
            d->cur = -1;
            d->pic_started = 0;
            d->need_key = 1;
            return rc;
        }
        return 0;
    }
    if (nal_type == 2 || nal_type == 3 ||
        nal_type == 4)
        return -2;          /* data partitioning */
    return 0;               /* unknown: skip */
}
/* avcC extradata: SPS/PPS + length size.
   Returns length_size (1/2/4) or negative. */
static int h264dec_extradata(struct h264dec *d,
                             const h264_u8 *data, int len)
{
    int pos, n, i, length_size;
    if (len < 7 || data[0] != 1)
        return -1;
    length_size = (data[4] & 3) + 1;
    n = data[5] & 31;
    pos = 6;
    for (i = 0; i < n; i++) {
        int sl;
        if (pos + 2 > len)
            return -1;
        sl = (data[pos] << 8) | data[pos + 1];
        pos += 2;
        if (pos + sl > len)
            return -1;
        if (h264dec_nal(d, data + pos, sl, 0) < 0)
            return -1;
        pos += sl;
    }
    if (pos >= len)
        return -1;
    n = data[pos++];
    for (i = 0; i < n; i++) {
        int sl;
        if (pos + 2 > len)
            return -1;
        sl = (data[pos] << 8) | data[pos + 1];
        pos += 2;
        if (pos + sl > len)
            return -1;
        if (h264dec_nal(d, data + pos, sl, 0) < 0)
            return -1;
        pos += sl;
    }
    return length_size;
}
static void h264_yuv565(const struct h264_frame *f,
                        int w, int h,
                        h264_u16 *rgb, int stride_px)
{
    /* BT.601 limited range, same coefficients as
       the VP8 path (vp8dec.h v8_yuv565) */
    int x, y;
    for (y = 0; y < h; y++) {
        h264_u16 *row = rgb + y * stride_px;
        const h264_u8 *yrow = f->y + y * H264DEC_MAXW;
        const h264_u8 *urow =
            f->u + (y / 2) * (H264DEC_MAXW / 2);
        const h264_u8 *vrow =
            f->v + (y / 2) * (H264DEC_MAXW / 2);
        for (x = 0; x < w; x++) {
            int yy = (yrow[x] - 16) * 19077;
            int uu = urow[x / 2] - 128;
            int vv = vrow[x / 2] - 128;
            int r = (yy + 26149 * vv) >> 14;
            int g = (yy - 6419 * uu - 13320 * vv) >> 14;
            int b = (yy + 33050 * uu) >> 14;
            r = h264_clip8(r);
            g = h264_clip8(g);
            b = h264_clip8(b);
            row[x] = (h264_u16)(((r >> 3) << 11) |
                                ((g >> 2) << 5) |
                                (b >> 3));
        }
    }
}
/* pop one output picture if the reorder queue is
   deep enough (or flush).  Returns 1 if a picture
   was output into rgb (when rgb non-NULL) and sets
   last_out_slot/poc, *out_pts, *out_w/h. */
static int h264dec_output(struct h264dec *d,
                          h264_u16 *rgb, int stride_px,
                          int *out_pts, int *out_w,
                          int *out_h, int flush)
{
    int slot;
    const struct h264_sps *sps;
    int w, h;
    if (d->out_n == 0)
        return 0;
    if (!flush && d->out_n <= d->reorder)
        return 0;
    slot = d->out_queue[0];
    {
        int i;
        for (i = 1; i < d->out_n; i++)
            d->out_queue[i - 1] = d->out_queue[i];
        d->out_n--;
    }
    d->frames[slot].output_needed = 0;
    d->last_out_slot = slot;
    d->last_out_poc = d->frames[slot].poc;
    if (out_pts)
        *out_pts = d->frames[slot].pts_ms;
    sps = 0;
    {
        int i;
        for (i = 0; i < 32; i++)
            if (d->sps[i].valid &&
                d->sps[i].mb_w ==
                    d->frames[slot].mb_w &&
                d->sps[i].mb_h == d->frames[slot].mb_h)
                sps = &d->sps[i];
    }
    w = d->frames[slot].mb_w * 16;
    h = d->frames[slot].mb_h * 16;
    if (sps) {
        w -= (sps->crop_l + sps->crop_r) * 2;
        h -= (sps->crop_t + sps->crop_b) * 2;
    }
    if (w < 2)
        w = 2;
    if (h < 2)
        h = 2;
    d->out_w = w;
    d->out_h = h;
    if (out_w)
        *out_w = w;
    if (out_h)
        *out_h = h;
    if (rgb)
        h264_yuv565(&d->frames[slot], w, h, rgb,
                    stride_px);
    h264_dpb_gc(d);
    return 1;
}
/* decode one sample (MP4 length-prefixed NALs when
   length_size > 0, Annex B when 0).  After feeding,
   call h264dec_output to collect pictures.
   len == 0 finishes the current picture (flush
   step 1).  Returns 0 or negative. */
static int h264dec_decode(struct h264dec *d,
                          const h264_u8 *data, int len,
                          int length_size, int pts_ms)
{
    int pos = 0;
    if (len == 0) {
        if (d->pic_started)
            return h264_finish_picture(d);
        return 0;
    }
    if (length_size > 0) {
        while (pos + length_size <= len) {
            int nlen = 0, i;
            for (i = 0; i < length_size; i++)
                nlen = (nlen << 8) | data[pos + i];
            pos += length_size;
            if (nlen <= 0 || pos + nlen > len)
                return -1;
            {
                int rc = h264dec_nal(d, data + pos,
                                     nlen, pts_ms);
                if (rc < 0)
                    return rc;
            }
            pos += nlen;
        }
        return 0;
    }
    /* Annex B */
    while (pos < len) {
        int start, end, i;
        /* find start code */
        start = -1;
        for (i = pos; i + 2 < len; i++) {
            if (data[i] == 0 && data[i + 1] == 0 &&
                data[i + 2] == 1) {
                start = i + 3;
                break;
            }
        }
        if (start < 0)
            break;
        end = len;
        for (i = start; i + 2 < len; i++) {
            if (data[i] == 0 && data[i + 1] == 0 &&
                data[i + 2] == 1) {
                end = i;
                if (end > start && data[end - 1] == 0)
                    end--;
                break;
            }
        }
        if (end > start) {
            int rc = h264dec_nal(d, data + start,
                                 end - start, pts_ms);
            if (rc < 0)
                return rc;
        }
        pos = end;
    }
    return 0;
}

#endif /* H264DEC_H */
