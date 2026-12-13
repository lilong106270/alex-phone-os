/* vorbisdec.c - VORBIS-S1 Vorbis I decoder.
 *
 * Full Vorbis I decode per the Xiph specification:
 * codebooks (ordered/unordered/sparse, lookup types
 * 0/1/2), floor 0 and floor 1, residue 0/1/2,
 * mapping type 0 with square-polar coupling, modes,
 * window + IMDCT + overlap-add. Float pipeline
 * (double in the IMDCT FFT and floor-0 curve, float
 * elsewhere); output is mono s16 at the requested
 * rate, channels downmixed by averaging, resampled
 * with the mediadec convention (box-average
 * decimation / linear interpolation), clamped to
 * [-1,1] x 32767.
 *
 * Entries: Ogg-Vorbis whole file (<audio>) and a
 * bare packet sequence with the Matroska A_VORBIS
 * CodecPrivate header block (<video> sound). Ogg:
 * first logical stream only, pages reassembled,
 * CRC not verified (the OPUS-S1 rule), final
 * granule trims/pads the output to the exact PCM
 * length. WebM packets are placed by timestamp
 * like the Opus track (gaps padded, overlaps
 * trimmed); the first packet only primes the
 * overlap, per spec.
 *
 * Stated caps (past them: MEDIA_EUNSUPPORTED or
 * MEDIA_ECORRUPT, never silent truncation):
 * channels <= 8, blocksize 64..8192 (spec range),
 * codebook entries <= 2^20, dimensions <= 256,
 * Huffman trie <= 262144 nodes total, VQ
 * multiplicands <= 2M total, one Ogg packet
 * <= 512 KiB. No malloc: static pools, one decoder
 * instance (single-threaded guest).
 *
 * Float TU, JS-group flags like mediadec.c; ui.c
 * stays integer-only and calls via mediadec.h. */
#include "mediadec.h"
#include <math.h>
#include <string.h>

#define VORB_MAX_CH 8
#define VORB_MAX_BS 8192
#define VORB_MAX_BOOKS 256
#define VORB_MAX_FLOORS 64
#define VORB_MAX_RESIDUES 64
#define VORB_MAX_MAPPINGS 64
#define VORB_MAX_MODES 64
#define VORB_MAX_NODES 262144
#define VORB_MAX_MULT 2097152
#define VORB_MAX_PKT 524288

/* ---------- mono resampler (mediadec convention) ---------- */
struct vresamp {
    double ratio, pos, acc, wacc;
    long in_idx;
    float prev;
    int started;
    short *out;
    int cap, n;
};
static void vrs_init(struct vresamp *r, int in_rate,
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
static void vrs_emit(struct vresamp *r, double v)
{
    if (r->n >= r->cap)
        return;
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    r->out[r->n++] = (short)(v * 32767.0);
}
static void vrs_feed(struct vresamp *r, float x)
{
    if (r->n >= r->cap)
        return;
    if (r->ratio >= 1.0) {
        double s0 = (double)r->in_idx, s1 = s0 + 1.0;
        while (s0 < s1) {
            double end = r->pos + r->ratio;
            double take = (s1 < end ? s1 : end) - s0;
            r->acc += (double)x * take;
            r->wacc += take;
            s0 += take;
            if (s0 >= end - 1e-12) {
                vrs_emit(r, r->acc / r->wacc);
                r->acc = 0;
                r->wacc = 0;
                r->pos = end;
                if (r->n >= r->cap)
                    break;
            }
        }
    } else {
        double p = (double)r->in_idx;
        if (!r->started) {
            r->prev = x;
            r->started = 1;
            r->pos = p;
        }
        while (r->pos < p + 1.0) {
            double f = r->pos - p;
            vrs_emit(r, r->prev * (1.0 - f) + x * f);
            r->pos += r->ratio;
            if (r->n >= r->cap)
                break;
        }
        r->prev = x;
    }
    r->in_idx++;
}

/* ---------- bit reader (LSB first) ---------- */
struct vbits {
    const unsigned char *data;
    int len;
    int pos;          /* next byte to load */
    unsigned long long acc;
    int nbits;        /* valid bits in acc */
    int eof;          /* read past packet end */
};
static void vb_init(struct vbits *b,
                    const unsigned char *data, int len)
{
    b->data = data;
    b->len = len;
    b->pos = 0;
    b->acc = 0;
    b->nbits = 0;
    b->eof = 0;
}
static unsigned vb_read(struct vbits *b, int n)
{
    unsigned v;
    if (n == 0)
        return 0;
    while (b->nbits < n) {
        if (b->pos >= b->len) {
            b->eof = 1;
            break;
        }
        b->acc |= (unsigned long long)b->data[b->pos++]
                  << b->nbits;
        b->nbits += 8;
    }
    v = (unsigned)(b->acc & ((n == 32) ? 0xFFFFFFFFu
                             : ((1u << n) - 1u)));
    if (b->nbits >= n) {
        b->acc >>= n;
        b->nbits -= n;
    } else {
        b->acc = 0;
        b->nbits = 0;
    }
    return v;
}
static int vb_ilog(int x)
{
    int r = 0;
    while (x > 0) {
        r++;
        x >>= 1;
    }
    return r;
}
static float vb_float32(unsigned x)
{
    int mant = (int)(x & 0x1FFFFFu);
    int expo = (int)((x & 0x7FE00000u) >> 21);
    double v = (double)mant *
               ldexp(1.0, expo - 788);
    if (x & 0x80000000u)
        v = -v;
    return (float)v;
}

/* ---------- setup structures ---------- */
struct vnode {
    int child[2];
    int entry;        /* -1 internal */
    int full;
};
struct vbook {
    int dims, entries, lookup_type, lookup_values;
    int seq, root, single; /* single: lone used entry */
    float minv, delta;
    int mult_off;
};
struct vfloor {
    int type;
    /* floor 0 */
    int order, rate, bark_size, amp_bits, amp_off;
    int nbooks, book_list[16];
    /* floor 1 */
    int partitions, partition_class[32];
    int class_dims[16], class_sub[16];
    int class_master[16], subclass_books[16][8];
    int multiplier, rangebits, values, X[256];
};
struct vresidue {
    int type, begin, end, part_size;
    int classifications, classbook;
    int cascade[64];
    short books[64][8]; /* -1 unused */
};
struct vmapping {
    int submaps, coupling_steps;
    unsigned char mag[256], ang[256], mux[VORB_MAX_CH];
    unsigned char sub_floor[16], sub_res[16];
};
struct vmode {
    int blockflag, mapping;
};
struct vorbis {
    int channels, rate, bs0, bs1;
    int nbooks, nfloors, nresidues, nmappings, nmodes;
    struct vbook books[VORB_MAX_BOOKS];
    struct vfloor floors[VORB_MAX_FLOORS];
    struct vresidue residues[VORB_MAX_RESIDUES];
    struct vmapping mappings[VORB_MAX_MAPPINGS];
    struct vmode modes[VORB_MAX_MODES];
    int nnodes, nmult;
    /* overlap state */
    float prev[VORB_MAX_CH][VORB_MAX_BS];
    int prev_n, prev_valid;
};
static struct vorbis g_vorb;
static struct vnode g_nodes[VORB_MAX_NODES];
static unsigned short g_mult[VORB_MAX_MULT];
static float g_floor[VORB_MAX_CH][VORB_MAX_BS / 2];
static float g_res[VORB_MAX_CH][VORB_MAX_BS / 2];
static short g_classif[32768];
static unsigned char g_pkt[VORB_MAX_PKT];

/* floor1 inverse-dB table, lazily built (magic cookie:
   guest .bss is not guaranteed zero) */
static float g_invdb[257];
static int g_invdb_magic;
static void vorb_init_tables(void)
{
    int i;
    if (g_invdb_magic == 0x564F5242)
        return;
    /* spec table 10.1: table[255] = 1, step
       140/256 dB; exp(0.11512925 * 140 (i-255)/256) */
    for (i = 0; i <= 256; i++)
        g_invdb[i] = (float)exp(0.11512925 * 140.0 *
                     (i - 255) / 256.0);
    g_invdb_magic = 0x564F5242;
}

/* ---------- codebooks ---------- */
static int vnode_new(struct vorbis *v)
{
    struct vnode *nd;
    if (v->nnodes >= VORB_MAX_NODES)
        return -1;
    nd = &g_nodes[v->nnodes];
    nd->child[0] = nd->child[1] = -1;
    nd->entry = -1;
    nd->full = 0;
    return v->nnodes++;
}
/* Insert entry at depth len choosing the leftmost
   available leaf (the spec's entry-order greedy
   assignment). Returns 0 or -1 (overspecified). */
static int vtrie_insert(struct vorbis *v, int node,
                        int depth, int len, int entry)
{
    struct vnode *nd = &g_nodes[node];
    int side;
    if (nd->full || nd->entry >= 0)
        return -1;
    if (depth == len) {
        if (nd->child[0] >= 0 || nd->child[1] >= 0)
            return -1; /* has descendants */
        nd->entry = entry;
        nd->full = 1;
        return 0;
    }
    for (side = 0; side < 2; side++) {
        int ch = nd->child[side];
        if (ch < 0) {
            ch = vnode_new(v);
            if (ch < 0)
                return -1;
            g_nodes[node].child[side] = ch;
        }
        if (g_nodes[ch].full)
            continue;
        if (vtrie_insert(v, ch, depth + 1, len,
                         entry) == 0) {
            nd = &g_nodes[node];
            if (nd->child[0] >= 0 &&
                nd->child[1] >= 0 &&
                g_nodes[nd->child[0]].full &&
                g_nodes[nd->child[1]].full)
                nd->full = 1;
            return 0;
        }
    }
    return -1;
}
static int vbook_decode(struct vorbis *v, struct vbits *b,
                        const struct vbook *bk)
{
    int node;
    (void)v;
    if (bk->single >= 0) {
        /* lone codeword: consume its bits; the value
           is the only entry (stated leniency for the
           underspecified single-entry book) */
        (void)vb_read(b, bk->root); /* codeword len */
        return bk->single;
    }
    node = bk->root;
    for (;;) {
        struct vnode *nd = &g_nodes[node];
        int bit;
        if (nd->entry >= 0)
            return nd->entry;
        if (b->eof && b->nbits == 0 &&
            b->pos >= b->len)
            return -1;
        bit = (int)vb_read(b, 1);
        node = nd->child[bit];
        if (node < 0)
            return -1;
    }
}
/* VQ vector for entry into out[dims] */
static void vbook_vector(const struct vbook *bk, int entry,
                         float *out)
{
    float last = 0;
    int i;
    if (bk->lookup_type == 1) {
        int divisor = 1;
        for (i = 0; i < bk->dims; i++) {
            int off = (entry / divisor) %
                      bk->lookup_values;
            out[i] = g_mult[bk->mult_off + off] *
                     bk->delta + bk->minv + last;
            if (bk->seq)
                last = out[i];
            divisor *= bk->lookup_values;
        }
    } else { /* type 2 */
        int off = entry * bk->dims;
        for (i = 0; i < bk->dims; i++) {
            out[i] = g_mult[bk->mult_off + off + i] *
                     bk->delta + bk->minv + last;
            if (bk->seq)
                last = out[i];
        }
    }
}
static int vparse_codebook(struct vorbis *v,
                           struct vbits *b,
                           struct vbook *bk)
{
    static unsigned char lens[1 << 20];
    unsigned sync;
    int ordered, i, used = 0, single_entry = -1;
    double kraft = 0;
    memset(bk, 0, sizeof *bk);
    bk->single = -1;
    bk->root = -1;
    sync = vb_read(b, 24);
    if (sync != 0x564342u)
        return MEDIA_ECORRUPT;
    bk->dims = (int)vb_read(b, 16);
    bk->entries = (int)vb_read(b, 24);
    if (bk->dims < 1 || bk->dims > 256 ||
        bk->entries < 1 || bk->entries > (1 << 20))
        return MEDIA_EUNSUPPORTED;
    ordered = (int)vb_read(b, 1);
    if (!ordered) {
        int sparse = (int)vb_read(b, 1);
        for (i = 0; i < bk->entries; i++) {
            if (sparse && !vb_read(b, 1)) {
                lens[i] = 0;
            } else {
                lens[i] = (unsigned char)
                          (vb_read(b, 5) + 1);
            }
        }
    } else {
        int cur_entry = 0;
        int cur_len = (int)vb_read(b, 5) + 1;
        while (cur_entry < bk->entries) {
            int number = (int)vb_read(b,
                vb_ilog(bk->entries - cur_entry));
            if (cur_entry + number > bk->entries ||
                cur_len > 32)
                return MEDIA_ECORRUPT;
            for (i = 0; i < number; i++)
                lens[cur_entry + i] =
                    (unsigned char)cur_len;
            cur_entry += number;
            cur_len++;
        }
    }
    if (b->eof)
        return MEDIA_ECORRUPT;
    for (i = 0; i < bk->entries; i++) {
        if (lens[i]) {
            used++;
            single_entry = i;
            kraft += ldexp(1.0, -lens[i]);
        }
    }
    if (used == 0)
        return MEDIA_ECORRUPT;
    if (used == 1)
        bk->single = single_entry;
    if (used > 1 && kraft > 1.0 + 1e-9)
        return MEDIA_ECORRUPT; /* overspecified */
    if (used > 1 && kraft < 1.0 - 1e-9)
        return MEDIA_ECORRUPT; /* underspecified */
    bk->root = vnode_new(v);
    if (bk->root < 0)
        return MEDIA_EUNSUPPORTED;
    if (used > 1) {
        for (i = 0; i < bk->entries; i++) {
            if (lens[i] &&
                vtrie_insert(v, bk->root, 0, lens[i],
                             i) != 0)
                return MEDIA_ECORRUPT;
        }
    }
    bk->lookup_type = (int)vb_read(b, 4);
    if (bk->lookup_type > 2)
        return MEDIA_ECORRUPT;
    if (bk->lookup_type > 0) {
        int value_bits, nvals;
        bk->minv = vb_float32(vb_read(b, 32));
        bk->delta = vb_float32(vb_read(b, 32));
        value_bits = (int)vb_read(b, 4) + 1;
        bk->seq = (int)vb_read(b, 1);
        if (bk->lookup_type == 1) {
            int vals = 1;
            /* greatest vals with vals^dims <= entries */
            for (;;) {
                double p = 1;
                int j, over = 0;
                for (j = 0; j < bk->dims; j++) {
                    p *= (vals + 1);
                    if (p > bk->entries) {
                        over = 1;
                        break;
                    }
                }
                if (over)
                    break;
                vals++;
            }
            nvals = vals;
        } else {
            long long nv = (long long)bk->entries *
                           bk->dims;
            if (nv > VORB_MAX_MULT)
                return MEDIA_EUNSUPPORTED;
            nvals = (int)nv;
        }
        if (v->nmult + nvals > VORB_MAX_MULT)
            return MEDIA_EUNSUPPORTED;
        bk->mult_off = v->nmult;
        for (i = 0; i < nvals; i++)
            g_mult[v->nmult++] =
                (unsigned short)vb_read(b, value_bits);
        bk->lookup_values = nvals;
    }
    if (bk->single >= 0)
        bk->root = lens[single_entry]; /* codeword
                                          length */
    if (b->eof)
        return MEDIA_ECORRUPT;
    return 0;
}

/* ---------- floors ---------- */
static int vparse_floor(struct vorbis *v, struct vbits *b,
                        struct vfloor *fl)
{
    int i, j;
    memset(fl, 0, sizeof *fl);
    fl->type = (int)vb_read(b, 16);
    if (fl->type == 0) {
        fl->order = (int)vb_read(b, 8);
        fl->rate = (int)vb_read(b, 16);
        fl->bark_size = (int)vb_read(b, 16);
        fl->amp_bits = (int)vb_read(b, 6);
        fl->amp_off = (int)vb_read(b, 8);
        fl->nbooks = (int)vb_read(b, 4) + 1;
        for (i = 0; i < fl->nbooks; i++) {
            fl->book_list[i] = (int)vb_read(b, 8);
            if (fl->book_list[i] >= v->nbooks)
                return MEDIA_ECORRUPT;
        }
        if (fl->order < 1 || fl->rate < 1 ||
            fl->bark_size < 1 || fl->amp_bits < 1)
            return MEDIA_ECORRUPT;
    } else if (fl->type == 1) {
        int max_class = -1, offset; /* partitions=0:
           no class configs follow (LFE floor) */
        fl->partitions = (int)vb_read(b, 5);
        for (i = 0; i < fl->partitions; i++) {
            fl->partition_class[i] = (int)vb_read(b, 4);
            if (fl->partition_class[i] > max_class)
                max_class = fl->partition_class[i];
        }
        for (i = 0; i <= max_class; i++) {
            fl->class_dims[i] = (int)vb_read(b, 3) + 1;
            fl->class_sub[i] = (int)vb_read(b, 2);
            if (fl->class_sub[i]) {
                fl->class_master[i] = (int)vb_read(b, 8);
                if (fl->class_master[i] >= v->nbooks)
                    return MEDIA_ECORRUPT;
            } else {
                fl->class_master[i] = -1;
            }
            for (j = 0; j < (1 << fl->class_sub[i]); j++) {
                fl->subclass_books[i][j] =
                    (int)vb_read(b, 8) - 1;
                if (fl->subclass_books[i][j] >=
                    v->nbooks)
                    return MEDIA_ECORRUPT;
            }
        }
        fl->multiplier = (int)vb_read(b, 2) + 1;
        fl->rangebits = (int)vb_read(b, 4);
        fl->X[0] = 0;
        fl->X[1] = 1 << fl->rangebits;
        offset = 2;
        for (i = 0; i < fl->partitions; i++) {
            int cls = fl->partition_class[i];
            for (j = 0; j < fl->class_dims[cls]; j++) {
                if (offset >= 256)
                    return MEDIA_ECORRUPT;
                fl->X[offset++] =
                    (int)vb_read(b, fl->rangebits);
            }
        }
        fl->values = offset;
    } else {
        return MEDIA_ECORRUPT;
    }
    if (b->eof)
        return MEDIA_ECORRUPT;
    return 0;
}
static int vrender_point(int x0, int y0, int x1, int y1,
                         int x)
{
    int dy = y1 - y0, adx = x1 - x0;
    int ady = dy < 0 ? -dy : dy;
    int off;
    if (adx == 0)
        return y0;
    off = ady * (x - x0) / adx;
    return dy < 0 ? y0 - off : y0 + off;
}
static void vrender_line(int x0, int y0, int x1, int y1,
                         int *vec)
{
    int dy = y1 - y0, adx = x1 - x0;
    int ady = dy < 0 ? -dy : dy;
    int base, sy, err = 0, y = y0, x;
    if (adx <= 0) {
        if (adx == 0)
            vec[x0] = y0;
        return;
    }
    base = dy / adx;
    sy = dy < 0 ? base - 1 : base + 1;
    ady -= (base < 0 ? -base : base) * adx;
    vec[x0] = y0;
    for (x = x0 + 1; x < x1; x++) {
        err += ady;
        if (err >= adx) {
            err -= adx;
            y += sy;
        } else {
            y += base;
        }
        vec[x] = y;
    }
}
/* Decode one floor into curve[0..n-1].
   Returns 1 used, 0 unused (silent channel). */
static int vdecode_floor1(struct vorbis *v,
                          struct vbits *b,
                          const struct vfloor *fl,
                          int n, float *curve)
{
    static const int ranges[4] = {256, 128, 86, 64};
    int Y[256], finalY[256], step2[256];
    int order_idx[256] = {0};
    static int vec[8192];
    int range, i, j, offset;
    if (!vb_read(b, 1))
        return 0;
    range = ranges[fl->multiplier - 1];
    Y[0] = (int)vb_read(b, vb_ilog(range - 1));
    Y[1] = (int)vb_read(b, vb_ilog(range - 1));
    offset = 2;
    for (i = 0; i < fl->partitions; i++) {
        int cls = fl->partition_class[i];
        int cdim = fl->class_dims[cls];
        int cbits = fl->class_sub[cls];
        int cval = 0, csub = (1 << cbits) - 1;
        if (cbits > 0) {
            cval = vbook_decode(v, b,
                       &v->books[fl->class_master[cls]]);
            if (cval < 0)
                cval = 0;
        }
        for (j = 0; j < cdim; j++) {
            int book = fl->subclass_books[cls]
                                         [cval & csub];
            cval >>= cbits;
            if (book >= 0) {
                int e = vbook_decode(v, b,
                                     &v->books[book]);
                Y[offset + j] = e < 0 ? 0 : e;
            } else {
                Y[offset + j] = 0;
            }
        }
        offset += cdim;
    }
    /* step 1: amplitude value synthesis */
    finalY[0] = Y[0];
    finalY[1] = Y[1];
    step2[0] = step2[1] = 1;
    for (i = 2; i < fl->values; i++) {
        int low = -1, high = -1, predicted, val;
        int highroom, lowroom, room;
        for (j = 0; j < i; j++) {
            if (fl->X[j] < fl->X[i] &&
                (low < 0 || fl->X[j] > fl->X[low]))
                low = j;
            if (fl->X[j] > fl->X[i] &&
                (high < 0 || fl->X[j] < fl->X[high]))
                high = j;
        }
        predicted = vrender_point(fl->X[low], finalY[low],
                                  fl->X[high], finalY[high],
                                  fl->X[i]);
        val = Y[i];
        highroom = range - predicted;
        lowroom = predicted;
        room = (highroom < lowroom ? highroom
                                   : lowroom) * 2;
        if (val != 0) {
            step2[low] = step2[high] = step2[i] = 1;
            if (val >= room) {
                if (highroom > lowroom)
                    finalY[i] = val - lowroom + predicted;
                else
                    finalY[i] = predicted - val +
                                highroom - 1;
            } else if (val & 1) {
                finalY[i] = predicted - (val + 1) / 2;
            } else {
                finalY[i] = predicted + val / 2;
            }
        } else {
            step2[i] = 0;
            finalY[i] = predicted;
        }
    }
    /* step 2: curve synthesis, X ascending */
    for (i = 0; i < fl->values; i++)
        order_idx[i] = i;
    for (i = 1; i < fl->values; i++) {
        int t = order_idx[i];
        for (j = i - 1; j >= 0 &&
             fl->X[order_idx[j]] > fl->X[t]; j--)
            order_idx[j + 1] = order_idx[j];
        order_idx[j + 1] = t;
    }
    {
        int hx = 0, lx = 0;
        int ly = finalY[order_idx[0]] * fl->multiplier;
        int hy = ly;
        for (i = 1; i < fl->values; i++) {
            int idx = order_idx[i];
            if (step2[idx]) {
                hy = finalY[idx] * fl->multiplier;
                hx = fl->X[idx];
                if (hx > n)
                    hx = n;
                if (hx > lx)
                    vrender_line(lx, ly, hx, hy, vec);
                else if (hx == lx)
                    vec[hx] = hy;
                lx = hx;
                ly = hy;
                if (lx >= n)
                    break;
            }
        }
        if (lx < n)
            vrender_line(lx, ly, n, hy, vec);
    }
    for (i = 0; i < n; i++) {
        int y = vec[i];
        if (y < 0) y = 0;
        if (y > 256) y = 256;
        curve[i] = g_invdb[y];
    }
    return 1;
}
static double vbark(double x)
{
    return 13.1 * atan(0.00074 * x) +
           2.24 * atan(1.85e-8 * x * x) + 0.0001 * x;
}
static int vdecode_floor0(struct vorbis *v,
                          struct vbits *b,
                          const struct vfloor *fl,
                          int n, float *curve)
{
    static float coeff[256];
    int amplitude, booknumber, got = 0, i;
    const struct vbook *bk;
    amplitude = (int)vb_read(b, fl->amp_bits);
    if (amplitude == 0)
        return 0;
    booknumber = (int)vb_read(b, vb_ilog(fl->nbooks));
    if (booknumber >= fl->nbooks)
        return 0;
    bk = &v->books[fl->book_list[booknumber]];
    if (bk->lookup_type == 0)
        return 0;
    {
        float last = 0;
        while (got < fl->order) {
            float vec[256];
            int e = vbook_decode(v, b, bk);
            if (e < 0)
                break;
            vbook_vector(bk, e, vec);
            /* spec: add the previous vector's last
               scalar to every scalar of this vector,
               then last becomes this vector's last */
            for (i = 0; i < bk->dims && got < fl->order;
                 i++)
                coeff[got++] = vec[i] + last;
            if (bk->dims > 0)
                last = vec[bk->dims - 1] + last;
            if (b->eof)
                break;
        }
        while (got < fl->order)
            coeff[got++] = 0;
    }
    {
        double bark_rate = vbark(fl->rate / 2.0);
        double amp = amplitude * (double)fl->amp_off /
                     ((1 << fl->amp_bits) - 1);
        int prev_map = -1;
        double prev_val = 0;
        for (i = 0; i < n; i++) {
            int map = (int)(vbark(fl->rate * (double)i /
                                  (2.0 * n)) *
                            fl->bark_size / bark_rate);
            double omega, p, q, val;
            int j;
            if (map > fl->bark_size - 1)
                map = fl->bark_size - 1;
            if (map == prev_map) {
                curve[i] = (float)prev_val;
                continue;
            }
            omega = 3.141592653589793 * map /
                    fl->bark_size;
            if (fl->order & 1) {
                p = 1.0 - cos(omega) * cos(omega);
                for (j = 0; j <= (fl->order - 3) / 2; j++) {
                    double d = cos(coeff[2 * j + 1]) -
                               cos(omega);
                    p *= 4.0 * d * d;
                }
                q = 0.25;
                for (j = 0; j <= (fl->order - 1) / 2; j++) {
                    double d = cos(coeff[2 * j]) -
                               cos(omega);
                    q *= 4.0 * d * d;
                }
            } else {
                p = (1.0 - cos(omega)) / 2.0;
                for (j = 0; j <= (fl->order - 2) / 2; j++) {
                    double d = cos(coeff[2 * j + 1]) -
                               cos(omega);
                    p *= 4.0 * d * d;
                }
                q = (1.0 + cos(omega)) / 2.0;
                for (j = 0; j <= (fl->order - 2) / 2; j++) {
                    double d = cos(coeff[2 * j]) -
                               cos(omega);
                    q *= 4.0 * d * d;
                }
            }
            val = exp(0.11512925 *
                      (amp / sqrt(p + q) - fl->amp_off));
            curve[i] = (float)val;
            prev_map = map;
            prev_val = val;
        }
    }
    return 1;
}

/* ---------- residues ---------- */
static int vparse_residue(struct vorbis *v,
                          struct vbits *b,
                          struct vresidue *rs)
{
    int i, j;
    memset(rs, 0, sizeof *rs);
    rs->type = (int)vb_read(b, 16);
    if (rs->type > 2)
        return MEDIA_ECORRUPT;
    rs->begin = (int)vb_read(b, 24);
    rs->end = (int)vb_read(b, 24);
    rs->part_size = (int)vb_read(b, 24) + 1;
    rs->classifications = (int)vb_read(b, 6) + 1;
    rs->classbook = (int)vb_read(b, 8);
    if (rs->classbook >= v->nbooks)
        return MEDIA_ECORRUPT;
    for (i = 0; i < rs->classifications; i++) {
        int low = (int)vb_read(b, 3);
        int high = 0;
        if (vb_read(b, 1))
            high = (int)vb_read(b, 5);
        rs->cascade[i] = high * 8 + low;
    }
    for (i = 0; i < rs->classifications; i++) {
        for (j = 0; j < 8; j++) {
            if (rs->cascade[i] & (1 << j)) {
                int book = (int)vb_read(b, 8);
                if (book >= v->nbooks)
                    return MEDIA_ECORRUPT;
                rs->books[i][j] = (short)book;
            } else {
                rs->books[i][j] = -1;
            }
        }
    }
    if (b->eof)
        return MEDIA_ECORRUPT;
    return 0;
}
/* Decode one partition (part_size scalars) of residue
   type 0/1 into vec at offset, accumulating. */
static void vresidue_partition(struct vorbis *v,
                               struct vbits *b,
                               const struct vresidue *rs,
                               int book, float *vec,
                               int offset)
{
    const struct vbook *bk = &v->books[book];
    int dims, i, j;
    if (bk->lookup_type == 0)
        return;
    dims = bk->dims;
    if (rs->type == 0) {
        int step = rs->part_size / dims;
        for (i = 0; i < step; i++) {
            float tmp[256];
            int e = vbook_decode(v, b, bk);
            if (e < 0)
                return;
            vbook_vector(bk, e, tmp);
            for (j = 0; j < dims; j++)
                vec[offset + i + j * step] += tmp[j];
        }
    } else {
        int done = 0;
        while (done < rs->part_size) {
            float tmp[256];
            int e = vbook_decode(v, b, bk);
            if (e < 0)
                return;
            vbook_vector(bk, e, tmp);
            for (j = 0; j < dims &&
                 done < rs->part_size; j++)
                vec[offset + done++] += tmp[j];
        }
    }
}
/* vecs[j] length n (n/2, or ch*n/2 interleaved for
   residue 2 with nvec=1); do_not_decode[j] flags. */
static void vdecode_residue(struct vorbis *v,
                            struct vbits *b,
                            const struct vresidue *rs,
                            float **vecs, int nvec, int n,
                            const int *do_not_decode)
{
    int classwords = v->books[rs->classbook].dims;
    int n_to_read = rs->end - rs->begin;
    int partitions, pass, pcount, i, j;
    if (n_to_read > n)
        n_to_read = n;
    if (n_to_read <= 0)
        return;
    partitions = n_to_read / rs->part_size;
    if (partitions <= 0)
        return;
    if (nvec * partitions > 32768)
        return;
    for (pass = 0; pass < 8; pass++) {
        pcount = 0;
        while (pcount < partitions) {
            if (pass == 0) {
                for (j = 0; j < nvec; j++) {
                    if (!do_not_decode[j]) {
                        int temp = vbook_decode(v, b,
                            &v->books[rs->classbook]);
                        if (temp < 0)
                            temp = 0;
                        for (i = classwords - 1;
                             i >= 0; i--) {
                            if (pcount + i < partitions)
                                g_classif[j * partitions +
                                          pcount + i] =
                                    (short)(temp %
                                        rs->classifications);
                            temp /= rs->classifications;
                        }
                    }
                }
            }
            for (i = 0; i < classwords &&
                 pcount < partitions; i++, pcount++) {
                for (j = 0; j < nvec; j++) {
                    int vqclass, vqbook;
                    if (do_not_decode[j])
                        continue;
                    vqclass = g_classif[j * partitions +
                                        pcount];
                    if (vqclass >= rs->classifications)
                        continue;
                    vqbook = rs->books[vqclass][pass];
                    if (vqbook >= 0)
                        vresidue_partition(v, b, rs,
                            vqbook, vecs[j],
                            rs->begin +
                            pcount * rs->part_size);
                }
            }
            if (b->eof)
                return;
        }
    }
}

/* ---------- mappings / modes / headers ---------- */
static int vparse_mapping(struct vorbis *v,
                          struct vbits *b,
                          struct vmapping *mp)
{
    int type, i;
    memset(mp, 0, sizeof *mp);
    type = (int)vb_read(b, 16);
    if (type != 0)
        return MEDIA_ECORRUPT;
    mp->submaps = vb_read(b, 1) ? (int)vb_read(b, 4) + 1
                                : 1;
    if (vb_read(b, 1)) {
        mp->coupling_steps = (int)vb_read(b, 8) + 1;
        for (i = 0; i < mp->coupling_steps; i++) {
            mp->mag[i] = (unsigned char)vb_read(b,
                vb_ilog(v->channels - 1));
            mp->ang[i] = (unsigned char)vb_read(b,
                vb_ilog(v->channels - 1));
            if (mp->mag[i] == mp->ang[i] ||
                mp->mag[i] >= v->channels ||
                mp->ang[i] >= v->channels)
                return MEDIA_ECORRUPT;
        }
    }
    if (vb_read(b, 2) != 0)
        return MEDIA_ECORRUPT;
    if (mp->submaps > 1) {
        for (i = 0; i < v->channels; i++) {
            mp->mux[i] = (unsigned char)vb_read(b, 4);
            if (mp->mux[i] >= mp->submaps)
                return MEDIA_ECORRUPT;
        }
    }
    for (i = 0; i < mp->submaps; i++) {
        (void)vb_read(b, 8); /* time placeholder */
        mp->sub_floor[i] = (unsigned char)vb_read(b, 8);
        if (mp->sub_floor[i] >= v->nfloors)
            return MEDIA_ECORRUPT;
        mp->sub_res[i] = (unsigned char)vb_read(b, 8);
        if (mp->sub_res[i] >= v->nresidues)
            return MEDIA_ECORRUPT;
    }
    if (b->eof)
        return MEDIA_ECORRUPT;
    return 0;
}
static int vparse_id(struct vorbis *v,
                     const unsigned char *pkt, int len)
{
    struct vbits b;
    unsigned version;
    int bs0e, bs1e;
    if (len < 30 || pkt[0] != 1 ||
        memcmp(pkt + 1, "vorbis", 6))
        return MEDIA_ECORRUPT;
    vb_init(&b, pkt + 7, len - 7);
    version = vb_read(&b, 32);
    v->channels = (int)vb_read(&b, 8);
    v->rate = (int)vb_read(&b, 32);
    (void)vb_read(&b, 32); /* bitrate max */
    (void)vb_read(&b, 32); /* nominal */
    (void)vb_read(&b, 32); /* min */
    bs0e = (int)vb_read(&b, 4);
    bs1e = (int)vb_read(&b, 4);
    if (version != 0 || v->channels < 1 ||
        v->rate < 1 || !vb_read(&b, 1))
        return MEDIA_ECORRUPT;
    if (v->channels > VORB_MAX_CH)
        return MEDIA_EUNSUPPORTED;
    if (bs0e < 6 || bs0e > 13 || bs1e < 6 || bs1e > 13 ||
        bs0e > bs1e)
        return MEDIA_ECORRUPT;
    v->bs0 = 1 << bs0e;
    v->bs1 = 1 << bs1e;
    return 0;
}
static int vparse_setup(struct vorbis *v,
                        const unsigned char *pkt, int len)
{
    struct vbits b;
    int i, count, rc;
    if (len < 7 || pkt[0] != 5 ||
        memcmp(pkt + 1, "vorbis", 6))
        return MEDIA_ECORRUPT;
    vb_init(&b, pkt + 7, len - 7);
    v->nnodes = 0;
    v->nmult = 0;
    v->nbooks = (int)vb_read(&b, 8) + 1;
    for (i = 0; i < v->nbooks; i++) {
        rc = vparse_codebook(v, &b, &v->books[i]);
        if (rc)
            return rc;
    }
    count = (int)vb_read(&b, 6) + 1; /* time transforms */
    for (i = 0; i < count; i++)
        if (vb_read(&b, 16) != 0)
            return MEDIA_ECORRUPT;
    v->nfloors = (int)vb_read(&b, 6) + 1;
    for (i = 0; i < v->nfloors; i++) {
        rc = vparse_floor(v, &b, &v->floors[i]);
        if (rc)
            return rc;
    }
    v->nresidues = (int)vb_read(&b, 6) + 1;
    for (i = 0; i < v->nresidues; i++) {
        rc = vparse_residue(v, &b, &v->residues[i]);
        if (rc)
            return rc;
    }
    v->nmappings = (int)vb_read(&b, 6) + 1;
    for (i = 0; i < v->nmappings; i++) {
        rc = vparse_mapping(v, &b, &v->mappings[i]);
        if (rc)
            return rc;
    }
    v->nmodes = (int)vb_read(&b, 6) + 1;
    for (i = 0; i < v->nmodes; i++) {
        v->modes[i].blockflag = (int)vb_read(&b, 1);
        if (vb_read(&b, 16) != 0 || /* window type */
            vb_read(&b, 16) != 0)   /* transform type */
            return MEDIA_ECORRUPT;
        v->modes[i].mapping = (int)vb_read(&b, 8);
        if (v->modes[i].mapping >= v->nmappings)
            return MEDIA_ECORRUPT;
    }
    if (!vb_read(&b, 1) || b.eof)
        return MEDIA_ECORRUPT;
    return 0;
}

/* ---------- IMDCT (FFT form) + window ---------- */
static double g_fft_re[VORB_MAX_BS];
static double g_fft_im[VORB_MAX_BS];
/* in[0..n/2-1] spectrum -> out[0..n-1] time domain,
   x[i] = sum_k X[k] cos(pi/(n/2) *
   (i + (n/2+1)/2) (k+1/2)) - the Vorbis spectrum
   is normalised so the IMDCT is unscaled (verified
   against libvorbis across block sizes) */
static void vimdct(const float *in, int n, float *out)
{
    int m = n / 2, i, j, len;
    const double pi = 3.141592653589793;
    for (i = 0; i < n; i++) {
        if (i < m) {
            double ph = pi * (m + 1) * (2 * i + 1) /
                        (4.0 * m);
            g_fft_re[i] = in[i] * cos(ph);
            g_fft_im[i] = in[i] * sin(ph);
        } else {
            g_fft_re[i] = 0;
            g_fft_im[i] = 0;
        }
    }
    /* iterative FFT, +j exponent (inverse DFT, no
       scale): bit-reverse then butterflies */
    for (i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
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
    for (len = 2; len <= n; len <<= 1) {
        double ang = 2.0 * pi / len;
        double wr = cos(ang), wi = sin(ang);
        int half = len / 2, base;
        for (base = 0; base < n; base += len) {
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
    for (i = 0; i < n; i++) {
        double ph = pi * i / n;
        out[i] = (float)(g_fft_re[i] * cos(ph) -
                         g_fft_im[i] * sin(ph));
    }
}
static float g_win[VORB_MAX_BS];
static void vwindow(struct vorbis *v, int n,
                    int prev_flag, int next_flag)
{
    const double pi = 3.141592653589793;
    int center = n / 2, i;
    int left_start, left_end, left_n;
    int right_start, right_end, right_n;
    if (n == v->bs1 && !prev_flag) {
        left_start = n / 4 - v->bs0 / 4;
        left_end = n / 4 + v->bs0 / 4;
        left_n = v->bs0 / 2;
    } else {
        left_start = 0;
        left_end = center;
        left_n = n / 2;
    }
    if (n == v->bs1 && !next_flag) {
        right_start = 3 * n / 4 - v->bs0 / 4;
        right_end = 3 * n / 4 + v->bs0 / 4;
        right_n = v->bs0 / 2;
    } else {
        right_start = center;
        right_end = n;
        right_n = n / 2;
    }
    for (i = 0; i < n; i++) {
        double w;
        if (i < left_start)
            w = 0;
        else if (i < left_end) {
            double s = sin((i - left_start + 0.5) /
                           left_n * pi / 2.0);
            w = sin(pi / 2.0 * s * s);
        } else if (i < right_start) {
            w = 1.0;
        } else if (i < right_end) {
            double s = sin((i - right_start + 0.5) /
                           right_n * pi / 2.0 + pi / 2.0);
            w = sin(pi / 2.0 * s * s);
        } else {
            w = 0;
        }
        g_win[i] = (float)w;
    }
}

/* ---------- audio packet decode ---------- */
static float g_res2[VORB_MAX_CH * (VORB_MAX_BS / 2)];
static float g_cur[VORB_MAX_BS];
/* Decode one audio packet. Mono samples (native rate)
   go to the resampler; returns native samples fed
   (0 for the priming first packet), or MEDIA_E*. */
static int vdecode_packet(struct vorbis *v,
                          const unsigned char *pkt, int len,
                          struct vresamp *rs, long limit,
                          long *fed)
{
    struct vbits b;
    const struct vmode *mode;
    const struct vmapping *mp;
    int mode_no, n, half, prev_flag = 1, next_flag = 1;
    int ch, i, j, s;
    int no_residue[VORB_MAX_CH];
    vb_init(&b, pkt, len);
    if (vb_read(&b, 1) != 0)
        return MEDIA_ECORRUPT; /* not an audio packet */
    mode_no = (int)vb_read(&b, vb_ilog(v->nmodes - 1));
    if (mode_no >= v->nmodes)
        return MEDIA_ECORRUPT;
    mode = &v->modes[mode_no];
    mp = &v->mappings[mode->mapping];
    n = mode->blockflag ? v->bs1 : v->bs0;
    half = n / 2;
    if (mode->blockflag) {
        prev_flag = (int)vb_read(&b, 1);
        next_flag = (int)vb_read(&b, 1);
    }
    for (ch = 0; ch < v->channels; ch++) {
        const struct vfloor *fl =
            &v->floors[mp->sub_floor[mp->mux[ch]]];
        int used;
        if (fl->type == 1)
            used = vdecode_floor1(v, &b, fl, half,
                                  g_floor[ch]);
        else
            used = vdecode_floor0(v, &b, fl, half,
                                  g_floor[ch]);
        no_residue[ch] = !used;
        for (i = 0; i < half; i++)
            g_res[ch][i] = 0;
    }
    /* coupling propagation of no_residue */
    for (i = mp->coupling_steps - 1; i >= 0; i--) {
        if (!no_residue[mp->mag[i]] ||
            !no_residue[mp->ang[i]]) {
            no_residue[mp->mag[i]] = 0;
            no_residue[mp->ang[i]] = 0;
        }
    }
    for (s = 0; s < mp->submaps; s++) {
        const struct vresidue *r =
            &v->residues[mp->sub_res[s]];
        float *vecs[VORB_MAX_CH];
        int dnd[VORB_MAX_CH], nvec = 0;
        int chans[VORB_MAX_CH];
        for (ch = 0; ch < v->channels; ch++) {
            if (mp->mux[ch] == s) {
                chans[nvec] = ch;
                dnd[nvec] = no_residue[ch];
                vecs[nvec] = g_res[ch];
                nvec++;
            }
        }
        if (nvec == 0)
            continue;
        if (r->type == 2) {
            int any = 0;
            float *one = g_res2;
            int dnd1;
            for (j = 0; j < nvec; j++)
                if (!dnd[j])
                    any = 1;
            for (i = 0; i < nvec * half; i++)
                g_res2[i] = 0;
            dnd1 = !any;
            vdecode_residue(v, &b, r, &one, 1,
                            nvec * half, &dnd1);
            for (j = 0; j < nvec; j++)
                for (i = 0; i < half; i++)
                    g_res[chans[j]][i] =
                        g_res2[i * nvec + j];
        } else {
            vdecode_residue(v, &b, r, vecs, nvec, half,
                            dnd);
        }
    }
    /* inverse coupling, reverse step order */
    for (i = mp->coupling_steps - 1; i >= 0; i--) {
        float *M = g_res[mp->mag[i]];
        float *A = g_res[mp->ang[i]];
        for (j = 0; j < half; j++) {
            float m = M[j], a = A[j];
            if (m > 0 && a > 0) {
                A[j] = m - a;
            } else if (m > 0 && a <= 0) {
                M[j] = m + a;
                A[j] = m;
            } else if (m <= 0 && a > 0) {
                A[j] = m + a;
            } else {
                M[j] = m - a;
                A[j] = m;
            }
        }
    }
    /* dot product, IMDCT, window, overlap */
    vwindow(v, n, prev_flag, next_flag);
    {
        static float mono[VORB_MAX_BS];
        int out_len = 0;
        /* zero the whole buffer: long->short overlap
           returns prev/4+cur/4 > cur blocksize */
        for (i = 0; i < VORB_MAX_BS; i++)
            mono[i] = 0;
        for (ch = 0; ch < v->channels; ch++) {
            for (i = 0; i < half; i++)
                g_res[ch][i] *= g_floor[ch][i];
            vimdct(g_res[ch], n, g_cur);
            for (i = 0; i < n; i++)
                g_cur[i] *= g_win[i];
            if (v->prev_valid) {
                int L = v->prev_n / 4 + n / 4;
                for (i = 0; i < L; i++) {
                    float sum = 0;
                    int pi_ = v->prev_n / 2 + i;
                    int ci = n / 2 - L + i;
                    if (pi_ < v->prev_n)
                        sum += v->prev[ch][pi_];
                    if (ci >= 0 && ci < n)
                        sum += g_cur[ci];
                    mono[i] += sum / v->channels;
                }
                out_len = L;
            }
            for (i = 0; i < n; i++)
                v->prev[ch][i] = g_cur[i];
        }
        v->prev_n = n;
        if (!v->prev_valid) {
            v->prev_valid = 1;
            return 0; /* priming packet */
        }
        for (i = 0; i < out_len; i++) {
            if (limit >= 0 && *fed >= limit)
                break;
            vrs_feed(rs, mono[i]);
            (*fed)++;
        }
        return out_len;
    }
}

/* ---------- Ogg-Vorbis whole file ---------- */
static unsigned vogg_rd32le(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}
struct vogg {
    long final_granule;
    int headers;      /* header packets seen */
};
/* One page walk. decode==0: headers + granule only.
   decode!=0: audio packets decoded into rs (limit =
   granule sample cap, -1 = none; fed counts native
   samples fed). The setup is (re)parsed each walk. */
static int vogg_walk(const unsigned char *d, int len,
                     struct vorbis *v, struct vogg *og,
                     struct vresamp *rs, long limit,
                     long *fed)
{
    int pos = 0, serial = -1, pkt_index = 0, pkt_len = 0;
    og->final_granule = -1;
    og->headers = 0;
    while (pos + 27 <= len) {
        const unsigned char *pg = d + pos;
        int nseg, i, body_len = 0, htype, off = 0;
        long granule;
        const unsigned char *segs, *body;
        if (memcmp(pg, "OggS", 4) || pg[4] != 0)
            return og->headers >= 3 ? 0 : MEDIA_EUNKNOWN;
        htype = pg[5];
        granule = (long)(vogg_rd32le(pg + 6) |
                  ((unsigned long long)vogg_rd32le(pg + 10)
                   << 32));
        if (pg[13] & 0x80)
            granule = -1;
        nseg = pg[26];
        if (pos + 27 + nseg > len)
            break;
        segs = pg + 27;
        for (i = 0; i < nseg; i++)
            body_len += segs[i];
        if (pos + 27 + nseg + body_len > len)
            body_len = len - (pos + 27 + nseg);
        body = segs + nseg;
        if (serial < 0)
            serial = (int)vogg_rd32le(pg + 14);
        if ((int)vogg_rd32le(pg + 14) == serial) {
            if (!(htype & 1))
                pkt_len = 0;
            for (i = 0; i < nseg && off < body_len; i++) {
                int take = segs[i];
                if (take > body_len - off)
                    take = body_len - off;
                if (pkt_len + take > VORB_MAX_PKT)
                    return MEDIA_ECORRUPT;
                memcpy(g_pkt + pkt_len, body + off,
                       (unsigned)take);
                pkt_len += take;
                off += segs[i];
                if (segs[i] < 255) {
                    int rc = 0;
                    if (pkt_index == 0)
                        rc = vparse_id(v, g_pkt, pkt_len);
                    else if (pkt_index == 1) {
                        if (pkt_len < 7 || g_pkt[0] != 3 ||
                            memcmp(g_pkt + 1, "vorbis", 6))
                            rc = MEDIA_ECORRUPT;
                    } else if (pkt_index == 2)
                        rc = vparse_setup(v, g_pkt,
                                          pkt_len);
                    else if (rs && pkt_len > 0)
                        rc = vdecode_packet(v, g_pkt,
                                            pkt_len, rs,
                                            limit, fed);
                    if (rc < 0 && pkt_index < 3)
                        return rc;
                    if (pkt_index < 3)
                        og->headers++;
                    pkt_index++;
                    pkt_len = 0;
                }
            }
            if (granule >= 0 && pkt_index > 3)
                og->final_granule = granule;
            if (htype & 4)
                break; /* EOS: first stream only */
        }
        pos += 27 + nseg + body_len;
    }
    return og->headers >= 3 ? 0 : MEDIA_ECORRUPT;
}
int media_decode_vorbis_ogg(const unsigned char *data,
                            int len, short *out, int cap,
                            int out_rate,
                            struct media_info *info)
{
    struct vorbis *v = &g_vorb;
    struct vogg og;
    struct vresamp rs;
    long fed = 0, total;
    int rc;
    vorb_init_tables();
    v->prev_valid = 0;
    rc = vogg_walk(data, len, v, &og, 0, -1, &fed);
    if (rc)
        return rc;
    total = og.final_granule;
    if (info) {
        info->fmt = MEDIA_FMT_VORBIS;
        info->rate = v->rate;
        info->channels = v->channels;
        info->frames = total > 0 ? (int)total : 0;
        info->dur_ms = total > 0
            ? (int)(total * 1000 / v->rate) : 0;
    }
    if (!out)
        return 0;
    vrs_init(&rs, v->rate, out_rate, out, cap);
    v->prev_valid = 0;
    fed = 0;
    rc = vogg_walk(data, len, v, &og, &rs, total, &fed);
    if (rc)
        return rc;
    /* pad to the granule length when the packet
       sequence ends short (encoder tail) */
    while (total > 0 && fed < total && rs.n < cap) {
        vrs_feed(&rs, 0);
        fed++;
    }
    if (info && total <= 0) {
        info->frames = (int)fed;
        info->dur_ms = (int)(fed * 1000 / v->rate);
    }
    return rs.n;
}

/* ---------- WebM A_VORBIS packet sequence ---------- */
/* CodecPrivate: Xiph-laced header block - byte 0 =
   header count - 1 (2), then laced sizes of the
   first two headers, then id/comment/setup. */
int media_decode_vorbis_packets(const unsigned char *src,
                                const struct media_pkt *pkts,
                                int npkts,
                                const unsigned char *priv,
                                int priv_len,
                                short *out, int cap,
                                int out_rate,
                                struct media_info *info)
{
    struct vorbis *v = &g_vorb;
    struct vresamp rs;
    const unsigned char *hp[3];
    int hlen[3], pos, i, rc;
    long fed = 0;
    vorb_init_tables();
    if (!priv || priv_len < 1 || priv[0] != 2)
        return MEDIA_ECORRUPT;
    pos = 1;
    for (i = 0; i < 2; i++) {
        int s = 0;
        while (pos < priv_len && priv[pos] == 255) {
            s += 255;
            pos++;
        }
        if (pos >= priv_len)
            return MEDIA_ECORRUPT;
        s += priv[pos++];
        hlen[i] = s;
    }
    hp[0] = priv + pos;
    hp[1] = hp[0] + hlen[0];
    hp[2] = hp[1] + hlen[1];
    hlen[2] = priv_len - (int)(hp[2] - priv);
    if (hlen[2] <= 0 || hp[1] > priv + priv_len)
        return MEDIA_ECORRUPT;
    rc = vparse_id(v, hp[0], hlen[0]);
    if (rc)
        return rc;
    if (hlen[1] < 7 || hp[1][0] != 3 ||
        memcmp(hp[1] + 1, "vorbis", 6))
        return MEDIA_ECORRUPT;
    rc = vparse_setup(v, hp[2], hlen[2]);
    if (rc)
        return rc;
    if (info) {
        info->fmt = MEDIA_FMT_VORBIS;
        info->rate = v->rate;
        info->channels = v->channels;
        info->frames = 0;
        info->dur_ms = 0;
    }
    if (!out)
        return 0;
    vrs_init(&rs, v->rate, out_rate, out, cap);
    v->prev_valid = 0;
    for (i = 0; i < npkts; i++) {
        long want = (long)pkts[i].time_ms * v->rate /
                    1000;
        /* place by timestamp like the Opus track:
           pad gaps, trim overlaps. The priming first
           packet produces nothing, so its timestamp
           is where output begins. */
        if (i > 0) {
            while (fed < want && rs.n < cap) {
                vrs_feed(&rs, 0);
                fed++;
            }
        } else {
            while (fed < want && rs.n < cap) {
                vrs_feed(&rs, 0);
                fed++;
            }
        }
        rc = vdecode_packet(v, src + pkts[i].off,
                            (int)pkts[i].len, &rs,
                            i + 1 < npkts
                              ? (long)pkts[i + 1].time_ms *
                                v->rate / 1000
                              : -1,
                            &fed);
        (void)rc;
    }
    if (info) {
        info->frames = (int)fed;
        info->dur_ms = (int)(fed * 1000 / v->rate);
    }
    return rs.n;
}
