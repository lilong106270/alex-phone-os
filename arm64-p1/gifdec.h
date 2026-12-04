/* gifdec.h - GIF decoder (CompuServe GIF87a / GIF89a),
   written from the specification for GIF-S1: the guest
   browser's third image format (WEB-S2 did PNG, JPEG-S1
   did JPEG; the libpng intro page's one GIF was the last
   placeholder holdout).
 *
 * Coverage: global and local colour tables (2..256
 * entries), LZW compression with the full variable code
 * width growth to 12 bits and the deferred-clear regime,
 * interlaced frames (the four GIF row passes), Graphic
 * Control transparency (a transparent index composites
 * over white, the same convention pngdec.h uses for
 * alpha), and all other extension blocks skipped by
 * their sub-block chains (comments, plain text,
 * application data). Only the FIRST frame is decoded:
 * animation is not supported, later frames are not even
 * parsed (info.frames therefore reports 1 once an image
 * has decoded). A frame smaller than the logical screen
 * is drawn at its offset onto a white canvas - again the
 * pngdec over-white convention.
 *
 * GIF is lossless, so unlike jpegdec.h there is no
 * tolerance story: the host test (tools/gif_test.c)
 * compares this decoder's RGB565 output pixel-for-pixel
 * against Pillow's decode of the same files.
 *
 * Size discipline mirrors pngdec.h: images over
 * GIFDEC_MAX_W x GIFDEC_MAX_H are rejected; every
 * failure is an error code, never a crash or OOM.
 *
 * Integer arithmetic only. The includer must typedef
 * u8/u16/u32 before including this header, and include
 * it exactly once. The same file is compiled by the
 * host-side test (tools/gif_test.c) so the guest runs
 * bit-identical code to the one validated on the host. */

/* ---------------- errors ---------------- */
#define GIFDEC_OK            0
#define GIFDEC_E_SIGNATURE   1 /* not a GIF */
#define GIFDEC_E_TRUNC       2 /* input ends early */
#define GIFDEC_E_FORMAT      3 /* bad block structure */
#define GIFDEC_E_UNSUP       4 /* unsupported feature */
#define GIFDEC_E_TOOBIG      5 /* dimensions over cap */
#define GIFDEC_E_LZW         6 /* LZW stream invalid */
#define GIFDEC_E_NOIMAGE     7 /* no image descriptor */
#define GIFDEC_E_CAP         9 /* caller pixel capacity */

#define GIFDEC_MAX_W 1024
#define GIFDEC_MAX_H 1024

typedef struct {
    int w, h;       /* logical screen (canvas) size */
    int fw, fh;     /* first frame size */
    int colors;     /* active palette entries */
    int trans;      /* transparent index, -1 = none */
    int interlaced; /* first frame is interlaced */
    int frames;     /* frames decoded: 1 (first only) */
} gifdec_info;

/* first frame's palette indices, before deinterlacing */
static u8 gifdec_idx[GIFDEC_MAX_W * GIFDEC_MAX_H];
static u8 gifdec_pal[256 * 3];

/* ---------------- LZW ----------------
   The compressed data arrives as sub-blocks: a length
   byte (1..255) then that many bytes, ended by a zero
   length. Codes are packed LSB-first across the byte
   stream the sub-blocks concatenate into. */
typedef struct {
    const u8 *data;
    int len;
    int pos;      /* next raw byte in data[] */
    int sub_left; /* bytes left in the current sub-block */
    int done;     /* block terminator seen */
    u32 bitbuf;
    int bitcnt;
    int err;
} gif_lzw;

/* next byte of the sub-block stream, -1 at the end */
static int gif_lzw_byte(gif_lzw *s)
{
    if (s->done)
        return -1;
    if (s->sub_left == 0) {
        int n;
        if (s->pos >= s->len)
            return -1;
        n = s->data[s->pos++];
        if (n == 0) {
            s->done = 1;
            return -1;
        }
        s->sub_left = n;
    }
    if (s->pos >= s->len)
        return -1;
    s->sub_left--;
    return s->data[s->pos++];
}

static int gif_lzw_bits(gif_lzw *s, int need)
{
    u32 v;
    while (s->bitcnt < need) {
        int b = gif_lzw_byte(s);
        if (b < 0) {
            s->err = 1;
            return 0;
        }
        s->bitbuf |= (u32)b << s->bitcnt;
        s->bitcnt += 8;
    }
    v = s->bitbuf & ((1u << need) - 1u);
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return (int)v;
}

/* LZW-decode the frame at the reader's current position
   into idx[0..npix). Returns GIFDEC_OK or an error. */
static int gifdec_lzw_decode(gif_lzw *s, int mincode,
                             u8 *idx, int npix)
{
    static short prefix[4096];
    static u8 suffix[4096];
    static u8 stack[4096 + 1];
    int clear = 1 << mincode;
    int eoi = clear + 1;
    int next, width, old, first, out = 0;
    if (mincode < 2 || mincode > 8)
        return GIFDEC_E_FORMAT;
    next = eoi + 1;
    width = mincode + 1;
    old = -1;
    first = 0;
    for (;;) {
        int code = gif_lzw_bits(s, width);
        if (s->err)
            return GIFDEC_E_TRUNC;
        if (code == clear) {
            next = eoi + 1;
            width = mincode + 1;
            old = -1;
            continue;
        }
        if (code == eoi)
            break;
        if (old < 0) {
            /* first code after a clear: a root literal */
            if (code >= clear)
                return GIFDEC_E_LZW;
            if (out >= npix)
                return GIFDEC_E_LZW;
            idx[out++] = (u8)code;
            old = code;
            first = code;
            continue;
        }
        {
            int sp = 0, cur;
            if (code > next)
                return GIFDEC_E_LZW;
            if (code == next) {
                /* KwKwK: the string is the previous string
                   plus its own first character */
                stack[sp++] = (u8)first;
                cur = old;
            } else {
                cur = code;
            }
            while (cur >= clear) {
                if (sp >= 4096)
                    return GIFDEC_E_LZW;
                stack[sp++] = suffix[cur];
                cur = prefix[cur];
            }
            /* cur is the root literal = the string's
               first character */
            first = cur;
            if (out + sp + 1 > npix)
                return GIFDEC_E_LZW;
            idx[out++] = (u8)cur;
            while (sp > 0)
                idx[out++] = stack[--sp];
            /* add prev-string + first-char as the next
               dictionary entry; a full dictionary simply
               stops growing until the next clear (the
               deferred-clear regime) */
            if (next < 4096) {
                prefix[next] = (short)old;
                suffix[next] = (u8)first;
                next++;
                if (next == (1 << width) && width < 12)
                    width++;
            }
            old = code;
        }
    }
    if (out < npix)
        return GIFDEC_E_TRUNC; /* stream ended mid-frame */
    return GIFDEC_OK;
}

/* ---------------- GIF ---------------- */
static int gifdec_u16le(const u8 *p)
{
    return p[0] | (p[1] << 8);
}

/* skip a sub-block chain at *pos; 0 ok, -1 truncated */
static int gifdec_skip_sub(const u8 *gif, int len, int *pos)
{
    for (;;) {
        int n;
        if (*pos >= len)
            return -1;
        n = gif[(*pos)++];
        if (n == 0)
            return 0;
        if (*pos + n > len)
            return -1;
        *pos += n;
    }
}

/* Decode gif[0..len) into out[] as RGB565 (capacity cap_px
   pixels, counted against the logical screen). Returns
   GIFDEC_OK or an error code; info (when non-NULL) is
   filled with what was learned either way. */
static int gifdec_decode(const u8 *gif, int len, u16 *out,
                         int cap_px, gifdec_info *info)
{
    int pos, w = 0, h = 0, gct_n = 0, i;
    int trans = -1; /* from the GCE preceding the frame */
    if (info) {
        info->w = info->h = info->fw = info->fh = 0;
        info->colors = 0;
        info->trans = -1;
        info->interlaced = 0;
        info->frames = 0;
    }
    if (len < 6)
        return GIFDEC_E_TRUNC;
    if (gif[0] != 'G' || gif[1] != 'I' || gif[2] != 'F' ||
        gif[3] != '8' || (gif[4] != '7' && gif[4] != '9') ||
        gif[5] != 'a')
        return GIFDEC_E_SIGNATURE;
    if (len < 13)
        return GIFDEC_E_TRUNC;
    w = gifdec_u16le(gif + 6);
    h = gifdec_u16le(gif + 8);
    if (w < 1 || h < 1)
        return GIFDEC_E_FORMAT;
    if (w > GIFDEC_MAX_W || h > GIFDEC_MAX_H)
        return GIFDEC_E_TOOBIG;
    if (w * h > cap_px)
        return GIFDEC_E_CAP;
    if (info) {
        info->w = w;
        info->h = h;
    }
    pos = 13;
    if (gif[10] & 0x80) { /* global colour table */
        gct_n = 1 << ((gif[10] & 7) + 1);
        if (pos + 3 * gct_n > len)
            return GIFDEC_E_TRUNC;
        for (i = 0; i < 3 * gct_n; i++)
            gifdec_pal[i] = gif[pos + i];
        pos += 3 * gct_n;
    }
    for (;;) {
        int sep;
        if (pos >= len)
            return GIFDEC_E_TRUNC;
        sep = gif[pos++];
        if (sep == 0x3B) /* trailer: no image at all */
            return GIFDEC_E_NOIMAGE;
        if (sep == 0x21) { /* extension block */
            int label;
            if (pos >= len)
                return GIFDEC_E_TRUNC;
            label = gif[pos++];
            /* every extension body is a sub-block chain;
               the Graphic Control block is a single
               4-byte first sub-block: parse it, then the
               generic skip handles the rest (just the
               terminator, for a well-formed GCE) */
            if (label == 0xF9) {
                if (pos >= len)
                    return GIFDEC_E_TRUNC;
                if (gif[pos] == 4 && pos + 5 <= len) {
                    int packed = gif[pos + 1];
                    trans = (packed & 1) ? gif[pos + 4] : -1;
                }
            }
            if (gifdec_skip_sub(gif, len, &pos) != 0)
                return GIFDEC_E_TRUNC;
            continue;
        }
        if (sep != 0x2C)
            return GIFDEC_E_FORMAT;
        /* ---- image descriptor ---- */
        {
            int fx, fy, fw, fh, packed, pal_n, interlaced;
            const u8 *pal = gifdec_pal;
            gif_lzw s;
            int rc, x, y;
            if (pos + 9 > len)
                return GIFDEC_E_TRUNC;
            fx = gifdec_u16le(gif + pos);
            fy = gifdec_u16le(gif + pos + 2);
            fw = gifdec_u16le(gif + pos + 4);
            fh = gifdec_u16le(gif + pos + 6);
            packed = gif[pos + 8];
            pos += 9;
            if (fw < 1 || fh < 1)
                return GIFDEC_E_FORMAT;
            if (fw > GIFDEC_MAX_W || fh > GIFDEC_MAX_H ||
                (long)fw * fh > (long)GIFDEC_MAX_W * GIFDEC_MAX_H)
                return GIFDEC_E_TOOBIG;
            pal_n = gct_n;
            if (packed & 0x80) { /* local colour table:
                                    decode is one-shot, so
                                    it simply replaces the
                                    global table copy */
                pal_n = 1 << ((packed & 7) + 1);
                if (pos + 3 * pal_n > len)
                    return GIFDEC_E_TRUNC;
                for (i = 0; i < 3 * pal_n; i++)
                    gifdec_pal[i] = gif[pos + i];
                pos += 3 * pal_n;
                pal = gifdec_pal;
            }
            if (pal_n == 0)
                return GIFDEC_E_FORMAT; /* no palette at all */
            interlaced = (packed & 0x40) != 0;
            if (pos >= len)
                return GIFDEC_E_TRUNC;
            s.data = gif;
            s.len = len;
            s.pos = pos + 1; /* past the min-code-size byte */
            s.sub_left = 0;
            s.done = 0;
            s.bitbuf = 0;
            s.bitcnt = 0;
            s.err = 0;
            rc = gifdec_lzw_decode(&s, gif[pos], gifdec_idx,
                                   fw * fh);
            if (rc != GIFDEC_OK)
                return rc;
            if (info) {
                info->fw = fw;
                info->fh = fh;
                info->colors = pal_n;
                info->trans = trans;
                info->interlaced = interlaced;
                info->frames = 1;
            }
            /* white canvas (the over-white convention),
               then the frame at its offset, clipped.
               The LZW output rows are in STORED order:
               for an interlaced frame that is the four
               GIF passes (rows 0,8,.. then 4,12,.. then
               2,6,.. then 1,3,..), so each stored row is
               mapped forward to its canvas row. */
            for (i = 0; i < w * h; i++)
                out[i] = 0xFFFF;
            {
                static const int istart[4] = {0, 4, 2, 1};
                static const int istep[4] = {8, 8, 4, 2};
                int counts[4];
                if (interlaced) {
                    int p;
                    for (p = 0; p < 4; p++)
                        counts[p] = fh > istart[p]
                            ? (fh - 1 - istart[p]) / istep[p] + 1
                            : 0;
                }
                for (y = 0; y < fh; y++) {
                    int ry = y, cy;
                    if (interlaced) {
                        /* stateless: find the pass this
                           stored row belongs to from the
                           cumulative pass row counts */
                        int acc = 0, p = 0;
                        while (p < 3 && y >= acc + counts[p]) {
                            acc += counts[p];
                            p++;
                        }
                        ry = istart[p] + (y - acc) * istep[p];
                    }
                    cy = fy + ry;
                    if (cy < 0 || cy >= h)
                        continue;
                    for (x = 0; x < fw; x++) {
                        int cx = fx + x;
                        int idx;
                        u16 px;
                        if (cx < 0 || cx >= w)
                            continue;
                        idx = gifdec_idx[y * fw + x];
                        if (idx == trans)
                            continue; /* stays white */
                        if (idx < pal_n) {
                            int r = pal[idx * 3];
                            int g = pal[idx * 3 + 1];
                            int b = pal[idx * 3 + 2];
                            px = (u16)(((r >> 3) << 11) |
                                       ((g >> 2) << 5) |
                                       (b >> 3));
                        } else {
                            px = 0; /* beyond the table:
                                       black, as a zero-
                                       padded palette reads
                                       in Pillow */
                        }
                        out[cy * w + cx] = px;
                    }
                }
            }
            (void)pal;
            return GIFDEC_OK;
        }
    }
}

/* ---------------- multi-frame (GIFANIM-S1) ----------------
   Animation: the whole frame sequence decoded and
   composited onto the logical-screen canvas, one full
   canvas per frame, honouring each frame's Graphic
   Control delay + disposal method and the NETSCAPE2.0
   looping extension. gifdec_decode above is untouched
   (the static path: gallery, single-frame pages, the
   GIF-S1 self-test vectors).

   Semantics, stated once here:
   - Canvas starts filled with the background colour
     (the GCT entry at the LSD background index; white
     when there is no GCT - the over-white convention).
   - A frame's transparent index leaves the canvas
     showing through, as in gifdec_decode.
   - Disposal applies AFTER the frame's display period,
     before the next frame is drawn: 0/1 (and any value
     above 3) leave the canvas; 2 restores the frame's
     rectangle to the background colour; 3 restores the
     canvas to its state before this frame was drawn.
   - Delay clamp (the browser rule): a GCE delay of
     0 or 1 centiseconds (0 / 10 ms - the "<10 ms"
     case included) plays as 100 ms; larger delays
     play as delay x 10 ms.
   - Loop count: the NETSCAPE2.0 value; -1 when the
     extension is absent (play once), 0 = forever,
     n > 0 = n EXTRA repeats (n+1 plays in total).

   Limits, all reported, never silently absorbed:
   at most GIFDEC_MAX_FRAMES frames and at most cap_px
   canvas pixels in total (frames x w x h); a GIF
   beyond either returns GIFDEC_E_TOOMANY (with
   *nframes still set to the true frame count) and
   the caller falls back to the static first frame.
   A stream that breaks after at least one whole frame
   decodes as the frames up to the break (browsers do
   the same); a break in frame 0 is the error itself. */

#define GIFDEC_MAX_FRAMES 32
#define GIFDEC_E_TOOMANY  10 /* frame/pixel budget exceeded */

typedef struct {
    int delay_ms;  /* display time, after the clamp */
    int disposal;  /* GCE disposal as stored, 0..7 */
    int fx, fy, fw, fh; /* frame rectangle */
} gifdec_frame;

/* working canvases for the compositing pass: the live
   canvas and the pre-frame copy disposal 3 restores */
static u16 gifdec_canvas[GIFDEC_MAX_W * GIFDEC_MAX_H];
static u16 gifdec_saved[GIFDEC_MAX_W * GIFDEC_MAX_H];
static u8 gifdec_gct[256 * 3];
static u8 gifdec_lct[256 * 3];

static int gifdec_clamp_delay_ms(int cs)
{
    if (cs <= 1)
        return 100;
    return cs * 10;
}

/* header + GCT for the frames path (own palette copies:
   gifdec_pal belongs to gifdec_decode and is not
   touched here). Returns a GIFDEC_E_* code. */
static int gifdec_frames_header(const u8 *gif, int len,
                                int *w, int *h, int *gct_n,
                                int *bg, int *pos)
{
    int i, n = 0;
    if (len < 6)
        return GIFDEC_E_TRUNC;
    if (gif[0] != 'G' || gif[1] != 'I' || gif[2] != 'F' ||
        gif[3] != '8' || (gif[4] != '7' && gif[4] != '9') ||
        gif[5] != 'a')
        return GIFDEC_E_SIGNATURE;
    if (len < 13)
        return GIFDEC_E_TRUNC;
    *w = gifdec_u16le(gif + 6);
    *h = gifdec_u16le(gif + 8);
    if (*w < 1 || *h < 1)
        return GIFDEC_E_FORMAT;
    if (*w > GIFDEC_MAX_W || *h > GIFDEC_MAX_H)
        return GIFDEC_E_TOOBIG;
    *bg = gif[11];
    *pos = 13;
    if (gif[10] & 0x80) {
        n = 1 << ((gif[10] & 7) + 1);
        if (*pos + 3 * n > len)
            return GIFDEC_E_TRUNC;
        for (i = 0; i < 3 * n; i++)
            gifdec_gct[i] = gif[*pos + i];
        *pos += 3 * n;
    }
    *gct_n = n;
    return GIFDEC_OK;
}

/* one block-stream step for the frames path. *sep is
   the separator byte just consumed; on entry *pos is
   right past it. For a GCE (label 0xF9) the pending
   control values are updated; for an application
   extension the NETSCAPE loop count is captured;
   every other extension is skipped. For an image
   descriptor the frame's geometry is returned via
   fx..fh/packed and *pos ends on the LZW minimum
   code-size byte (image data NOT consumed). Returns:
   1 = image descriptor, 0 = extension consumed,
   -1 = trailer (end), or -GIFDEC_E_* on error. */
static int gifdec_frames_step(const u8 *gif, int len,
                              int sep, int *pos,
                              int *delay_cs, int *disposal,
                              int *trans, int *loop,
                              int *fx, int *fy, int *fw,
                              int *fh, int *packed)
{
    if (sep == 0x3B)
        return -1;
    if (sep == 0x21) {
        int label, p;
        if (*pos >= len)
            return -GIFDEC_E_TRUNC;
        label = gif[(*pos)++];
        p = *pos;
        if (label == 0xF9) {
            if (p < len && gif[p] == 4 && p + 5 <= len) {
                int pk = gif[p + 1];
                *disposal = (pk >> 2) & 7;
                *delay_cs = gifdec_u16le(gif + p + 2);
                *trans = (pk & 1) ? gif[p + 4] : -1;
            }
            if (gifdec_skip_sub(gif, len, pos) != 0)
                return -GIFDEC_E_TRUNC;
            return 0;
        }
        if (label == 0xFF) {
            /* application extension: an 11-byte first
               sub-block names the app; NETSCAPE2.0 /
               ANIMEXTS1.0 carry a 3-byte sub-block
               [1, loop_lo, loop_hi] */
            int netscape = 0;
            if (p < len && gif[p] == 11 && p + 12 <= len &&
                ((gif[p + 1] == 'N' && gif[p + 2] == 'E' &&
                  gif[p + 3] == 'T' && gif[p + 4] == 'S' &&
                  gif[p + 5] == 'C' && gif[p + 6] == 'A' &&
                  gif[p + 7] == 'P' && gif[p + 8] == 'E') ||
                 (gif[p + 1] == 'A' && gif[p + 2] == 'N' &&
                  gif[p + 3] == 'I' && gif[p + 4] == 'M' &&
                  gif[p + 5] == 'E' && gif[p + 6] == 'X' &&
                  gif[p + 7] == 'T' && gif[p + 8] == 'S')))
                netscape = 1;
            for (;;) {
                int n;
                if (*pos >= len)
                    return -GIFDEC_E_TRUNC;
                n = gif[(*pos)++];
                if (n == 0)
                    break;
                if (*pos + n > len)
                    return -GIFDEC_E_TRUNC;
                if (netscape && n == 3 &&
                    gif[*pos] == 1)
                    *loop = gifdec_u16le(gif + *pos + 1);
                *pos += n;
            }
            return 0;
        }
        if (gifdec_skip_sub(gif, len, pos) != 0)
            return -GIFDEC_E_TRUNC;
        return 0;
    }
    if (sep != 0x2C)
        return -GIFDEC_E_FORMAT;
    if (*pos + 9 > len)
        return -GIFDEC_E_TRUNC;
    *fx = gifdec_u16le(gif + *pos);
    *fy = gifdec_u16le(gif + *pos + 2);
    *fw = gifdec_u16le(gif + *pos + 4);
    *fh = gifdec_u16le(gif + *pos + 6);
    *packed = gif[*pos + 8];
    *pos += 9;
    if (*fw < 1 || *fh < 1)
        return -GIFDEC_E_FORMAT;
    if (*fw > GIFDEC_MAX_W || *fh > GIFDEC_MAX_H ||
        (long)*fw * *fh > (long)GIFDEC_MAX_W * GIFDEC_MAX_H)
        return -GIFDEC_E_TOOBIG;
    return 1;
}

/* draw the frame whose indices sit in gifdec_idx onto
   the canvas (the same forward interlace mapping and
   clipping as gifdec_decode) */
static void gifdec_draw_frame(u16 *canvas, int w, int h,
                              int fx, int fy, int fw, int fh,
                              int interlaced,
                              const u8 *pal, int pal_n,
                              int trans)
{
    static const int istart[4] = {0, 4, 2, 1};
    static const int istep[4] = {8, 8, 4, 2};
    int counts[4], x, y, p;
    if (interlaced)
        for (p = 0; p < 4; p++)
            counts[p] = fh > istart[p]
                ? (fh - 1 - istart[p]) / istep[p] + 1 : 0;
    for (y = 0; y < fh; y++) {
        int ry = y, cy;
        if (interlaced) {
            int acc = 0, pp = 0;
            while (pp < 3 && y >= acc + counts[pp]) {
                acc += counts[pp];
                pp++;
            }
            ry = istart[pp] + (y - acc) * istep[pp];
        }
        cy = fy + ry;
        if (cy < 0 || cy >= h)
            continue;
        for (x = 0; x < fw; x++) {
            int cx = fx + x, idx;
            if (cx < 0 || cx >= w)
                continue;
            idx = gifdec_idx[y * fw + x];
            if (idx == trans)
                continue;
            if (idx < pal_n) {
                int r = pal[idx * 3];
                int g = pal[idx * 3 + 1];
                int b = pal[idx * 3 + 2];
                canvas[cy * w + cx] =
                    (u16)(((r >> 3) << 11) |
                          ((g >> 2) << 5) | (b >> 3));
            } else {
                canvas[cy * w + cx] = 0;
            }
        }
    }
}

/* Decode the whole sequence. out[] receives *nframes
   composited canvases (frame f at out + f*w*h).
   meta[] (caller-sized to max_frames) receives the
   per-frame delay/disposal/rect. *loop receives the
   NETSCAPE count (-1 = absent). GIFDEC_E_TOOMANY
   leaves *nframes at the true count for the caller's
   static fallback. */
static int gifdec_decode_frames(const u8 *gif, int len,
                                u16 *out, int cap_px,
                                gifdec_frame *meta,
                                int max_frames,
                                gifdec_info *info,
                                int *nframes, int *loop)
{
    int w = 0, h = 0, gct_n = 0, bg = 0, pos = 0, rc, i;
    int count = 0, delay_cs = 0, disposal = 0, trans = -1;
    int fx = 0, fy = 0, fw = 0, fh = 0, packed = 0;
    *nframes = 0;
    *loop = -1;
    if (info) {
        info->w = info->h = info->fw = info->fh = 0;
        info->colors = 0;
        info->trans = -1;
        info->interlaced = 0;
        info->frames = 0;
    }
    rc = gifdec_frames_header(gif, len, &w, &h, &gct_n,
                              &bg, &pos);
    if (rc != GIFDEC_OK)
        return rc;
    if (info) {
        info->w = w;
        info->h = h;
    }
    /* pass 1: walk the block stream, collect metadata
       (image data skipped by its sub-block chain) */
    for (;;) {
        int sep, st;
        if (pos >= len) {
            rc = GIFDEC_E_TRUNC;
            goto scan_done;
        }
        sep = gif[pos++];
        st = gifdec_frames_step(gif, len, sep, &pos,
                                &delay_cs, &disposal,
                                &trans, loop,
                                &fx, &fy, &fw, &fh,
                                &packed);
        if (st == -1)
            break;
        if (st < 0) {
            rc = -st;
            goto scan_done;
        }
        if (st == 1) {
            if (count < max_frames) {
                gifdec_frame *m = &meta[count];
                m->delay_ms = gifdec_clamp_delay_ms(delay_cs);
                m->disposal = disposal;
                m->fx = fx;
                m->fy = fy;
                m->fw = fw;
                m->fh = fh;
            }
            count++;
            delay_cs = 0;
            disposal = 0;
            trans = -1;
            /* skip the local table + image data */
            if (packed & 0x80) {
                int n = 1 << ((packed & 7) + 1);
                if (pos + 3 * n > len) {
                    rc = GIFDEC_E_TRUNC;
                    goto scan_done;
                }
                pos += 3 * n;
            }
            if (pos >= len) {
                rc = GIFDEC_E_TRUNC;
                goto scan_done;
            }
            pos++; /* the LZW minimum code size */
            if (gifdec_skip_sub(gif, len, &pos) != 0) {
                rc = GIFDEC_E_TRUNC;
                goto scan_done;
            }
        }
    }
    rc = GIFDEC_OK;
scan_done:
    *nframes = count;
    if (rc != GIFDEC_OK)
        return rc;
    if (count == 0)
        return GIFDEC_E_NOIMAGE;
    if (count > max_frames ||
        (long)count * w * h > (long)cap_px)
        return GIFDEC_E_TOOMANY;
    /* pass 2: decode + composite */
    {
        u16 bgpx = 0xFFFF;
        int prev_disposal = 0, prev_fx = 0, prev_fy = 0,
            prev_fw = 0, prev_fh = 0, done = 0;
        if (gct_n > 0 && bg < gct_n) {
            int r = gifdec_gct[bg * 3];
            int g = gifdec_gct[bg * 3 + 1];
            int b = gifdec_gct[bg * 3 + 2];
            bgpx = (u16)(((r >> 3) << 11) |
                         ((g >> 2) << 5) | (b >> 3));
        }
        for (i = 0; i < w * h; i++)
            gifdec_canvas[i] = bgpx;
        /* re-walk from just past the header */
        rc = gifdec_frames_header(gif, len, &w, &h,
                                  &gct_n, &bg, &pos);
        if (rc != GIFDEC_OK)
            return rc;
        delay_cs = 0;
        disposal = 0;
        trans = -1;
        for (;;) {
            int sep, st, f = done;
            if (pos >= len)
                break;
            sep = gif[pos++];
            st = gifdec_frames_step(gif, len, sep, &pos,
                                    &delay_cs, &disposal,
                                    &trans, loop,
                                    &fx, &fy, &fw, &fh,
                                    &packed);
            if (st == -1)
                break;
            if (st < 0)
                break; /* structure broke mid-stream:
                          keep the frames decoded so far */
            if (st == 0)
                continue;
            /* an image descriptor: apply the PREVIOUS
               frame's disposal, snapshot when this
               frame's own disposal is 3, then decode */
            if (f > 0) {
                if (prev_disposal == 2) {
                    int x, y;
                    for (y = prev_fy; y < prev_fy + prev_fh;
                         y++) {
                        if (y < 0 || y >= h)
                            continue;
                        for (x = prev_fx;
                             x < prev_fx + prev_fw; x++) {
                            if (x < 0 || x >= w)
                                continue;
                            gifdec_canvas[y * w + x] =
                                bgpx;
                        }
                    }
                } else if (prev_disposal == 3) {
                    for (i = 0; i < w * h; i++)
                        gifdec_canvas[i] = gifdec_saved[i];
                }
            }
            if (disposal == 3)
                for (i = 0; i < w * h; i++)
                    gifdec_saved[i] = gifdec_canvas[i];
            {
                const u8 *pal = gifdec_gct;
                int pal_n = gct_n;
                gif_lzw s;
                int drc;
                if (packed & 0x80) {
                    int n = 1 << ((packed & 7) + 1), k;
                    if (pos + 3 * n > len)
                        break;
                    for (k = 0; k < 3 * n; k++)
                        gifdec_lct[k] = gif[pos + k];
                    pos += 3 * n;
                    pal = gifdec_lct;
                    pal_n = n;
                }
                if (pal_n == 0)
                    break; /* no palette: malformed */
                if (pos >= len)
                    break;
                s.data = gif;
                s.len = len;
                s.pos = pos + 1;
                s.sub_left = 0;
                s.done = 0;
                s.bitbuf = 0;
                s.bitcnt = 0;
                s.err = 0;
                drc = gifdec_lzw_decode(&s, gif[pos],
                                        gifdec_idx, fw * fh);
                if (drc != GIFDEC_OK) {
                    if (f == 0)
                        return drc;
                    break; /* truncate the sequence */
                }
                gifdec_draw_frame(gifdec_canvas, w, h,
                                  fx, fy, fw, fh,
                                  (packed & 0x40) != 0,
                                  pal, pal_n, trans);
                for (i = 0; i < w * h; i++)
                    out[f * w * h + i] = gifdec_canvas[i];
                if (f == 0 && info) {
                    info->fw = fw;
                    info->fh = fh;
                    info->colors = pal_n;
                    info->trans = trans;
                    info->interlaced =
                        (packed & 0x40) != 0;
                }
                done++;
                prev_disposal = disposal;
                prev_fx = fx;
                prev_fy = fy;
                prev_fw = fw;
                prev_fh = fh;
                delay_cs = 0;
                disposal = 0;
                trans = -1;
                /* step past the LZW stream: the decoder
                   does not report where it stopped, so
                   re-locate the stream end from the
                   descriptor position */
                {
                    /* s.pos/s.sub_left track the reader:
                       after EOI the reader may sit inside
                       the last sub-block; the stream ends
                       at the next sub-block boundary -
                       recompute by walking sub-blocks
                       from the data start */
                    int p2 = pos + 1; /* past min code */
                    /* NOTE: gifdec_lzw_decode consumed
                       from pos+1; the sub-block walk
                       must start there too */
                    if (gifdec_skip_sub(gif, len, &p2) != 0)
                        break;
                    pos = p2;
                }
                if (done >= count)
                    break;
            }
        }
        *nframes = done;
        if (info)
            info->frames = done;
        if (done == 0)
            return GIFDEC_E_NOIMAGE;
        return GIFDEC_OK;
    }
}
