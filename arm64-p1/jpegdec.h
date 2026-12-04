/* jpegdec.h - baseline DCT JPEG decoder (ISO/IEC 10918-1,
   JFIF), written from the specification for JPEG-S1: the
   guest browser's second image format (WEB-S2 did PNG).
 *
 * Coverage: SOF0/SOF1 (baseline / extended sequential,
   Huffman) and SOF2 progressive (PJPEG-S1: multi-scan
   spectral selection + successive approximation, DC first
   and refinement, AC first and refinement with EOB runs,
   restart markers across scans) at 8-bit precision;
   1-component grayscale and 3-component YCbCr;
   per-component sampling H,V in {1,2}, which covers
   4:4:4, 4:2:2, 4:2:0 (and 2x1/1x2 mixes); DRI restart
   markers; 8- and 16-bit quant tables.
 * Honest rejections (error, caller shows the placeholder):
 * every other SOF process, arithmetic coding (DAC),
 * 12-bit precision, 4-component images, sampling factors
 * above 2. EXIF orientation is not
 * applied (the rotation tag is ignored, as in pngdec's
 * tRNS stance). Chroma upsampling is the separable
 * (3,1)/4 triangle filter - bilinear at the JFIF chroma
 * siting, the same reconstruction libjpeg's "fancy"
 * upsampling performs. Colour conversion uses libjpeg's
 * fixed-point JFIF coefficients. The IDCT is a separable
 * 16-bit-fixed-point cosine transform (64-bit accumulate);
 * it is not bit-identical to libjpeg's islow, so the host
 * test (tools/jpeg_test.c) grades it statistically:
 * per-channel mean absolute error <= 2 and max <= 12
 * against Pillow/libjpeg over the sample set.
 *
 * Size discipline mirrors pngdec.h: images over
 * JPEGDEC_MAX_W x JPEGDEC_MAX_H are rejected; every
 * failure is an error code, never a crash or OOM.
 *
 * Integer arithmetic only. The includer must typedef
 * u8/u16/u32 before including this header, and include
 * it exactly once. The same file is compiled by the
 * host-side test (tools/jpeg_test.c) so the guest runs
 * bit-identical code to the one validated on the host. */

/* ---------------- errors ---------------- */
#define JPEGDEC_OK            0
#define JPEGDEC_E_SIGNATURE   1 /* not a JPEG (no SOI) */
#define JPEGDEC_E_TRUNC       2 /* input ends early */
#define JPEGDEC_E_FORMAT      3 /* bad marker structure */
#define JPEGDEC_E_UNSUP       4 /* progressive/arith/other */
#define JPEGDEC_E_TOOBIG      5 /* dimensions over cap */
#define JPEGDEC_E_HUFF        6 /* Huffman decode failure */
#define JPEGDEC_E_NOSCAN      7 /* no SOS segment found */
#define JPEGDEC_E_DECODE      8 /* entropy data invalid */
#define JPEGDEC_E_CAP         9 /* caller pixel capacity */

#define JPEGDEC_MAX_W 1024
#define JPEGDEC_MAX_H 1024

typedef struct {
    int w, h;       /* image dimensions */
    int ncomp;      /* 1 (gray) or 3 (YCbCr) */
    int hsamp;      /* component 0 sampling factors */
    int vsamp;
    int sof;        /* SOF marker seen (0xC0/0xC1/0xC2) */
    int progressive;/* a SOF2 was seen */
    int restarts;   /* restart markers consumed */
} jpegdec_info;

/* ---------------- shared tables/state ---------------- */
static const int jpg_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* IDCT table: T[k][x] = round((Ck/2) * cos((2x+1)*k*pi/16)
   * 65536), C0 = 1/sqrt(2), Ck = 1 otherwise. Two passes
   (rows then columns) give the 1/4-scaled 2-D IDCT. */
static const int jpg_idct_tab[8][8] = {
    {23170, 23170, 23170, 23170, 23170, 23170, 23170, 23170},
    {32138, 27246, 18205, 6393, -6393, -18205, -27246, -32138},
    {30274, 12540, -12540, -30274, -30274, -12540, 12540, 30274},
    {27246, -6393, -32138, -18205, 18205, 32138, 6393, -27246},
    {23170, -23170, -23170, 23170, 23170, -23170, -23170, 23170},
    {18205, -32138, 6393, 27246, -27246, -6393, 32138, -18205},
    {12540, -30274, 30274, -12540, -12540, 30274, -30274, 12540},
    {6393, -18205, 27246, -32138, 32138, -27246, 18205, -6393}
};

static u16 jpg_qtab[4][64];
static int jpg_qtab_ok[4];
static u16 jpg_huff_count[2][4][17]; /* [class][id][len] */
static u8 jpg_huff_sym[2][4][256];
static int jpg_huff_ok[2][4];

struct jpg_comp {
    int id, h, v, tq;   /* from SOF */
    int td, ta;         /* Huffman table ids, from SOS */
    int std, sta;       /* per-scan table ids (progressive) */
    int cw, ch;         /* plane dimensions in samples */
    int pred;           /* DC prediction */
};
static struct jpg_comp jpg_comps[4];
static int jpg_ncomp, jpg_img_w, jpg_img_h;
static int jpg_hmax, jpg_vmax, jpg_restart_iv;

/* decoded component planes (component resolution) */
static u8 jpg_plane[3][JPEGDEC_MAX_W * JPEGDEC_MAX_H];

/* ---------------- progressive (SOF2) state ----------------
   Scans accumulate quantized coefficients into a
   per-component buffer: blocks in raster order over the
   component's block grid, 64 entries per block in raster
   order within the block (entry jpg_zigzag[k] is band
   coefficient k - the layout jpg_block produces). After
   the last scan the blocks are dequantized and IDCT'd
   into the planes above, and the shared conversion path
   runs. Memory: the worst case is 3 full-resolution
   components, 128x128 blocks each:
   3 * 16384 * 64 * 2 B = 6 MiB of BSS. */
#define JPG_COEF_MAXBLOCKS \
    ((JPEGDEC_MAX_W / 8) * (JPEGDEC_MAX_H / 8))
static short jpg_coef[3][JPG_COEF_MAXBLOCKS * 64];
static int jpg_progressive;
static int jpg_bw[4], jpg_bh[4]; /* block grid per component */

struct jpg_scan {
    int ns;             /* components in this scan */
    int comp_idx[4];    /* indices into jpg_comps */
    int Ss, Se;         /* spectral selection */
    int Ah, Al;         /* successive approximation */
};

/* ---------------- entropy bit reader ----------------
   MSB-first. Byte stuffing honoured: FF 00 is a data FF,
   FF FF is fill, FF xx (anything else) is a marker: the
   reader records it and stops, so scan code can resync
   at restart markers and never reads past the segment. */
typedef struct {
    const u8 *data;
    int len;
    int pos;
    u32 bitbuf;
    int bitcnt;
    int err;
    int marker; /* pending marker byte, 0 = none */
} jbits;

static int jpg_fill(jbits *s)
{
    for (;;) {
        u8 b, n;
        if (s->marker || s->pos >= s->len)
            return -1;
        b = s->data[s->pos];
        if (b != 0xFF) {
            s->pos++;
            s->bitbuf = (s->bitbuf << 8) | b;
            s->bitcnt += 8;
            return 0;
        }
        if (s->pos + 1 >= s->len)
            return -1; /* dangling FF at end of input */
        n = s->data[s->pos + 1];
        if (n == 0x00) { /* stuffed data byte */
            s->pos += 2;
            s->bitbuf = (s->bitbuf << 8) | 0xFF;
            s->bitcnt += 8;
            return 0;
        }
        if (n == 0xFF) { /* fill byte: skip and retry */
            s->pos++;
            continue;
        }
        s->marker = n;
        s->pos += 2;
        return -1;
    }
}

static int jpg_bits(jbits *s, int need)
{
    u32 v;
    while (s->bitcnt < need) {
        if (jpg_fill(s) != 0) {
            s->err = 1;
            return 0;
        }
    }
    s->bitcnt -= need;
    v = (s->bitbuf >> s->bitcnt) & ((1u << need) - 1u);
    s->bitbuf &= s->bitcnt ? ((1u << s->bitcnt) - 1u) : 0;
    return (int)v;
}

/* canonical Huffman decode, same walk as pngdec.h */
static int jpg_huffdec(jbits *s, const u16 *count,
                       const u8 *symbol)
{
    int len, code = 0, first = 0, index = 0;
    for (len = 1; len <= 16; len++) {
        code = (code << 1) | jpg_bits(s, 1);
        if (s->err)
            return -1;
        if (code - first < count[len])
            return symbol[index + (code - first)];
        index += count[len];
        first = (first + count[len]) << 1;
    }
    return -1;
}

static int jpg_extend(int v, int n)
{
    if (n == 0)
        return 0;
    if (v < (1 << (n - 1)))
        return v - ((1 << n) - 1);
    return v;
}

/* ---------------- one 8x8 block ---------------- */
static int jpg_block(jbits *s, struct jpg_comp *cp, int *coef)
{
    const u16 *qt = jpg_qtab[cp->tq];
    int sym, k;
    for (k = 0; k < 64; k++)
        coef[k] = 0;
    sym = jpg_huffdec(s, jpg_huff_count[0][cp->td],
                      jpg_huff_sym[0][cp->td]);
    if (sym < 0 || sym > 15)
        return JPEGDEC_E_HUFF;
    if (sym) {
        int diff = jpg_bits(s, sym);
        if (s->err)
            return JPEGDEC_E_HUFF;
        cp->pred += jpg_extend(diff, sym);
    }
    coef[0] = cp->pred * qt[0];
    k = 1;
    while (k < 64) {
        int r, sz, val;
        sym = jpg_huffdec(s, jpg_huff_count[1][cp->ta],
                          jpg_huff_sym[1][cp->ta]);
        if (sym < 0)
            return JPEGDEC_E_HUFF;
        r = sym >> 4;
        sz = sym & 15;
        if (sz == 0) {
            if (r == 15) { /* ZRL: 16 zeros */
                k += 16;
                continue;
            }
            break; /* EOB */
        }
        k += r;
        if (k > 63)
            return JPEGDEC_E_DECODE;
        val = jpg_bits(s, sz);
        if (s->err)
            return JPEGDEC_E_HUFF;
        coef[jpg_zigzag[k]] =
            jpg_extend(val, sz) * qt[jpg_zigzag[k]];
        k++;
    }
    return JPEGDEC_OK;
}

/* dequantized block -> samples, clipped into the plane */
static void jpg_idct_block(const int *in, u8 *plane,
                           int pw, int ph, int bx, int by)
{
    int tmp[64];
    int x, y, k;
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            long long acc = 0;
            for (k = 0; k < 8; k++)
                acc += (long long)in[y * 8 + k] *
                       jpg_idct_tab[k][x];
            tmp[y * 8 + x] = (int)((acc + 32768) >> 16);
        }
    }
    for (x = 0; x < 8; x++) {
        for (y = 0; y < 8; y++) {
            long long acc = 0;
            int px = bx + x, py = by + y, v;
            for (k = 0; k < 8; k++)
                acc += (long long)tmp[k * 8 + x] *
                       jpg_idct_tab[k][y];
            if (px < pw && py < ph) {
                v = (int)((acc + 32768 + ((long long)128 << 16))
                          >> 16);
                plane[py * pw + px] =
                    (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
        }
    }
}

/* consume the restart marker that must sit at the current
   bit position (reader already byte-aligned by caller) */
static int jpg_take_restart(jbits *s, int expect,
                            jpegdec_info *info)
{
    int mk;
    if (s->marker) {
        mk = s->marker;
        s->marker = 0;
    } else {
        for (;;) {
            if (s->pos + 1 >= s->len)
                return -1;
            if (s->data[s->pos] != 0xFF)
                return -1;
            if (s->data[s->pos + 1] == 0xFF) {
                s->pos++; /* fill byte */
                continue;
            }
            mk = s->data[s->pos + 1];
            s->pos += 2;
            break;
        }
    }
    if (mk != 0xD0 + expect)
        return -1;
    if (info)
        info->restarts++;
    s->err = 0;
    return 0;
}

static int jpg_decode_scan(const u8 *data, int len, int start,
                           jpegdec_info *info)
{
    jbits s;
    int coef[64];
    int mcux, mcuy, total, m, ci;
    int rst_expect = 0, since_rst = 0;
    s.data = data;
    s.len = len;
    s.pos = start;
    s.bitbuf = 0;
    s.bitcnt = 0;
    s.err = 0;
    s.marker = 0;
    mcux = (jpg_img_w + jpg_hmax * 8 - 1) / (jpg_hmax * 8);
    mcuy = (jpg_img_h + jpg_vmax * 8 - 1) / (jpg_vmax * 8);
    total = mcux * mcuy;
    for (ci = 0; ci < jpg_ncomp; ci++)
        jpg_comps[ci].pred = 0;
    for (m = 0; m < total; m++) {
        int mx = m % mcux, my = m / mcux;
        if (jpg_restart_iv > 0 && since_rst == jpg_restart_iv) {
            s.bitbuf = 0;
            s.bitcnt = 0;
            if (jpg_take_restart(&s, rst_expect, info) != 0)
                return JPEGDEC_E_DECODE;
            rst_expect = (rst_expect + 1) & 7;
            for (ci = 0; ci < jpg_ncomp; ci++)
                jpg_comps[ci].pred = 0;
            since_rst = 0;
        }
        for (ci = 0; ci < jpg_ncomp; ci++) {
            struct jpg_comp *cp = &jpg_comps[ci];
            int bx, by, rc;
            for (by = 0; by < cp->v; by++) {
                for (bx = 0; bx < cp->h; bx++) {
                    rc = jpg_block(&s, cp, coef);
                    if (rc != JPEGDEC_OK)
                        return rc;
                    jpg_idct_block(coef, jpg_plane[ci],
                                   cp->cw, cp->ch,
                                   (mx * cp->h + bx) * 8,
                                   (my * cp->v + by) * 8);
                }
            }
        }
        since_rst++;
    }
    return JPEGDEC_OK;
}

/* ---------------- progressive scan decoding ----------------
   A scan's entropy data ends at the first marker that is
   not a restart marker: in valid entropy data every FF is
   either stuffed (FF 00), fill (FF FF) or an RST, so this
   pre-scan is exact. The bit reader is then bounded to
   [start, end) and the caller's segment walk resumes at
   the returned offset. */
static int jpg_scan_data_end(const u8 *d, int len, int start)
{
    int i = start;
    while (i < len) {
        if (d[i] != 0xFF) {
            i++;
            continue;
        }
        if (i + 1 >= len)
            return len;
        if (d[i + 1] == 0x00) { /* stuffed data FF */
            i += 2;
            continue;
        }
        if (d[i + 1] == 0xFF) { /* fill byte */
            i++;
            continue;
        }
        if (d[i + 1] >= 0xD0 && d[i + 1] <= 0xD7) {
            i += 2; /* restart marker: part of the scan */
            continue;
        }
        return i;
    }
    return len;
}

/* DC first scan of one block: baseline-style differential
   coding of the point-transformed value; the stored
   coefficient is the prediction shifted up by Al. */
static int jpg_prog_dc_first(jbits *s, struct jpg_comp *cp,
                             short *blk, int Al)
{
    int sym;
    sym = jpg_huffdec(s, jpg_huff_count[0][cp->std],
                      jpg_huff_sym[0][cp->std]);
    if (sym < 0 || sym > 15)
        return JPEGDEC_E_HUFF;
    if (sym) {
        int diff = jpg_bits(s, sym);
        if (s->err)
            return JPEGDEC_E_HUFF;
        cp->pred += jpg_extend(diff, sym);
    }
    blk[0] = (short)(cp->pred << Al);
    return JPEGDEC_OK;
}

/* DC refinement of one block: a single bit at position
   Al of the coefficient's two's-complement representation
   (T.81 successive approximation works on the binary
   value, NOT on the magnitude - the approximation before
   this scan is a multiple of 2^(Al+1), so the bit is
   always clear and a set bit simply adds 2^Al, for
   negative coefficients too). Decided empirically: the
   sign-magnitude variant roughly doubles the host MAE
   against libjpeg and fails q50 outright; this variant
   matches the baseline path's statistics. Note the
   asymmetry with AC refinement below, whose corrections
   ARE sign-magnitude (they grow the magnitude). */
static int jpg_prog_dc_refine(jbits *s, short *blk, int Al)
{
    int bit = jpg_bits(s, 1);
    if (s->err)
        return JPEGDEC_E_HUFF;
    if (bit)
        blk[0] = (short)(blk[0] + (1 << Al));
    return JPEGDEC_OK;
}

/* AC first scan of one block (band Ss..Se, point transform
   Al). EOB runs span blocks: *eobrun counts the blocks
   (including the current one) whose remaining band
   coefficients are all zero. */
static int jpg_prog_ac_first(jbits *s, struct jpg_comp *cp,
                             short *blk, int Ss, int Se,
                             int Al, int *eobrun)
{
    int k = Ss;
    if (*eobrun > 0) {
        (*eobrun)--;
        return JPEGDEC_OK;
    }
    while (k <= Se) {
        int sym, r, sz;
        sym = jpg_huffdec(s, jpg_huff_count[1][cp->sta],
                          jpg_huff_sym[1][cp->sta]);
        if (sym < 0)
            return JPEGDEC_E_HUFF;
        r = sym >> 4;
        sz = sym & 15;
        if (sz == 0) {
            if (r == 15) { /* ZRL: 16 zeros */
                k += 16;
                continue;
            }
            *eobrun = (1 << r) + (r ? jpg_bits(s, r) : 0);
            if (s->err)
                return JPEGDEC_E_HUFF;
            (*eobrun)--; /* this block is the run's first */
            return JPEGDEC_OK;
        }
        if (sz > 10)
            return JPEGDEC_E_DECODE;
        k += r;
        if (k > Se)
            return JPEGDEC_E_DECODE;
        {
            int v = jpg_bits(s, sz);
            if (s->err)
                return JPEGDEC_E_HUFF;
            blk[jpg_zigzag[k]] =
                (short)(jpg_extend(v, sz) << Al);
        }
        k++;
    }
    return JPEGDEC_OK;
}

/* one AC refinement correction bit for a nonzero
   coefficient: the bit grows the magnitude by 2^Al unless
   that bit is already set (it cannot be, in a legal
   stream: prior scans only wrote higher bits) */
static int jpg_prog_correct(jbits *s, short *c, int p1)
{
    int bit = jpg_bits(s, 1);
    if (s->err)
        return JPEGDEC_E_HUFF;
    if (bit && (*c & p1) == 0)
        *c = (short)(*c + (*c >= 0 ? p1 : -p1));
    return JPEGDEC_OK;
}

/* AC refinement scan of one block. Bit order within a run
   symbol: RS first, then (for size 1) the new coefficient's
   sign bit, then the correction bits of the nonzero
   coefficients the run passes over, in scan order - the
   encoder buffers corrections for exactly this reason. */
static int jpg_prog_ac_refine(jbits *s, struct jpg_comp *cp,
                              short *blk, int Ss, int Se,
                              int Al, int *eobrun)
{
    int p1 = 1 << Al;
    int k = Ss, rc;
    if (*eobrun > 0) {
        for (; k <= Se; k++) {
            short *c = &blk[jpg_zigzag[k]];
            if (*c) {
                rc = jpg_prog_correct(s, c, p1);
                if (rc != JPEGDEC_OK)
                    return rc;
            }
        }
        (*eobrun)--;
        return JPEGDEC_OK;
    }
    while (k <= Se) {
        int sym, r, sz;
        sym = jpg_huffdec(s, jpg_huff_count[1][cp->sta],
                          jpg_huff_sym[1][cp->sta]);
        if (sym < 0)
            return JPEGDEC_E_HUFF;
        r = sym >> 4;
        sz = sym & 15;
        if (sz == 0) {
            if (r == 15) { /* ZRL: 16 zero coefficients,
                              correcting nonzero ones passed */
                int cnt = 16;
                while (cnt > 0) {
                    short *c;
                    if (k > Se)
                        return JPEGDEC_E_DECODE;
                    c = &blk[jpg_zigzag[k]];
                    if (*c) {
                        rc = jpg_prog_correct(s, c, p1);
                        if (rc != JPEGDEC_OK)
                            return rc;
                    } else {
                        cnt--;
                    }
                    k++;
                }
                continue;
            }
            /* EOB run: correct the rest of this block, then
               the run (this block included) is all-zero in
               the band from here on */
            *eobrun = (1 << r) + (r ? jpg_bits(s, r) : 0);
            if (s->err)
                return JPEGDEC_E_HUFF;
            for (; k <= Se; k++) {
                short *c = &blk[jpg_zigzag[k]];
                if (*c) {
                    rc = jpg_prog_correct(s, c, p1);
                    if (rc != JPEGDEC_OK)
                        return rc;
                }
            }
            (*eobrun)--;
            return JPEGDEC_OK;
        }
        if (sz != 1)
            return JPEGDEC_E_DECODE;
        {
            /* new nonzero coefficient after a run of r zero
               coefficients (nonzero ones passed on the way
               are corrected, not counted) */
            int sign = jpg_bits(s, 1);
            int cnt = r;
            if (s->err)
                return JPEGDEC_E_HUFF;
            for (;;) {
                short *c;
                if (k > Se)
                    return JPEGDEC_E_DECODE;
                c = &blk[jpg_zigzag[k]];
                if (*c) {
                    rc = jpg_prog_correct(s, c, p1);
                    if (rc != JPEGDEC_OK)
                        return rc;
                    k++;
                } else if (cnt == 0) {
                    *c = (short)(sign ? p1 : -p1);
                    k++;
                    break;
                } else {
                    cnt--;
                    k++;
                }
            }
        }
    }
    return JPEGDEC_OK;
}

/* decode one progressive scan's entropy data, bounded to
   [start, end); coefficients accumulate in jpg_coef */
static int jpg_decode_prog_scan(const u8 *data, int start,
                                int end,
                                const struct jpg_scan *sc,
                                jpegdec_info *info)
{
    jbits s;
    int eobrun = 0, rst_expect = 0, since_rst = 0, rc, ci;
    s.data = data;
    s.len = end;
    s.pos = start;
    s.bitbuf = 0;
    s.bitcnt = 0;
    s.err = 0;
    s.marker = 0;
    for (ci = 0; ci < jpg_ncomp; ci++)
        jpg_comps[ci].pred = 0;
    if (sc->ns > 1) {
        /* interleaved DC scan: MCU walk as in the baseline,
           but blocks land in the coefficient buffer */
        int mcux = (jpg_img_w + jpg_hmax * 8 - 1) /
                   (jpg_hmax * 8);
        int mcuy = (jpg_img_h + jpg_vmax * 8 - 1) /
                   (jpg_vmax * 8);
        int total = mcux * mcuy, m;
        for (m = 0; m < total; m++) {
            int mx = m % mcux, my = m / mcux, ii;
            if (jpg_restart_iv > 0 &&
                since_rst == jpg_restart_iv) {
                s.bitbuf = 0;
                s.bitcnt = 0;
                if (jpg_take_restart(&s, rst_expect, info)
                    != 0)
                    return JPEGDEC_E_DECODE;
                rst_expect = (rst_expect + 1) & 7;
                for (ci = 0; ci < jpg_ncomp; ci++)
                    jpg_comps[ci].pred = 0;
                since_rst = 0;
            }
            for (ii = 0; ii < sc->ns; ii++) {
                struct jpg_comp *cp =
                    &jpg_comps[sc->comp_idx[ii]];
                int cix = sc->comp_idx[ii], bx, by;
                for (by = 0; by < cp->v; by++) {
                    for (bx = 0; bx < cp->h; bx++) {
                        short *blk = &jpg_coef[cix][
                            ((my * cp->v + by) * jpg_bw[cix]
                             + mx * cp->h + bx) * 64];
                        rc = sc->Ah == 0
                            ? jpg_prog_dc_first(&s, cp, blk,
                                                sc->Al)
                            : jpg_prog_dc_refine(&s, blk,
                                                 sc->Al);
                        if (rc != JPEGDEC_OK)
                            return rc;
                    }
                }
            }
            since_rst++;
        }
        return JPEGDEC_OK;
    }
    {
        /* single-component scan (DC or AC): blocks in
           raster order over the component's own grid */
        int cix = sc->comp_idx[0];
        struct jpg_comp *cp = &jpg_comps[cix];
        int total = jpg_bw[cix] * jpg_bh[cix], b;
        for (b = 0; b < total; b++) {
            short *blk = &jpg_coef[cix][b * 64];
            if (jpg_restart_iv > 0 &&
                since_rst == jpg_restart_iv) {
                s.bitbuf = 0;
                s.bitcnt = 0;
                if (jpg_take_restart(&s, rst_expect, info)
                    != 0)
                    return JPEGDEC_E_DECODE;
                rst_expect = (rst_expect + 1) & 7;
                cp->pred = 0;
                eobrun = 0;
                since_rst = 0;
            }
            if (sc->Ss == 0) {
                rc = sc->Ah == 0
                    ? jpg_prog_dc_first(&s, cp, blk, sc->Al)
                    : jpg_prog_dc_refine(&s, blk, sc->Al);
            } else if (sc->Ah == 0) {
                rc = jpg_prog_ac_first(&s, cp, blk, sc->Ss,
                                       sc->Se, sc->Al,
                                       &eobrun);
            } else {
                rc = jpg_prog_ac_refine(&s, cp, blk, sc->Ss,
                                        sc->Se, sc->Al,
                                        &eobrun);
            }
            if (rc != JPEGDEC_OK)
                return rc;
            since_rst++;
        }
        return JPEGDEC_OK;
    }
}

/* ---------------- upsampling + colour ----------------
   (3,1)/4 triangle filter per axis where the component
   is half resolution: at even output coordinates the
   weight rests 3/4 on the co-sited sample and 1/4 on
   the previous one, at odd coordinates 1/4 on the next
   - bilinear interpolation at the JFIF chroma siting. */
static int jpg_hmix(const u8 *plane, int cw, int row, int x,
                    int fx)
{
    int j, c0, c1;
    if (fx == 1)
        return plane[row * cw + x];
    j = x >> 1;
    c0 = plane[row * cw + j];
    if ((x & 1) == 0)
        c1 = plane[row * cw + (j > 0 ? j - 1 : 0)];
    else
        c1 = plane[row * cw + (j + 1 < cw ? j + 1 : cw - 1)];
    return (3 * c0 + c1 + 2) >> 2;
}

static int jpg_sample(struct jpg_comp *cp, const u8 *plane,
                      int x, int y)
{
    int fx = jpg_hmax / cp->h;
    int fy = jpg_vmax / cp->v;
    int j, a, b;
    if (fx == 1 && fy == 1)
        return plane[y * cp->cw + x];
    if (fy == 1)
        return jpg_hmix(plane, cp->cw, y, x, fx);
    j = y >> 1;
    a = jpg_hmix(plane, cp->cw, j, x, fx);
    if ((y & 1) == 0)
        b = jpg_hmix(plane, cp->cw, j > 0 ? j - 1 : 0, x, fx);
    else
        b = jpg_hmix(plane, cp->cw,
                     j + 1 < cp->ch ? j + 1 : cp->ch - 1,
                     x, fx);
    return (3 * a + b + 2) >> 2;
}

static int jpg_clamp255(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* ---------------- segment parsers ---------------- */
static int jpg_be16(const u8 *p)
{
    return (p[0] << 8) | p[1];
}

static int jpg_parse_dqt(const u8 *seg, int n)
{
    int p = 0;
    while (p < n) {
        int pq = seg[p] >> 4, tq = seg[p] & 15, k;
        p++;
        if (tq > 3)
            return JPEGDEC_E_FORMAT;
        if (pq == 0) {
            if (p + 64 > n)
                return JPEGDEC_E_TRUNC;
            for (k = 0; k < 64; k++)
                jpg_qtab[tq][jpg_zigzag[k]] = seg[p++];
        } else if (pq == 1) {
            if (p + 128 > n)
                return JPEGDEC_E_TRUNC;
            for (k = 0; k < 64; k++) {
                jpg_qtab[tq][jpg_zigzag[k]] = jpg_be16(seg + p);
                p += 2;
            }
        } else {
            return JPEGDEC_E_FORMAT;
        }
        jpg_qtab_ok[tq] = 1;
    }
    return p == n ? JPEGDEC_OK : JPEGDEC_E_FORMAT;
}

static int jpg_parse_dht(const u8 *seg, int n)
{
    int p = 0;
    while (p < n) {
        int cls = seg[p] >> 4, id = seg[p] & 15, total = 0, k;
        int left;
        p++;
        if (cls > 1 || id > 3)
            return JPEGDEC_E_FORMAT;
        if (p + 16 > n)
            return JPEGDEC_E_TRUNC;
        for (k = 0; k < 16; k++) {
            jpg_huff_count[cls][id][k + 1] = seg[p + k];
            total += seg[p + k];
        }
        p += 16;
        if (total == 0 || total > 256)
            return JPEGDEC_E_FORMAT;
        if (p + total > n)
            return JPEGDEC_E_TRUNC;
        for (k = 0; k < total; k++)
            jpg_huff_sym[cls][id][k] = seg[p + k];
        p += total;
        /* over-subscribed codes are invalid; incomplete
           codes are legal (single-code tables exist) */
        left = 1;
        for (k = 1; k <= 16; k++) {
            left <<= 1;
            left -= jpg_huff_count[cls][id][k];
            if (left < 0)
                return JPEGDEC_E_FORMAT;
        }
        jpg_huff_ok[cls][id] = 1;
    }
    return p == n ? JPEGDEC_OK : JPEGDEC_E_FORMAT;
}

static int jpg_parse_sof(const u8 *seg, int n, int marker,
                         int cap_px, jpegdec_info *info)
{
    int prec, nc, i;
    if (n < 6)
        return JPEGDEC_E_FORMAT;
    prec = seg[0];
    if (prec != 8)
        return JPEGDEC_E_UNSUP;
    jpg_img_h = jpg_be16(seg + 1);
    jpg_img_w = jpg_be16(seg + 3);
    if (jpg_img_w < 1 || jpg_img_h < 1)
        return JPEGDEC_E_FORMAT;
    if (jpg_img_w > JPEGDEC_MAX_W || jpg_img_h > JPEGDEC_MAX_H)
        return JPEGDEC_E_TOOBIG;
    if (jpg_img_w * jpg_img_h > cap_px)
        return JPEGDEC_E_CAP;
    nc = seg[5];
    if (nc != 1 && nc != 3)
        return JPEGDEC_E_UNSUP;
    if (n < 6 + nc * 3)
        return JPEGDEC_E_FORMAT;
    jpg_ncomp = nc;
    jpg_hmax = 1;
    jpg_vmax = 1;
    for (i = 0; i < nc; i++) {
        struct jpg_comp *cp = &jpg_comps[i];
        int hv = seg[7 + i * 3];
        cp->id = seg[6 + i * 3];
        cp->h = hv >> 4;
        cp->v = hv & 15;
        cp->tq = seg[8 + i * 3];
        if (cp->h < 1 || cp->h > 2 || cp->v < 1 || cp->v > 2)
            return JPEGDEC_E_UNSUP;
        if (cp->tq > 3)
            return JPEGDEC_E_FORMAT;
        if (cp->h > jpg_hmax)
            jpg_hmax = cp->h;
        if (cp->v > jpg_vmax)
            jpg_vmax = cp->v;
    }
    for (i = 0; i < nc; i++) {
        struct jpg_comp *cp = &jpg_comps[i];
        cp->cw = (jpg_img_w * cp->h + jpg_hmax - 1) / jpg_hmax;
        cp->ch = (jpg_img_h * cp->v + jpg_vmax - 1) / jpg_vmax;
    }
    if (info) {
        info->w = jpg_img_w;
        info->h = jpg_img_h;
        info->ncomp = nc;
        info->hsamp = jpg_comps[0].h;
        info->vsamp = jpg_comps[0].v;
        info->sof = marker;
        info->progressive = marker == 0xC2;
    }
    return JPEGDEC_OK;
}

static int jpg_parse_sos(const u8 *seg, int n)
{
    int ns, i;
    if (n < 1)
        return JPEGDEC_E_FORMAT;
    ns = seg[0];
    if (ns != jpg_ncomp)
        return JPEGDEC_E_UNSUP; /* non-interleaved scan */
    if (n < 1 + ns * 2 + 3)
        return JPEGDEC_E_FORMAT;
    for (i = 0; i < ns; i++) {
        int cs = seg[1 + i * 2], tt = seg[2 + i * 2], j;
        struct jpg_comp *cp = 0;
        for (j = 0; j < jpg_ncomp; j++)
            if (jpg_comps[j].id == cs)
                cp = &jpg_comps[j];
        if (!cp)
            return JPEGDEC_E_FORMAT;
        cp->td = tt >> 4;
        cp->ta = tt & 15;
        if (cp->td > 3 || cp->ta > 3)
            return JPEGDEC_E_FORMAT;
        if (!jpg_huff_ok[0][cp->td] || !jpg_huff_ok[1][cp->ta])
            return JPEGDEC_E_FORMAT;
        if (!jpg_qtab_ok[cp->tq])
            return JPEGDEC_E_FORMAT;
    }
    /* baseline scans carry Ss=0, Se=63, Ah=Al=0; anything
       else is a progressive-style scan header */
    if (seg[1 + ns * 2 + 2] != 0)
        return JPEGDEC_E_UNSUP;
    return JPEGDEC_OK;
}

/* progressive SOS: 1..ncomp components; a multi-component
   scan is a DC scan, an AC scan (Ss > 0) is always
   single-component (T.81 frame/scans rules) */
static int jpg_parse_sos_prog(const u8 *seg, int n,
                              struct jpg_scan *sc)
{
    int ns, i;
    if (n < 1)
        return JPEGDEC_E_FORMAT;
    ns = seg[0];
    if (ns < 1 || ns > jpg_ncomp)
        return JPEGDEC_E_UNSUP;
    if (n < 1 + ns * 2 + 3)
        return JPEGDEC_E_FORMAT;
    sc->ns = ns;
    for (i = 0; i < ns; i++) {
        int cs = seg[1 + i * 2], tt = seg[2 + i * 2];
        int j, idx = -1;
        for (j = 0; j < jpg_ncomp; j++)
            if (jpg_comps[j].id == cs)
                idx = j;
        if (idx < 0)
            return JPEGDEC_E_FORMAT;
        jpg_comps[idx].std = tt >> 4;
        jpg_comps[idx].sta = tt & 15;
        if (jpg_comps[idx].std > 3 || jpg_comps[idx].sta > 3)
            return JPEGDEC_E_FORMAT;
        sc->comp_idx[i] = idx;
    }
    sc->Ss = seg[1 + ns * 2];
    sc->Se = seg[2 + ns * 2];
    sc->Ah = seg[3 + ns * 2] >> 4;
    sc->Al = seg[3 + ns * 2] & 15;
    if (sc->Ss > 63 || sc->Se > 63 || sc->Ss > sc->Se)
        return JPEGDEC_E_FORMAT;
    if (sc->Ss == 0 && sc->Se != 0)
        return JPEGDEC_E_FORMAT; /* a DC scan is Ss=Se=0 */
    if (sc->Al > 13 || sc->Ah > 13)
        return JPEGDEC_E_UNSUP;
    if (ns > 1 && sc->Ss != 0)
        return JPEGDEC_E_UNSUP; /* interleaved AC scan */
    for (i = 0; i < ns; i++) {
        struct jpg_comp *cp = &jpg_comps[sc->comp_idx[i]];
        if (!jpg_qtab_ok[cp->tq])
            return JPEGDEC_E_FORMAT;
        if (!jpg_huff_ok[0][cp->std])
            return JPEGDEC_E_FORMAT;
        if (sc->Ss > 0 && !jpg_huff_ok[1][cp->sta])
            return JPEGDEC_E_FORMAT;
    }
    return JPEGDEC_OK;
}

/* ---------------- top level ---------------- */
static int jpegdec_decode_ex(const u8 *jpg, int len,
                             void *out, int cap_px,
                             jpegdec_info *info, int rgb888)
{
    int pos, have_sof = 0, i, x, y, rc, scans_done = 0;
    if (info) {
        info->w = info->h = info->ncomp = 0;
        info->hsamp = info->vsamp = 0;
        info->sof = 0;
        info->progressive = 0;
        info->restarts = 0;
    }
    for (i = 0; i < 4; i++) {
        jpg_qtab_ok[i] = 0;
        jpg_huff_ok[0][i] = 0;
        jpg_huff_ok[1][i] = 0;
    }
    jpg_ncomp = 0;
    jpg_restart_iv = 0;
    jpg_progressive = 0;
    if (len < 2)
        return JPEGDEC_E_TRUNC;
    if (jpg[0] != 0xFF || jpg[1] != 0xD8)
        return JPEGDEC_E_SIGNATURE;
    pos = 2;
    while (pos < len) {
        int marker, seglen;
        const u8 *seg;
        if (jpg[pos] != 0xFF)
            return JPEGDEC_E_FORMAT;
        while (pos < len && jpg[pos] == 0xFF)
            pos++;
        if (pos >= len)
            break;
        marker = jpg[pos++];
        if (marker == 0x00 || marker == 0xFF)
            return JPEGDEC_E_FORMAT;
        if (marker == 0xD9)
            break; /* EOI */
        if (marker == 0xD8)
            continue; /* stray SOI */
        if (marker >= 0xD0 && marker <= 0xD7)
            return JPEGDEC_E_FORMAT; /* RST outside a scan */
        if (marker == 0x01)
            continue; /* TEM */
        if (pos + 2 > len)
            return JPEGDEC_E_TRUNC;
        seglen = jpg_be16(jpg + pos);
        if (seglen < 2)
            return JPEGDEC_E_FORMAT;
        if (pos + seglen > len)
            return JPEGDEC_E_TRUNC;
        seg = jpg + pos + 2;
        switch (marker) {
        case 0xDB:
            rc = jpg_parse_dqt(seg, seglen - 2);
            if (rc != JPEGDEC_OK)
                return rc;
            break;
        case 0xC4:
            rc = jpg_parse_dht(seg, seglen - 2);
            if (rc != JPEGDEC_OK)
                return rc;
            break;
        case 0xDD:
            if (seglen - 2 < 2)
                return JPEGDEC_E_FORMAT;
            jpg_restart_iv = jpg_be16(seg);
            break;
        case 0xC0:
        case 0xC1:
            rc = jpg_parse_sof(seg, seglen - 2, marker,
                               cap_px, info);
            if (rc != JPEGDEC_OK)
                return rc;
            have_sof = 1;
            break;
        case 0xC2:
            rc = jpg_parse_sof(seg, seglen - 2, marker,
                               cap_px, info);
            if (rc != JPEGDEC_OK)
                return rc;
            have_sof = 1;
            jpg_progressive = 1;
            for (i = 0; i < jpg_ncomp; i++) {
                jpg_bw[i] = (jpg_comps[i].cw + 7) / 8;
                jpg_bh[i] = (jpg_comps[i].ch + 7) / 8;
            }
            {
                int ci2, k2;
                for (ci2 = 0; ci2 < 3; ci2++)
                    for (k2 = 0; k2 < JPG_COEF_MAXBLOCKS * 64;
                         k2++)
                        jpg_coef[ci2][k2] = 0;
            }
            break;
        case 0xC3: case 0xC5: case 0xC6: case 0xC7:
        case 0xC9: case 0xCA: case 0xCB: case 0xCD:
        case 0xCE: case 0xCF: case 0xCC:
            return JPEGDEC_E_UNSUP; /* other processes / DAC */
        case 0xDA: {
            int scan_at;
            if (!have_sof)
                return JPEGDEC_E_FORMAT;
            if (jpg_progressive) {
                struct jpg_scan sc;
                int send;
                rc = jpg_parse_sos_prog(seg, seglen - 2,
                                        &sc);
                if (rc != JPEGDEC_OK)
                    return rc;
                scan_at = pos + seglen;
                send = jpg_scan_data_end(jpg, len, scan_at);
                rc = jpg_decode_prog_scan(jpg, scan_at, send,
                                          &sc, info);
                if (rc != JPEGDEC_OK)
                    return rc;
                scans_done++;
                pos = send;
                continue; /* resume the segment walk at the
                             marker that ended the scan */
            }
            rc = jpg_parse_sos(seg, seglen - 2);
            if (rc != JPEGDEC_OK)
                return rc;
            scan_at = pos + seglen;
            rc = jpg_decode_scan(jpg, len, scan_at, info);
            if (rc != JPEGDEC_OK)
                return rc;
            /* full image decoded: convert and finish.
               Trailing segments (EOI) need no reading. */
            goto convert;
        }
        default:
            break; /* APPn / COM / DNL / ... : skip */
        }
        pos += seglen;
    }
    if (!have_sof)
        return JPEGDEC_E_FORMAT;
    if (jpg_progressive) {
        if (scans_done == 0)
            return JPEGDEC_E_NOSCAN;
        /* all scans are in: dequantize + IDCT every block
           into the component planes, then take the shared
           conversion path */
        for (i = 0; i < jpg_ncomp; i++) {
            struct jpg_comp *cp = &jpg_comps[i];
            const u16 *qt = jpg_qtab[cp->tq];
            int coef[64];
            int bx, by, k;
            for (by = 0; by < jpg_bh[i]; by++) {
                for (bx = 0; bx < jpg_bw[i]; bx++) {
                    const short *blk = &jpg_coef[i][
                        (by * jpg_bw[i] + bx) * 64];
                    for (k = 0; k < 64; k++)
                        coef[k] = blk[k] * qt[k];
                    jpg_idct_block(coef, jpg_plane[i],
                                   cp->cw, cp->ch,
                                   bx * 8, by * 8);
                }
            }
        }
        goto convert;
    }
    return JPEGDEC_E_NOSCAN;

convert:
    for (y = 0; y < jpg_img_h; y++) {
        for (x = 0; x < jpg_img_w; x++) {
            int r, g, b, yy;
            yy = jpg_sample(&jpg_comps[0], jpg_plane[0],
                            x, y);
            if (jpg_ncomp == 1) {
                r = g = b = yy;
            } else {
                int cb = jpg_sample(&jpg_comps[1],
                                    jpg_plane[1], x, y) - 128;
                int cr = jpg_sample(&jpg_comps[2],
                                    jpg_plane[2], x, y) - 128;
                r = yy + ((91881 * cr + 32768) >> 16);
                g = yy - ((22554 * cb + 32768) >> 16)
                       - ((46802 * cr + 32768) >> 16);
                b = yy + ((116130 * cb + 32768) >> 16);
                r = jpg_clamp255(r);
                g = jpg_clamp255(g);
                b = jpg_clamp255(b);
            }
            if (rgb888) {
                u8 *o = (u8 *)out + (y * jpg_img_w + x) * 3;
                o[0] = (u8)r;
                o[1] = (u8)g;
                o[2] = (u8)b;
            } else {
                ((u16 *)out)[y * jpg_img_w + x] = (u16)(
                    ((r >> 3) << 11) | ((g >> 2) << 5) |
                    (b >> 3));
            }
        }
    }
    return JPEGDEC_OK;
}

/* Decode jpg[0..len) into out[] as RGB565 (capacity cap_px
   pixels). Returns JPEGDEC_OK or an error code; info (when
   non-NULL) is filled with what was learned either way. */
static int jpegdec_decode(const u8 *jpg, int len, u16 *out,
                          int cap_px, jpegdec_info *info)
{
    return jpegdec_decode_ex(jpg, len, out, cap_px, info, 0);
}

/* Host-test twin: identical decode, RGB888 output, so the
   statistics compare true channel values (the RGB565
   quantisation is a display step, not decoder error). */
static int jpegdec_decode_rgb888(const u8 *jpg, int len,
                                 u8 *out, int cap_px,
                                 jpegdec_info *info)
{
    return jpegdec_decode_ex(jpg, len, out, cap_px, info, 1);
}
