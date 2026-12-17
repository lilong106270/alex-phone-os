/* pngdec.h - PNG decoder (ISO/IEC 15948) with a zlib/DEFLATE
   inflate (RFC 1950 / RFC 1951), written from the
   specifications for WEB-S2: the guest browser's <img>
   support (NET-S3 rendered images as [图] placeholders).
 *
 * Coverage: color types 0 (gray), 2 (RGB), 3 (palette),
 * 4 (gray+alpha), 6 (RGBA); bit depths 1/2/4/8/16 as the
 * color type allows (16-bit samples reduce to their high
 * byte, the usual display reduction); all five scanline
 * filters including Paeth; interlace method 0 and Adam7
 * (method 1); DEFLATE stored, fixed-Huffman and
 * dynamic-Huffman blocks. Chunk CRCs are verified and
 * mismatches counted (a bad IHDR CRC is fatal, the rest
 * are reported but decoding continues). Alpha is composited
 * over white. tRNS is ignored (palette/gray images render
 * opaque). Output is RGB565, the framebuffer's pixel format
 * family (the browser blit expands it back to 888).
 *
 * Size discipline: images over PNGDEC_MAX_W x PNGDEC_MAX_H,
 * or whose raw scanline data would exceed the scratch
 * buffer, are rejected with an error code - the caller
 * falls back to a placeholder, never a crash or OOM.
 *
 * Integer arithmetic only. The includer must typedef
 * u8/u16/u32 before including this header, and include it
 * exactly once. The same file is compiled by the host-side
 * test (tools/png_test.c) so the guest runs bit-identical
 * code to the one validated against Pillow on the host. */

/* ---------------- errors ---------------- */
#define PNGDEC_OK            0
#define PNGDEC_E_SIGNATURE   1 /* not a PNG */
#define PNGDEC_E_TRUNC       2 /* input ends early */
#define PNGDEC_E_FORMAT      3 /* bad chunk structure/IHDR */
#define PNGDEC_E_UNSUP       4 /* unsupported depth/type/method */
#define PNGDEC_E_TOOBIG      5 /* dimensions or raw size over cap */
#define PNGDEC_E_INFLATE     6 /* zlib/DEFLATE stream invalid */
#define PNGDEC_E_NOIDAT      7 /* no image data */
#define PNGDEC_E_FILTER      8 /* unknown scanline filter */
#define PNGDEC_E_CAP         9 /* caller pixel capacity too small */

#define PNGDEC_MAX_W 1024
#define PNGDEC_MAX_H 1024
/* worst case raw scanlines: 16-bit RGBA at the max size */
#define PNGDEC_RAW_MAX (PNGDEC_MAX_H * (1 + PNGDEC_MAX_W * 8) + 64)
/* gathered IDAT payload (the browser's fetch cap is 256K) */
#define PNGDEC_Z_MAX (384 * 1024)

typedef struct {
    int w, h;      /* image dimensions */
    int ct, bd;    /* source color type / bit depth */
    int crc_bad;   /* chunk CRC mismatches seen */
    int blocks;    /* DEFLATE blocks decoded (diagnostic) */
    int frames;    /* ANIM-S1: APNG frame count (1 = still) */
    int animated;  /* ANIM-S1: acTL before IDAT was present */
    int loop;      /* ANIM-S1: gifdec loop convention */
} pngdec_info;

static u8 pngdec_raw[PNGDEC_RAW_MAX];
static u8 pngdec_z[PNGDEC_Z_MAX];
static u8 pngdec_plte[256 * 3];

/* ---------------- CRC32 (PNG polynomial) ---------------- */
static u32 pngdec_crc_tab[256];
static int pngdec_crc_ready;
static void pngdec_crc_init(void)
{
    u32 i, c;
    int k;
    if (pngdec_crc_ready)
        return;
    for (i = 0; i < 256; i++) {
        c = i;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        pngdec_crc_tab[i] = c;
    }
    pngdec_crc_ready = 1;
}
static u32 pngdec_crc(const u8 *buf, int len)
{
    u32 c = 0xFFFFFFFFu;
    int i;
    pngdec_crc_init();
    for (i = 0; i < len; i++)
        c = pngdec_crc_tab[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- inflate (RFC 1951) ---------------- */
typedef struct {
    const u8 *data;
    int len;
    int pos;        /* byte position */
    u32 bitbuf;
    int bitcnt;
    int err;
    u8 *out;
    int outcap;
    int outlen;
    int blocks;
} inf_state;

static int inf_bits(inf_state *s, int need)
{
    u32 v;
    while (s->bitcnt < need) {
        if (s->pos >= s->len) {
            s->err = 1;
            return 0;
        }
        s->bitbuf |= (u32)s->data[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    v = s->bitbuf & ((1u << need) - 1u);
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return (int)v;
}

/* Huffman decode tables, puff-style: counts per code length
   plus symbols in canonical order. */
#define INF_MAX_SYM 288
static short inf_sym[INF_MAX_SYM];

static int inf_construct(const short *lengths, int n,
                         short *count /* [16] */)
{
    int len, sym, left;
    for (len = 0; len < 16; len++)
        count[len] = 0;
    for (sym = 0; sym < n; sym++)
        count[lengths[sym]]++;
    if (count[0] == n)
        return 0; /* no codes (only legal for an empty dist) */
    left = 1;
    for (len = 1; len < 16; len++) {
        left <<= 1;
        left -= count[len];
        if (left < 0)
            return -1; /* over-subscribed */
    }
    return left; /* >0: incomplete code */
}

static void inf_place(const short *lengths, int n,
                      const short *count, short *symbol)
{
    short offs[16];
    int len, sym;
    offs[1] = 0;
    for (len = 1; len < 15; len++)
        offs[len + 1] = offs[len] + count[len];
    for (sym = 0; sym < n; sym++)
        if (lengths[sym] != 0)
            symbol[offs[lengths[sym]]++] = (short)sym;
}

static int inf_decode(inf_state *s, const short *count,
                      const short *symbol)
{
    int len, code = 0, first = 0, index = 0;
    for (len = 1; len <= 15; len++) {
        code |= inf_bits(s, 1);
        if (s->err)
            return -1;
        if (code - first < count[len])
            return symbol[index + (code - first)];
        index += count[len];
        first = (first + count[len]) << 1;
        code <<= 1;
    }
    return -1;
}

static const short inf_lbase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const short inf_lext[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const short inf_dbase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
    6145, 8193, 12289, 16385, 24577
};
static const short inf_dext[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static int inf_codes(inf_state *s, const short *lcount,
                     const short *lsym, const short *dcount,
                     const short *dsym)
{
    int sym;
    for (;;) {
        sym = inf_decode(s, lcount, lsym);
        if (sym < 0 || s->err)
            return -1;
        if (sym < 256) { /* literal */
            if (s->outlen >= s->outcap)
                return -1;
            s->out[s->outlen++] = (u8)sym;
        } else if (sym == 256) {
            return 0; /* end of block */
        } else {
            int len, dist, dsym_i;
            sym -= 257;
            if (sym >= 29)
                return -1;
            len = inf_lbase[sym];
            if (inf_lext[sym])
                len += inf_bits(s, inf_lext[sym]);
            dsym_i = inf_decode(s, dcount, dsym);
            if (dsym_i < 0 || dsym_i >= 30 || s->err)
                return -1;
            dist = inf_dbase[dsym_i];
            if (inf_dext[dsym_i])
                dist += inf_bits(s, inf_dext[dsym_i]);
            if (dist > s->outlen)
                return -1;
            while (len--) {
                if (s->outlen >= s->outcap)
                    return -1;
                s->out[s->outlen] =
                    s->out[s->outlen - dist];
                s->outlen++;
            }
        }
        if (s->err)
            return -1;
    }
}

static int inf_fixed(inf_state *s)
{
    short lengths[288], lcount[16], dcount[16];
    static short lsym[288], dsym[32];
    int i, r;
    for (i = 0; i < 144; i++) lengths[i] = 8;
    for (; i < 256; i++) lengths[i] = 9;
    for (; i < 280; i++) lengths[i] = 7;
    for (; i < 288; i++) lengths[i] = 8;
    r = inf_construct(lengths, 288, lcount);
    if (r < 0)
        return -1;
    inf_place(lengths, 288, lcount, lsym);
    for (i = 0; i < 30; i++) lengths[i] = 5;
    r = inf_construct(lengths, 30, dcount);
    if (r < 0)
        return -1;
    inf_place(lengths, 30, dcount, dsym);
    return inf_codes(s, lcount, lsym, dcount, dsym);
}

static int inf_dynamic(inf_state *s)
{
    static const short order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13,
        2, 14, 1, 15
    };
    short lengths[288 + 32], lcount[16], dcount[16];
    static short lsym[288], dsym[32];
    short ccount[16];
    static short csym[19];
    int hlit, hdist, hclen, i, r, sym;
    hlit = inf_bits(s, 5) + 257;
    hdist = inf_bits(s, 5) + 1;
    hclen = inf_bits(s, 4) + 4;
    if (s->err || hlit > 288 || hdist > 32)
        return -1;
    for (i = 0; i < 19; i++)
        lengths[i] = 0;
    for (i = 0; i < hclen; i++)
        lengths[order[i]] = (short)inf_bits(s, 3);
    if (s->err)
        return -1;
    r = inf_construct(lengths, 19, ccount);
    if (r != 0)
        return -1; /* code-length code must be complete */
    inf_place(lengths, 19, ccount, csym);
    i = 0;
    while (i < hlit + hdist) {
        sym = inf_decode(s, ccount, csym);
        if (sym < 0 || s->err)
            return -1;
        if (sym < 16) {
            lengths[i++] = (short)sym;
        } else if (sym == 16) {
            short prev;
            int rep;
            if (i == 0)
                return -1;
            prev = lengths[i - 1];
            rep = 3 + inf_bits(s, 2);
            while (rep-- > 0) {
                if (i >= hlit + hdist)
                    return -1;
                lengths[i++] = prev;
            }
        } else {
            int rep = (sym == 17) ? 3 + inf_bits(s, 3)
                                  : 11 + inf_bits(s, 7);
            while (rep-- > 0) {
                if (i >= hlit + hdist)
                    return -1;
                lengths[i++] = 0;
            }
        }
        if (s->err)
            return -1;
    }
    if (lengths[256] == 0)
        return -1; /* end-of-block code must exist */
    r = inf_construct(lengths, hlit, lcount);
    if (r < 0)
        return -1;
    inf_place(lengths, hlit, lcount, lsym);
    r = inf_construct(lengths + hlit, hdist, dcount);
    if (r < 0)
        return -1;
    /* an incomplete dist code is legal when it has a single
       code (or none at all); inf_codes will fail loudly on
       any bit pattern that does not resolve */
    inf_place(lengths + hlit, hdist, dcount, dsym);
    (void)inf_sym;
    return inf_codes(s, lcount, lsym, dcount, dsym);
}

static int inf_stored(inf_state *s)
{
    int len;
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->pos + 4 > s->len)
        return -1;
    len = s->data[s->pos] | (s->data[s->pos + 1] << 8);
    if (len != ((s->data[s->pos + 2] | (s->data[s->pos + 3] << 8)) ^ 0xFFFF))
        return -1;
    s->pos += 4;
    if (s->pos + len > s->len || s->outlen + len > s->outcap)
        return -1;
    while (len-- > 0)
        s->out[s->outlen++] = s->data[s->pos++];
    return 0;
}

/* inflate a raw DEFLATE stream; returns 0 on success */
static int pngdec_inflate(const u8 *data, int len, u8 *out,
                          int outcap, int *outlen, int *blocks)
{
    inf_state s;
    int last = 0;
    s.data = data;
    s.len = len;
    s.pos = 0;
    s.bitbuf = 0;
    s.bitcnt = 0;
    s.err = 0;
    s.out = out;
    s.outcap = outcap;
    s.outlen = 0;
    s.blocks = 0;
    while (!last) {
        int type;
        last = inf_bits(&s, 1);
        type = inf_bits(&s, 2);
        if (s.err)
            return -1;
        s.blocks++;
        if (type == 0) {
            if (inf_stored(&s) != 0)
                return -1;
        } else if (type == 1) {
            if (inf_fixed(&s) != 0)
                return -1;
        } else if (type == 2) {
            if (inf_dynamic(&s) != 0)
                return -1;
        } else {
            return -1;
        }
    }
    *outlen = s.outlen;
    *blocks = s.blocks;
    return 0;
}

/* ---------------- PNG ---------------- */
static u32 pngdec_be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
           ((u32)p[2] << 8) | (u32)p[3];
}

static int pngdec_channels(int ct)
{
    switch (ct) {
    case 0: return 1;
    case 2: return 3;
    case 3: return 1;
    case 4: return 2;
    case 6: return 4;
    }
    return 0;
}

static int pngdec_depth_ok(int ct, int bd)
{
    switch (ct) {
    case 0: return bd == 1 || bd == 2 || bd == 4 || bd == 8 || bd == 16;
    case 2: return bd == 8 || bd == 16;
    case 3: return bd == 1 || bd == 2 || bd == 4 || bd == 8;
    case 4: return bd == 8 || bd == 16;
    case 6: return bd == 8 || bd == 16;
    }
    return 0;
}

static int pngdec_paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc)
        return a;
    if (pb <= pc)
        return b;
    return c;
}

/* fetch one sample from a packed scanline: sample index si
   of a row with the given bit depth (sub-byte depths pack
   MSB first); 16-bit returns the high byte */
static int pngdec_sample(const u8 *row, int si, int bd)
{
    if (bd == 8)
        return row[si];
    if (bd == 16)
        return row[si * 2];
    {
        int bits = si * bd;
        int byte = row[bits >> 3];
        int shift = 8 - bd - (bits & 7);
        return (byte >> shift) & ((1 << bd) - 1);
    }
}

static int pngdec_scale_sub(int v, int bd)
{
    if (bd == 8 || bd == 16)
        return v;
    /* 1/2/4-bit gray: scale the range onto 0..255 */
    return v * 255 / ((1 << bd) - 1);
}

/* Decode png[0..len) into out[] as RGB565 (capacity cap_px
   pixels). Returns PNGDEC_OK or an error code; info (when
   non-NULL) is filled with what was learned either way. */
static int pngdec_decode(const u8 *png, int len, u16 *out,
                         int cap_px, pngdec_info *info)
{
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    int pos, w = 0, h = 0, bd = 0, ct = -1, interlace = 0;
    int zlen = 0, rawlen = 0, i, ch = 0, bpp_bits = 0;
    int plte_n = 0, seen_ihdr = 0, seen_iend = 0;
    if (info) {
        info->w = info->h = info->ct = info->bd = 0;
        info->crc_bad = 0;
        info->blocks = 0;
        info->frames = 1;
        info->animated = 0;
        info->loop = -1;
    }
    if (len < 8)
        return PNGDEC_E_TRUNC;
    for (i = 0; i < 8; i++)
        if (png[i] != sig[i])
            return PNGDEC_E_SIGNATURE;
    pos = 8;
    while (pos < len) {
        u32 clen, crc_have, crc_calc;
        const u8 *type, *data;
        if (pos + 12 > len)
            return PNGDEC_E_TRUNC;
        clen = pngdec_be32(png + pos);
        type = png + pos + 4;
        if ((int)clen > len - pos - 12)
            return PNGDEC_E_TRUNC;
        data = png + pos + 8;
        crc_have = pngdec_be32(png + pos + 8 + (int)clen);
        crc_calc = pngdec_crc(png + pos + 4, 4 + (int)clen);
        if (crc_calc != crc_have) {
            if (info)
                info->crc_bad++;
            if (type[0] == 'I' && type[1] == 'H' &&
                type[2] == 'D' && type[3] == 'R')
                return PNGDEC_E_FORMAT;
        }
        if (type[0] == 'I' && type[1] == 'H' &&
            type[2] == 'D' && type[3] == 'R') {
            if (pos != 8 || clen != 13)
                return PNGDEC_E_FORMAT;
            seen_ihdr = 1;
            w = (int)pngdec_be32(data);
            h = (int)pngdec_be32(data + 4);
            bd = data[8];
            ct = data[9];
            if (data[10] != 0 || data[11] != 0 ||
                (data[12] != 0 && data[12] != 1))
                return PNGDEC_E_UNSUP;
            interlace = data[12];
        } else if (type[0] == 'P' && type[1] == 'L' &&
                   type[2] == 'T' && type[3] == 'E') {
            if (clen > 768 || clen % 3 != 0)
                return PNGDEC_E_FORMAT;
            plte_n = (int)clen / 3;
            for (i = 0; i < (int)clen; i++)
                pngdec_plte[i] = data[i];
        } else if (type[0] == 'I' && type[1] == 'D' &&
                   type[2] == 'A' && type[3] == 'T') {
            if (zlen + (int)clen > PNGDEC_Z_MAX)
                return PNGDEC_E_TOOBIG;
            for (i = 0; i < (int)clen; i++)
                pngdec_z[zlen++] = data[i];
        } else if (type[0] == 'I' && type[1] == 'E' &&
                   type[2] == 'N' && type[3] == 'D') {
            seen_iend = 1;
            break;
        }
        pos += 12 + (int)clen;
    }
    if (!seen_ihdr || !seen_iend)
        return PNGDEC_E_FORMAT;
    if (zlen == 0)
        return PNGDEC_E_NOIDAT;
    if (info) {
        info->w = w;
        info->h = h;
        info->ct = ct;
        info->bd = bd;
    }
    if (w < 1 || h < 1 || w > PNGDEC_MAX_W || h > PNGDEC_MAX_H)
        return PNGDEC_E_TOOBIG;
    ch = pngdec_channels(ct);
    if (ch == 0 || !pngdec_depth_ok(ct, bd))
        return PNGDEC_E_UNSUP;
    if (ct == 3 && plte_n == 0)
        return PNGDEC_E_FORMAT;
    if (w * h > cap_px)
        return PNGDEC_E_CAP;
    bpp_bits = ch * bd;
    {
        int rowbytes = (w * bpp_bits + 7) / 8;
        long need = (long)h * (1 + rowbytes);
        if (need > PNGDEC_RAW_MAX)
            return PNGDEC_E_TOOBIG;
    }
    /* zlib header: CM=8, check bits, no preset dictionary */
    if (zlen < 2)
        return PNGDEC_E_TRUNC;
    if ((pngdec_z[0] & 0x0F) != 8 ||
        ((pngdec_z[0] << 8) + pngdec_z[1]) % 31 != 0)
        return PNGDEC_E_INFLATE;
    if (pngdec_z[1] & 0x20)
        return PNGDEC_E_UNSUP; /* FDICT */
    {
        int nblocks = 0;
        if (pngdec_inflate(pngdec_z + 2, zlen - 2, pngdec_raw,
                           PNGDEC_RAW_MAX, &rawlen,
                           &nblocks) != 0)
            return PNGDEC_E_INFLATE;
        if (info)
            info->blocks = nblocks;
    }
    /* unfilter + convert, pass by pass (Adam7 aware) */
    {
        static const int xs[7] = {0, 4, 0, 2, 0, 1, 0};
        static const int ys[7] = {0, 0, 4, 0, 2, 0, 1};
        static const int xd[7] = {8, 8, 4, 4, 2, 2, 1};
        static const int yd[7] = {8, 8, 8, 4, 4, 2, 2};
        int npass = interlace ? 7 : 1;
        int pass, rp = 0; /* raw cursor */
        int fbpp = (bpp_bits + 7) / 8; /* filter unit bytes */
        if (fbpp < 1)
            fbpp = 1;
        for (pass = 0; pass < npass; pass++) {
            int pw, ph, prow, r, c;
            if (interlace) {
                pw = (w - xs[pass] + xd[pass] - 1) / xd[pass];
                ph = (h - ys[pass] + yd[pass] - 1) / yd[pass];
            } else {
                pw = w;
                ph = h;
            }
            if (pw <= 0 || ph <= 0)
                continue;
            prow = (pw * bpp_bits + 7) / 8;
            for (r = 0; r < ph; r++) {
                u8 *row, *prev;
                int filt, b;
                if (rp + 1 + prow > rawlen)
                    return PNGDEC_E_TRUNC;
                filt = pngdec_raw[rp];
                row = pngdec_raw + rp + 1;
                /* the previous row of THIS pass is two rows
                   back in the raw stream layout only when
                   rows are contiguous - they are: we unfilter
                   in place, so prev = row - (prow + 1) */
                prev = (r > 0) ? row - (prow + 1) : 0;
                if (filt > 4)
                    return PNGDEC_E_FILTER;
                for (b = 0; b < prow; b++) {
                    int a = (b >= fbpp) ? row[b - fbpp] : 0;
                    int bb = prev ? prev[b] : 0;
                    int cc = (prev && b >= fbpp)
                                 ? prev[b - fbpp] : 0;
                    int v = row[b];
                    switch (filt) {
                    case 1: v += a; break;
                    case 2: v += bb; break;
                    case 3: v += (a + bb) >> 1; break;
                    case 4: v += pngdec_paeth(a, bb, cc); break;
                    default: break;
                    }
                    row[b] = (u8)v;
                }
                /* convert this row's pixels */
                for (c = 0; c < pw; c++) {
                    int gx = interlace ? xs[pass] + c * xd[pass] : c;
                    int gy = interlace ? ys[pass] + r * yd[pass] : r;
                    int red = 0, grn = 0, blu = 0, alp = 255;
                    int si = c * ch; /* sample index */
                    switch (ct) {
                    case 0:
                        red = grn = blu = pngdec_scale_sub(
                            pngdec_sample(row, c, bd), bd);
                        break;
                    case 2:
                        red = pngdec_sample(row, si, bd);
                        grn = pngdec_sample(row, si + 1, bd);
                        blu = pngdec_sample(row, si + 2, bd);
                        break;
                    case 3: {
                        int idx = pngdec_sample(row, c, bd);
                        if (idx >= plte_n)
                            return PNGDEC_E_FORMAT;
                        red = pngdec_plte[idx * 3];
                        grn = pngdec_plte[idx * 3 + 1];
                        blu = pngdec_plte[idx * 3 + 2];
                        break;
                    }
                    case 4:
                        red = grn = blu = pngdec_sample(row, si, bd);
                        alp = pngdec_sample(row, si + 1, bd);
                        break;
                    case 6:
                        red = pngdec_sample(row, si, bd);
                        grn = pngdec_sample(row, si + 1, bd);
                        blu = pngdec_sample(row, si + 2, bd);
                        alp = pngdec_sample(row, si + 3, bd);
                        break;
                    }
                    if (alp != 255) {
                        int ia = 255 - alp;
                        red = (red * alp + 255 * ia + 127) / 255;
                        grn = (grn * alp + 255 * ia + 127) / 255;
                        blu = (blu * alp + 255 * ia + 127) / 255;
                    }
                    out[gy * w + gx] = (u16)(
                        ((red >> 3) << 11) | ((grn >> 2) << 5) |
                        (blu >> 3));
                }
                rp += 1 + prow;
            }
        }
    }
    return PNGDEC_OK;
}

/* ---------------- APNG (ANIM-S1) ----------------
   Animated PNG: acTL/fcTL/fdAT chunks composited onto
   a full-canvas RGBA buffer, frames pre-composited
   into the caller's pool exactly like gifdec's frames
   path (<= PNGDEC_MAX_FRAMES frames, frames*w*h <=
   cap_px, over-budget returns PNGDEC_E_TOOMANY with
   *nframes at the true count so the caller can fall
   back to the static default image).

   Semantics, per the APNG specification:
   - the default image is part of the animation iff an
     fcTL chunk appears before the first IDAT; then the
     IDAT stream is frame 0's data. Otherwise the IDAT
     image is a poster (what pngdec_decode shows) and
     every frame's data arrives in fdAT chunks.
   - dispose_op applies after the frame's display,
     before the next frame: 0 keep, 1 clear the frame
     rectangle to transparent black, 2 restore the
     canvas to its state before this frame (for frame
     0 that state is the transparent initial canvas,
     which the spec equates with background).
   - blend_op 0 (SOURCE) replaces the rectangle
     including alpha; 1 (OVER) is Porter-Duff source-
     over with exact rational arithmetic rounded to
     nearest. Note Pillow's APNG seek blends with a
     plain lerp by source alpha instead, which agrees
     with source-over only over an opaque canvas; the
     host battery therefore grades against a spec
     compositor and cross-checks Pillow where the two
     agree (state/anim-s1).
   - tRNS is honoured here (palette alpha array, gray
     and RGB transparent samples) even though the
     static path still ignores it.
   - delay is delay_num/delay_den seconds (den 0 reads
     as 100); the GIF clamp is shared: <= 10 ms plays
     as 100 ms.
   - num_plays 0 = forever, 1 = once, n = n plays;
     *loop reports the gifdec convention (0 forever,
     -1 once, n-1 extra repeats).
   - sequence numbers (fcTL/fdAT) must increase by 1
     from 0, as the spec requires.
   A stream that breaks after at least one whole frame
   decodes as the frames up to the break (the GIF
   precedent); a break in frame 0 is the error. */

#define PNGDEC_E_TOOMANY 10 /* frame/pixel budget exceeded */
#define PNGDEC_MAX_FRAMES 32

typedef struct {
    int delay_ms;  /* display time, after the clamp */
    int disposal;  /* fcTL dispose_op 0..2 */
    int blend;     /* fcTL blend_op 0/1 */
    int fx, fy, fw, fh; /* frame rectangle */
} pngdec_frame;

static u32 pngdec_canvas[PNGDEC_MAX_W * PNGDEC_MAX_H];
static u32 pngdec_saved[PNGDEC_MAX_W * PNGDEC_MAX_H];
static u32 pngdec_framepx[PNGDEC_MAX_W * PNGDEC_MAX_H];
static u8 pngdec_trns[256];
static int pngdec_trns_n;      /* palette alpha entries */
static int pngdec_trns_have;   /* gray/RGB tRNS present */
static int pngdec_trns_val[3]; /* gray or R,G,B sample */

/* full-depth sample (16-bit keeps both bytes) for the
   tRNS comparison; display conversion still reduces
   16-bit to the high byte */
static int pngdec_sample_full(const u8 *row, int si, int bd)
{
    if (bd == 16)
        return (row[si * 2] << 8) | row[si * 2 + 1];
    return pngdec_sample(row, si, bd);
}

/* inflate the gathered zlib stream in pngdec_z[0..zlen)
   and convert a fw x fh picture (the IHDR colour type /
   bit depth / interlace, PLTE + tRNS in the globals)
   to ARGB8888 in out[]. */
static int pngdec_frame_rgba(int fw, int fh, int ct, int bd,
                             int interlace, int plte_n,
                             const u8 *z, int zlen,
                             u32 *out)
{
    static const int xs[7] = {0, 4, 0, 2, 0, 1, 0};
    static const int ys[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int xd[7] = {8, 8, 4, 4, 2, 2, 1};
    static const int yd[7] = {8, 8, 8, 4, 4, 2, 2};
    int ch = pngdec_channels(ct);
    int bpp_bits, rawlen = 0, nblocks = 0;
    int npass, pass, rp = 0, fbpp;
    if (ch == 0 || !pngdec_depth_ok(ct, bd))
        return PNGDEC_E_UNSUP;
    if (ct == 3 && plte_n == 0)
        return PNGDEC_E_FORMAT;
    bpp_bits = ch * bd;
    if ((long)fh * (1 + (fw * bpp_bits + 7) / 8) >
        PNGDEC_RAW_MAX)
        return PNGDEC_E_TOOBIG;
    if (zlen < 2)
        return PNGDEC_E_TRUNC;
    if ((z[0] & 0x0F) != 8 ||
        ((z[0] << 8) + z[1]) % 31 != 0)
        return PNGDEC_E_INFLATE;
    if (z[1] & 0x20)
        return PNGDEC_E_UNSUP; /* FDICT */
    if (pngdec_inflate(z + 2, zlen - 2, pngdec_raw,
                       PNGDEC_RAW_MAX, &rawlen,
                       &nblocks) != 0)
        return PNGDEC_E_INFLATE;
    npass = interlace ? 7 : 1;
    fbpp = (bpp_bits + 7) / 8;
    if (fbpp < 1)
        fbpp = 1;
    for (pass = 0; pass < npass; pass++) {
        int pw, ph, prow, r, c;
        if (interlace) {
            pw = (fw - xs[pass] + xd[pass] - 1) / xd[pass];
            ph = (fh - ys[pass] + yd[pass] - 1) / yd[pass];
        } else {
            pw = fw;
            ph = fh;
        }
        if (pw <= 0 || ph <= 0)
            continue;
        prow = (pw * bpp_bits + 7) / 8;
        for (r = 0; r < ph; r++) {
            u8 *row, *prev;
            int filt, b;
            if (rp + 1 + prow > rawlen)
                return PNGDEC_E_TRUNC;
            filt = pngdec_raw[rp];
            row = pngdec_raw + rp + 1;
            prev = (r > 0) ? row - (prow + 1) : 0;
            if (filt > 4)
                return PNGDEC_E_FILTER;
            for (b = 0; b < prow; b++) {
                int a = (b >= fbpp) ? row[b - fbpp] : 0;
                int bb = prev ? prev[b] : 0;
                int cc = (prev && b >= fbpp)
                             ? prev[b - fbpp] : 0;
                int v = row[b];
                switch (filt) {
                case 1: v += a; break;
                case 2: v += bb; break;
                case 3: v += (a + bb) >> 1; break;
                case 4: v += pngdec_paeth(a, bb, cc); break;
                default: break;
                }
                row[b] = (u8)v;
            }
            for (c = 0; c < pw; c++) {
                int gx = interlace
                             ? xs[pass] + c * xd[pass] : c;
                int gy = interlace
                             ? ys[pass] + r * yd[pass] : r;
                int red = 0, grn = 0, blu = 0, alp = 255;
                int si = c * ch;
                switch (ct) {
                case 0: {
                    int v = pngdec_sample_full(row, c, bd);
                    red = grn = blu =
                        pngdec_scale_sub(
                            pngdec_sample(row, c, bd), bd);
                    if (pngdec_trns_have &&
                        v == pngdec_trns_val[0])
                        alp = 0;
                    break;
                }
                case 2:
                    red = pngdec_sample(row, si, bd);
                    grn = pngdec_sample(row, si + 1, bd);
                    blu = pngdec_sample(row, si + 2, bd);
                    if (pngdec_trns_have &&
                        pngdec_sample_full(row, si, bd) ==
                            pngdec_trns_val[0] &&
                        pngdec_sample_full(row, si + 1, bd) ==
                            pngdec_trns_val[1] &&
                        pngdec_sample_full(row, si + 2, bd) ==
                            pngdec_trns_val[2])
                        alp = 0;
                    break;
                case 3: {
                    int idx = pngdec_sample(row, c, bd);
                    if (idx >= plte_n)
                        return PNGDEC_E_FORMAT;
                    red = pngdec_plte[idx * 3];
                    grn = pngdec_plte[idx * 3 + 1];
                    blu = pngdec_plte[idx * 3 + 2];
                    if (idx < pngdec_trns_n)
                        alp = pngdec_trns[idx];
                    break;
                }
                case 4:
                    red = grn = blu =
                        pngdec_sample(row, si, bd);
                    alp = pngdec_sample(row, si + 1, bd);
                    break;
                case 6:
                    red = pngdec_sample(row, si, bd);
                    grn = pngdec_sample(row, si + 1, bd);
                    blu = pngdec_sample(row, si + 2, bd);
                    alp = pngdec_sample(row, si + 3, bd);
                    break;
                }
                out[gy * fw + gx] =
                    ((u32)alp << 24) | ((u32)red << 16) |
                    ((u32)grn << 8) | (u32)blu;
            }
            rp += 1 + prow;
        }
    }
    return PNGDEC_OK;
}

/* Static PNG to ARGB8888 (SVG-S2 <image>): the frames
   core returns plain PNGs undecoded by contract, so
   this is the static twin - chunk walk gathering
   IHDR/PLTE/tRNS/IDAT, then pngdec_frame_rgba. tRNS
   honoured (unlike the 565 static path). */
static int pngdec_decode_rgba(const u8 *png, int len,
                              u32 *out, int cap_px,
                              pngdec_info *info)
{
    static const u8 sig[8] = {137, 80, 78, 71,
                              13, 10, 26, 10};
    int pos, w = 0, h = 0, bd = 0, ct = -1;
    int interlace = 0, zlen = 0, plte_n = 0, i;
    if (info) {
        info->w = info->h = info->ct = info->bd = 0;
        info->crc_bad = 0;
        info->blocks = 0;
        info->frames = 1;
        info->animated = 0;
        info->loop = -1;
    }
    if (len < 8)
        return PNGDEC_E_TRUNC;
    for (i = 0; i < 8; i++)
        if (png[i] != sig[i])
            return PNGDEC_E_SIGNATURE;
    pngdec_trns_n = 0;
    pngdec_trns_have = 0;
    pos = 8;
    while (pos + 12 <= len) {
        u32 clen = pngdec_be32(png + pos);
        const u8 *type = png + pos + 4;
        const u8 *data = png + pos + 8;
        if ((int)clen > len - pos - 12)
            return PNGDEC_E_TRUNC;
        if (type[0] == 'I' && type[1] == 'H' &&
            type[2] == 'D' && type[3] == 'R') {
            if (clen < 13)
                return PNGDEC_E_FORMAT;
            w = (int)pngdec_be32(data);
            h = (int)pngdec_be32(data + 4);
            bd = data[8];
            ct = data[9];
            interlace = data[12];
        } else if (type[0] == 'P' && type[1] == 'L' &&
                   type[2] == 'T' && type[3] == 'E') {
            plte_n = (int)clen / 3;
            if (plte_n > 256)
                plte_n = 256;
            for (i = 0; i < plte_n * 3; i++)
                pngdec_plte[i] = data[i];
        } else if (type[0] == 't' && type[1] == 'R' &&
                   type[2] == 'N' && type[3] == 'S') {
            if (ct == 3) {
                int n = (int)clen;
                if (n > 256)
                    n = 256;
                for (i = 0; i < n; i++)
                    pngdec_trns[i] = data[i];
                pngdec_trns_n = n;
            } else if (ct == 0 && clen >= 2) {
                pngdec_trns_have = 1;
                pngdec_trns_val[0] =
                    (data[0] << 8) | data[1];
            } else if (ct == 2 && clen >= 6) {
                pngdec_trns_have = 1;
                for (i = 0; i < 3; i++)
                    pngdec_trns_val[i] =
                        (data[2 * i] << 8) | data[2 * i + 1];
            }
        } else if (type[0] == 'I' && type[1] == 'D' &&
                   type[2] == 'A' && type[3] == 'T') {
            if (zlen + (int)clen > PNGDEC_Z_MAX)
                return PNGDEC_E_TOOBIG;
            for (i = 0; i < (int)clen; i++)
                pngdec_z[zlen++] = data[i];
        } else if (type[0] == 'I' && type[1] == 'E' &&
                   type[2] == 'N' && type[3] == 'D') {
            break;
        }
        pos += 12 + (int)clen;
    }
    if (info) {
        info->w = w;
        info->h = h;
        info->ct = ct;
        info->bd = bd;
    }
    if (w < 1 || h < 1 || w > PNGDEC_MAX_W ||
        h > PNGDEC_MAX_H)
        return PNGDEC_E_TOOBIG;
    if (w * h > cap_px)
        return PNGDEC_E_CAP;
    if (zlen == 0)
        return PNGDEC_E_NOIDAT;
    return pngdec_frame_rgba(w, h, ct, bd, interlace,
                             plte_n, pngdec_z, zlen, out);
}

/* Porter-Duff source-over, exact rational arithmetic
   rounded to nearest (see the section header) */
static u32 pngdec_blend_over(u32 src, u32 dst)
{
    int sa = (int)(src >> 24);
    int da = (int)(dst >> 24);
    int oa_num, oa, i;
    u32 out;
    if (sa == 0)
        return dst;
    if (sa == 255)
        return src;
    oa_num = sa * 255 + da * (255 - sa);
    if (oa_num == 0)
        return 0;
    oa = (2 * oa_num + 255) / 510;
    out = (u32)oa << 24;
    for (i = 0; i < 3; i++) {
        int sh = 16 - 8 * i;
        int s = (int)((src >> sh) & 0xFF);
        int d = (int)((dst >> sh) & 0xFF);
        int num = s * sa * 255 + d * da * (255 - sa);
        int c = (2 * num + oa_num) / (2 * oa_num);
        out |= (u32)c << sh;
    }
    return out;
}

struct pngdec_apng {
    int w, h, ct, bd, interlace;
    int animated;       /* acTL before IDAT seen */
    int default_in_anim;
    int count;          /* fcTL count */
    int loop;           /* gifdec convention */
    int plte_n;
};

/* pass 1: walk the chunk stream, validate the APNG
   structure, collect frame metadata (first max_frames)
   and the true frame count. No pixel work. */
static int pngdec_apng_scan(const u8 *png, int len,
                            pngdec_frame *meta,
                            int max_frames,
                            struct pngdec_apng *ap)
{
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    int pos, i, seen_ihdr = 0, seen_idat = 0, seen_iend = 0;
    int seq_expect = 0, plays = 1;
    ap->w = ap->h = ap->ct = ap->bd = ap->interlace = 0;
    ap->animated = 0;
    ap->default_in_anim = 0;
    ap->count = 0;
    ap->loop = -1;
    ap->plte_n = 0;
    if (len < 8)
        return PNGDEC_E_TRUNC;
    for (i = 0; i < 8; i++)
        if (png[i] != sig[i])
            return PNGDEC_E_SIGNATURE;
    pos = 8;
    while (pos < len) {
        u32 clen;
        const u8 *type, *data;
        if (pos + 12 > len)
            return PNGDEC_E_TRUNC;
        clen = pngdec_be32(png + pos);
        type = png + pos + 4;
        if ((int)clen > len - pos - 12)
            return PNGDEC_E_TRUNC;
        data = png + pos + 8;
        if (type[0] == 'I' && type[1] == 'H' &&
            type[2] == 'D' && type[3] == 'R') {
            if (pos != 8 || clen != 13)
                return PNGDEC_E_FORMAT;
            seen_ihdr = 1;
            ap->w = (int)pngdec_be32(data);
            ap->h = (int)pngdec_be32(data + 4);
            ap->bd = data[8];
            ap->ct = data[9];
            if (data[10] != 0 || data[11] != 0 ||
                (data[12] != 0 && data[12] != 1))
                return PNGDEC_E_UNSUP;
            ap->interlace = data[12];
            if (ap->w < 1 || ap->h < 1 ||
                ap->w > PNGDEC_MAX_W ||
                ap->h > PNGDEC_MAX_H)
                return PNGDEC_E_TOOBIG;
        } else if (type[0] == 'P' && type[1] == 'L' &&
                   type[2] == 'T' && type[3] == 'E') {
            if (clen > 768 || clen % 3 != 0)
                return PNGDEC_E_FORMAT;
            ap->plte_n = (int)clen / 3;
        } else if (type[0] == 'a' && type[1] == 'c' &&
                   type[2] == 'T' && type[3] == 'L') {
            if (clen != 8)
                return PNGDEC_E_FORMAT;
            if (!seen_idat && !ap->animated) {
                ap->animated = 1;
                plays = (int)pngdec_be32(data + 4);
            }
            /* an acTL after IDAT is not an animation:
               the file decodes as its static image */
        } else if (type[0] == 'f' && type[1] == 'c' &&
                   type[2] == 'T' && type[3] == 'L') {
            if (clen != 26)
                return PNGDEC_E_FORMAT;
            if (ap->animated) {
                int seq = (int)pngdec_be32(data);
                int fw = (int)pngdec_be32(data + 4);
                int fh = (int)pngdec_be32(data + 8);
                int fx = (int)pngdec_be32(data + 12);
                int fy = (int)pngdec_be32(data + 16);
                int dnum = (data[20] << 8) | data[21];
                int dden = (data[22] << 8) | data[23];
                int disp = data[24], blend = data[25];
                int ms;
                if (seq != seq_expect)
                    return PNGDEC_E_FORMAT;
                seq_expect++;
                if (fw < 1 || fh < 1 || fx < 0 || fy < 0 ||
                    fx + fw > ap->w || fy + fh > ap->h ||
                    disp > 2 || blend > 1)
                    return PNGDEC_E_FORMAT;
                if (ap->count == 0 && !seen_idat)
                    ap->default_in_anim = 1;
                if (dden == 0)
                    dden = 100;
                ms = (dnum * 1000 + dden / 2) / dden;
                if (ms <= 10)
                    ms = 100;
                if (ap->count < max_frames) {
                    pngdec_frame *m = &meta[ap->count];
                    m->delay_ms = ms;
                    m->disposal = disp;
                    m->blend = blend;
                    m->fx = fx;
                    m->fy = fy;
                    m->fw = fw;
                    m->fh = fh;
                }
                ap->count++;
            }
        } else if (type[0] == 'f' && type[1] == 'd' &&
                   type[2] == 'A' && type[3] == 'T') {
            if (ap->animated) {
                if (clen < 4)
                    return PNGDEC_E_FORMAT;
                if ((int)pngdec_be32(data) != seq_expect)
                    return PNGDEC_E_FORMAT;
                seq_expect++;
            }
        } else if (type[0] == 'I' && type[1] == 'D' &&
                   type[2] == 'A' && type[3] == 'T') {
            seen_idat = 1;
        } else if (type[0] == 'I' && type[1] == 'E' &&
                   type[2] == 'N' && type[3] == 'D') {
            seen_iend = 1;
            break;
        }
        pos += 12 + (int)clen;
    }
    if (!seen_ihdr || !seen_iend)
        return PNGDEC_E_FORMAT;
    if (!seen_idat)
        return PNGDEC_E_NOIDAT;
    if (ap->animated) {
        if (ap->count == 0)
            return PNGDEC_E_FORMAT;
        ap->loop = plays == 0 ? 0 :
                   plays == 1 ? -1 : plays - 1;
    }
    return PNGDEC_OK;
}

/* shared core: rgba != 0 writes ARGB8888 frames to
   out_rgba, else RGB565 frames composited over
   (bg_r,bg_g,bg_b) to out565. A plain PNG returns OK
   with *nframes == 1 and info->animated == 0 without
   decoding (the caller static-decodes); an animated
   file always has its frames decoded, even a single
   one, so a poster that differs from frame 0 is never
   shown in place of the animation. */
static int pngdec_decode_frames_core(
    const u8 *png, int len, u16 *out565, u32 *out_rgba,
    int cap_px, pngdec_frame *meta, int max_frames,
    pngdec_info *info, int *nframes, int *loop,
    int bg_r, int bg_g, int bg_b)
{
    struct pngdec_apng ap;
    int rc, pos, i;
    int cur = -1, done = 0, zlen = 0;
    int prev_disp = 0, prev_fx = 0, prev_fy = 0;
    int prev_fw = 0, prev_fh = 0;
    *nframes = 0;
    *loop = -1;
    if (info) {
        info->w = info->h = info->ct = info->bd = 0;
        info->crc_bad = 0;
        info->blocks = 0;
        info->frames = 0;
        info->animated = 0;
        info->loop = -1;
    }
    rc = pngdec_apng_scan(png, len, meta, max_frames, &ap);
    if (info) {
        info->w = ap.w;
        info->h = ap.h;
        info->ct = ap.ct;
        info->bd = ap.bd;
        info->animated = ap.animated;
        info->loop = ap.loop;
        info->frames = ap.animated ? ap.count : 1;
    }
    if (rc != PNGDEC_OK)
        return rc;
    *loop = ap.loop;
    if (!ap.animated) {
        *nframes = 1;
        return PNGDEC_OK;
    }
    *nframes = ap.count;
    if (ap.count > max_frames ||
        (long)ap.count * ap.w * ap.h > (long)cap_px)
        return PNGDEC_E_TOOMANY;
    /* pass 2: decode + composite */
    for (i = 0; i < ap.w * ap.h; i++)
        pngdec_canvas[i] = 0;
    pngdec_trns_n = 0;
    pngdec_trns_have = 0;
    pos = 8;
    while (pos < len) {
        u32 clen;
        const u8 *type, *data;
        int finish = 0;
        if (pos + 12 > len)
            break;
        clen = pngdec_be32(png + pos);
        type = png + pos + 4;
        if ((int)clen > len - pos - 12)
            break;
        data = png + pos + 8;
        if (type[0] == 'P' && type[1] == 'L' &&
            type[2] == 'T' && type[3] == 'E') {
            for (i = 0; i < (int)clen; i++)
                pngdec_plte[i] = data[i];
        } else if (type[0] == 't' && type[1] == 'R' &&
                   type[2] == 'N' && type[3] == 'S') {
            if (ap.ct == 3) {
                int n = (int)clen;
                if (n > 256)
                    n = 256;
                for (i = 0; i < n; i++)
                    pngdec_trns[i] = data[i];
                pngdec_trns_n = n;
            } else if (ap.ct == 0 && clen >= 2) {
                pngdec_trns_have = 1;
                pngdec_trns_val[0] =
                    (data[0] << 8) | data[1];
            } else if (ap.ct == 2 && clen >= 6) {
                pngdec_trns_have = 1;
                for (i = 0; i < 3; i++)
                    pngdec_trns_val[i] =
                        (data[2 * i] << 8) | data[2 * i + 1];
            }
        } else if (type[0] == 'f' && type[1] == 'c' &&
                   type[2] == 'T' && type[3] == 'L') {
            finish = cur >= 0;
            if (!finish) {
                cur = 0;
                zlen = 0;
            }
        } else if (type[0] == 'I' && type[1] == 'D' &&
                   type[2] == 'A' && type[3] == 'T') {
            if (cur == 0 && ap.default_in_anim) {
                if (zlen + (int)clen > PNGDEC_Z_MAX)
                    return PNGDEC_E_TOOBIG;
                for (i = 0; i < (int)clen; i++)
                    pngdec_z[zlen++] = data[i];
            }
        } else if (type[0] == 'f' && type[1] == 'd' &&
                   type[2] == 'A' && type[3] == 'T') {
            if (cur >= 0 && clen >= 4) {
                if (zlen + (int)clen - 4 > PNGDEC_Z_MAX)
                    return PNGDEC_E_TOOBIG;
                for (i = 4; i < (int)clen; i++)
                    pngdec_z[zlen++] = data[i];
            }
        } else if (type[0] == 'I' && type[1] == 'E' &&
                   type[2] == 'N' && type[3] == 'D') {
            finish = cur >= 0;
            if (!finish)
                break;
        }
        if (finish) {
            /* frame `cur` has all its data: apply the
               previous disposal, snapshot for this
               frame's own dispose-to-previous, decode,
               composite, emit */
            pngdec_frame *m = &meta[cur];
            int frc, x, y;
            if (cur > 0) {
                if (prev_disp == 1) {
                    for (y = prev_fy; y < prev_fy + prev_fh;
                         y++)
                        for (x = prev_fx;
                             x < prev_fx + prev_fw; x++)
                            pngdec_canvas[y * ap.w + x] = 0;
                } else if (prev_disp == 2) {
                    for (i = 0; i < ap.w * ap.h; i++)
                        pngdec_canvas[i] = pngdec_saved[i];
                }
            }
            if (m->disposal == 2)
                for (i = 0; i < ap.w * ap.h; i++)
                    pngdec_saved[i] = pngdec_canvas[i];
            frc = pngdec_frame_rgba(
                m->fw, m->fh, ap.ct, ap.bd, ap.interlace,
                ap.plte_n, pngdec_z, zlen, pngdec_framepx);
            if (frc != PNGDEC_OK) {
                if (done == 0)
                    return frc;
                *nframes = done;
                if (info)
                    info->frames = done;
                return PNGDEC_OK; /* truncated sequence */
            }
            for (y = 0; y < m->fh; y++)
                for (x = 0; x < m->fw; x++) {
                    u32 s = pngdec_framepx[y * m->fw + x];
                    u32 *d = &pngdec_canvas[
                        (m->fy + y) * ap.w + m->fx + x];
                    *d = m->blend ? pngdec_blend_over(s, *d)
                                  : s;
                }
            if (out_rgba) {
                for (i = 0; i < ap.w * ap.h; i++)
                    out_rgba[done * ap.w * ap.h + i] =
                        pngdec_canvas[i];
            } else {
                for (i = 0; i < ap.w * ap.h; i++) {
                    u32 p = pngdec_canvas[i];
                    int a = (int)(p >> 24);
                    int r = (int)((p >> 16) & 0xFF);
                    int g = (int)((p >> 8) & 0xFF);
                    int b = (int)(p & 0xFF);
                    if (a != 255) {
                        int ia = 255 - a;
                        r = (r * a + bg_r * ia + 127) / 255;
                        g = (g * a + bg_g * ia + 127) / 255;
                        b = (b * a + bg_b * ia + 127) / 255;
                    }
                    out565[done * ap.w * ap.h + i] =
                        (u16)(((r >> 3) << 11) |
                              ((g >> 2) << 5) | (b >> 3));
                }
            }
            done++;
            prev_disp = m->disposal;
            prev_fx = m->fx;
            prev_fy = m->fy;
            prev_fw = m->fw;
            prev_fh = m->fh;
            if (type[0] == 'I') /* IEND: sequence over */
                break;
            cur++;
            zlen = 0;
            if (cur >= ap.count)
                break;
        }
        pos += 12 + (int)clen;
    }
    if (done == 0)
        return PNGDEC_E_NOIDAT;
    *nframes = done;
    if (info)
        info->frames = done;
    return PNGDEC_OK;
}

static int pngdec_decode_frames(
    const u8 *png, int len, u16 *out, int cap_px,
    pngdec_frame *meta, int max_frames,
    pngdec_info *info, int *nframes, int *loop,
    int bg_r, int bg_g, int bg_b)
{
    return pngdec_decode_frames_core(
        png, len, out, 0, cap_px, meta, max_frames,
        info, nframes, loop, bg_r, bg_g, bg_b);
}

/* ARGB8888 twin for the host-side reference comparison */
static int pngdec_decode_frames_rgba(
    const u8 *png, int len, u32 *out, int cap_px,
    pngdec_frame *meta, int max_frames,
    pngdec_info *info, int *nframes, int *loop)
{
    return pngdec_decode_frames_core(
        png, len, 0, out, cap_px, meta, max_frames,
        info, nframes, loop, 0, 0, 0);
}
