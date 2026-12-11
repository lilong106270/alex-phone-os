/* webpdec.h - WebP decoder (RIFF container + VP8
   intra-only frame decode, RFC 6386; VP8L lossless and
   ALPH since WEBP-S2), written for WEBP-S1 from the VP8
   specification, following the reference decoder's
   (libwebp 1.4.0) exact arithmetic wherever the spec
   leaves implementation freedom, so the guest output
   can be compared against Pillow's decode (which wraps
   the same libwebp) pixel by pixel.
 *
 * Coverage: "WEBP" RIFF files whose image chunk is a
 * plain "VP8 " (lossy) key frame: frame header, segment
 * header (segment quantizer/filter deltas, segment map),
 * filter header (simple and complex loop filters, level
 * and mode deltas), 1/2/4/8 token partitions, coefficient
 * probability updates, 16x16 and 4x4 intra prediction,
 * chroma prediction, the full in-loop deblocking filter,
 * and fancy (bilinear) chroma upsampling for the
 * YUV420 -> RGB conversion - i.e. the reference decoder's
 * default output path, integer arithmetic only.
 * WEBP-S2 adds "VP8L" lossless images (full bitstream:
 * transforms, meta prefix groups, LZ77, color cache)
 * and "ALPH" alpha chunks next to a VP8 frame; see the
 * VP8L section header below for its exact semantics and
 * limits. Alpha reaches the caller through
 * webpdec_decode_rgba8888 (verbatim) and
 * webpdec_decode_bg (composited over a caller-chosen
 * background); the historical opaque entries composite
 * alpha-bearing pictures over white.
 *
 * ANIM-S1 adds animated WebP (VP8X + ANIM/ANMF);
 * see the animated section below for its semantics.
 *
 * Explicitly NOT covered (residuals, reported as
 * unsupported instead of decoded wrong):
 *  - EXIF/XMP/ICCP metadata chunks: skipped,
 *  - inter (non-key) frames: error 4,
 *  - VP8 "RGB" colorspace marker: read and ignored,
 *    exactly like the reference decoder.
 *
 * Loop filter decision (the task's allowed trade-off):
 * implemented in FULL (both simple and complex forms,
 * luma and chroma), because the reference comparison is
 * pixel-level and the filter is part of the coded
 * picture, not an optional post-process.
 *
 * Dithering: not applied. The reference applies it only
 * when the caller passes options with a non-zero
 * dithering strength; Pillow's plain decode passes none,
 * so the compared output is dither-free on both sides.
 *
 * Truncation discipline: the boolean readers feed zero
 * bits past a partition's end but flag it, and the flag
 * is checked after every macroblock row's mode parse and
 * after every macroblock's residual parse - the same
 * points where the reference decoder reports a premature
 * end of stream (error 2 here).
 *
 * Size discipline: images over WEBPDEC_MAX_W x
 * WEBPDEC_MAX_H are rejected (error 5); the caller's
 * pixel capacity is checked too (error 9) - the caller
 * falls back to a placeholder, never a crash or OOM.
 *
 * The includer must typedef u8/u16/u32/u64 before
 * including this header, and include it exactly once. The same file is compiled by
 * the host-side test (tools/webp_test.c) so the guest
 * runs bit-identical code to the one validated against
 * Pillow on the host. */

/* ---------------- errors ---------------- */
#define WEBPDEC_OK            0
#define WEBPDEC_E_SIGNATURE   1 /* not a RIFF/WEBP file */
#define WEBPDEC_E_TRUNC       2 /* input ends early */
#define WEBPDEC_E_FORMAT      3 /* bad chunk/frame structure */
#define WEBPDEC_E_UNSUP       4 /* animation/inter frame */
#define WEBPDEC_E_TOOBIG      5 /* dimensions over cap */
#define WEBPDEC_E_ENTROPY     6 /* entropy stream invalid */
#define WEBPDEC_E_NOIMG       7 /* no VP8 image chunk */
#define WEBPDEC_E_CAP         9 /* caller pixel capacity too small */

#define WEBPDEC_MAX_W 1024
#define WEBPDEC_MAX_H 1024

typedef struct {
    int w, h;          /* image dimensions */
    int alpha;         /* VP8X alpha flag was present */
    int filter_type;   /* 0 none, 1 simple, 2 complex */
    int partitions;    /* token partition count */
    int lossless;      /* WEBP-S2: picture is VP8L */
    int alpha_present; /* WEBP-S2: alpha data was decoded */
    int frames;        /* ANIM-S1: ANMF count (1 = still) */
    int animated;      /* ANIM-S1: VP8X anim / ANMF present */
    int loop;          /* ANIM-S1: gifdec loop convention */
} webpdec_info;

/* ---------------- boolean decoder ----------------
   The VP8 arithmetic coder, transcribed from the
   reference algorithm (libvpx dboolhuff semantics):
   64-bit value window, range in [128, 255] after each
   normalization, split = 1 + ((range - 1) * prob >> 8). */
typedef struct {
    const u8 *next;    /* next byte to load */
    const u8 *end;     /* one past the partition's end */
    u64 value;
    int count;         /* buffered bits minus 8 */
    u32 range;
    int eof;           /* a load past the end was needed */
} webp_bd;

static void webp_bd_fill(webp_bd *b)
{
    /* Called only when the bit window is exhausted (count < 0).
     * eof is raised only when a read genuinely needs bits past
     * the end of the partition (libwebp VP8LoadFinalBytes
     * semantics); merely loading the last available bytes into
     * the window is not an overrun. */
    if (b->next >= b->end) {
        b->eof = 1;
        b->count += 0x40000000; /* poison, as libvpx */
        return;
    }
    while (b->count <= 48 && b->next < b->end) {
        int shift = 48 - b->count;
        b->value |= (u64)(*b->next++) << shift;
        b->count += 8;
    }
    if (b->next >= b->end)
        b->count += 0x40000000;   /* window can never refill */
}

static void webp_bd_init(webp_bd *b, const u8 *p, int len)
{
    b->next = p;
    b->end = p + len;
    b->value = 0;
    b->count = -8;
    b->range = 255;
    b->eof = 0;
    webp_bd_fill(b);
}

static int webp_bd_bit(webp_bd *b, int prob)
{
    u32 split, range;
    int bit = 0, shift = 0;
    if (b->count < 0)
        webp_bd_fill(b);
    split = 1 + (((b->range - 1) * (u32)prob) >> 8);
    range = split;
    if (b->value >= ((u64)split << 56)) {
        range = b->range - split;
        b->value -= (u64)split << 56;
        bit = 1;
    }
    while ((range << shift) < 128)
        shift++;
    b->range = range << shift;
    b->value <<= shift;
    b->count -= shift;
    return bit;
}

/* literal bits, MSB first (each bit at probability 128) */
static int webp_bd_value(webp_bd *b, int bits)
{
    int v = 0;
    while (bits-- > 0)
        v = (v << 1) | webp_bd_bit(b, 128);
    return v;
}

/* magnitude (bits at prob 128) followed by a sign bit -
   the header's signed-delta encoding */
static int webp_bd_signed(webp_bd *b, int bits)
{
    int v = webp_bd_value(b, bits);
    return webp_bd_bit(b, 128) ? -v : v;
}

/* coefficient sign: one prob-128 bit after the magnitude */
static int webp_bd_sign(webp_bd *b, int v)
{
    return webp_bd_bit(b, 128) ? -v : v;
}

/* ---------------- small helpers ---------------- */
static int webp_clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}
static int webp_sclip1(int v)   /* clamp to [-128, 127] */
{
    return v < -128 ? -128 : v > 127 ? 127 : v;
}
static int webp_sclip2(int v)   /* clamp to [-16, 15] */
{
    return v < -16 ? -16 : v > 15 ? 15 : v;
}
static int webp_abs(int v)
{
    return v < 0 ? -v : v;
}
static void webp_memset(u8 *p, int v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        p[i] = (u8)v;
}
static void webp_memcpy(u8 *d, const u8 *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* VP8 constant tables, mechanically extracted from the
   libwebp v1.4.0 (src/dec/tree_dec.c, src/dec/quant_dec.c)
   reference sources and cross-checked value-by-value
   against libvpx v1.14.1 (vp8/common/quant_common.c,
   vp8/common/vp8_entropymodedata.h): both sources agree
   on every entry (see tools/gen-webp-tables.py). */
static const u8 webp_coef_probs0[1056] = {
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 253, 136, 254,
    255, 228, 219, 128, 128, 128, 128, 128, 189, 129, 242, 255,
    227, 213, 255, 219, 128, 128, 128, 106, 126, 227, 252, 214,
    209, 255, 255, 128, 128, 128, 1, 98, 248, 255, 236, 226,
    255, 255, 128, 128, 128, 181, 133, 238, 254, 221, 234, 255,
    154, 128, 128, 128, 78, 134, 202, 247, 198, 180, 255, 219,
    128, 128, 128, 1, 185, 249, 255, 243, 255, 128, 128, 128,
    128, 128, 184, 150, 247, 255, 236, 224, 128, 128, 128, 128,
    128, 77, 110, 216, 255, 236, 230, 128, 128, 128, 128, 128,
    1, 101, 251, 255, 241, 255, 128, 128, 128, 128, 128, 170,
    139, 241, 252, 236, 209, 255, 255, 128, 128, 128, 37, 116,
    196, 243, 228, 255, 255, 255, 128, 128, 128, 1, 204, 254,
    255, 245, 255, 128, 128, 128, 128, 128, 207, 160, 250, 255,
    238, 128, 128, 128, 128, 128, 128, 102, 103, 231, 255, 211,
    171, 128, 128, 128, 128, 128, 1, 152, 252, 255, 240, 255,
    128, 128, 128, 128, 128, 177, 135, 243, 255, 234, 225, 128,
    128, 128, 128, 128, 80, 129, 211, 255, 194, 224, 128, 128,
    128, 128, 128, 1, 1, 255, 128, 128, 128, 128, 128, 128,
    128, 128, 246, 1, 255, 128, 128, 128, 128, 128, 128, 128,
    128, 255, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    198, 35, 237, 223, 193, 187, 162, 160, 145, 155, 62, 131,
    45, 198, 221, 172, 176, 220, 157, 252, 221, 1, 68, 47,
    146, 208, 149, 167, 221, 162, 255, 223, 128, 1, 149, 241,
    255, 221, 224, 255, 255, 128, 128, 128, 184, 141, 234, 253,
    222, 220, 255, 199, 128, 128, 128, 81, 99, 181, 242, 176,
    190, 249, 202, 255, 255, 128, 1, 129, 232, 253, 214, 197,
    242, 196, 255, 255, 128, 99, 121, 210, 250, 201, 198, 255,
    202, 128, 128, 128, 23, 91, 163, 242, 170, 187, 247, 210,
    255, 255, 128, 1, 200, 246, 255, 234, 255, 128, 128, 128,
    128, 128, 109, 178, 241, 255, 231, 245, 255, 255, 128, 128,
    128, 44, 130, 201, 253, 205, 192, 255, 255, 128, 128, 128,
    1, 132, 239, 251, 219, 209, 255, 165, 128, 128, 128, 94,
    136, 225, 251, 218, 190, 255, 255, 128, 128, 128, 22, 100,
    174, 245, 186, 161, 255, 199, 128, 128, 128, 1, 182, 249,
    255, 232, 235, 128, 128, 128, 128, 128, 124, 143, 241, 255,
    227, 234, 128, 128, 128, 128, 128, 35, 77, 181, 251, 193,
    211, 255, 205, 128, 128, 128, 1, 157, 247, 255, 236, 231,
    255, 255, 128, 128, 128, 121, 141, 235, 255, 225, 227, 255,
    255, 128, 128, 128, 45, 99, 188, 251, 195, 217, 255, 224,
    128, 128, 128, 1, 1, 251, 255, 213, 255, 128, 128, 128,
    128, 128, 203, 1, 248, 255, 255, 128, 128, 128, 128, 128,
    128, 137, 1, 177, 255, 224, 255, 128, 128, 128, 128, 128,
    253, 9, 248, 251, 207, 208, 255, 192, 128, 128, 128, 175,
    13, 224, 243, 193, 185, 249, 198, 255, 255, 128, 73, 17,
    171, 221, 161, 179, 236, 167, 255, 234, 128, 1, 95, 247,
    253, 212, 183, 255, 255, 128, 128, 128, 239, 90, 244, 250,
    211, 209, 255, 255, 128, 128, 128, 155, 77, 195, 248, 188,
    195, 255, 255, 128, 128, 128, 1, 24, 239, 251, 218, 219,
    255, 205, 128, 128, 128, 201, 51, 219, 255, 196, 186, 128,
    128, 128, 128, 128, 69, 46, 190, 239, 201, 218, 255, 228,
    128, 128, 128, 1, 191, 251, 255, 255, 128, 128, 128, 128,
    128, 128, 223, 165, 249, 255, 213, 255, 128, 128, 128, 128,
    128, 141, 124, 248, 255, 255, 128, 128, 128, 128, 128, 128,
    1, 16, 248, 255, 255, 128, 128, 128, 128, 128, 128, 190,
    36, 230, 255, 236, 255, 128, 128, 128, 128, 128, 149, 1,
    255, 128, 128, 128, 128, 128, 128, 128, 128, 1, 226, 255,
    128, 128, 128, 128, 128, 128, 128, 128, 247, 192, 255, 128,
    128, 128, 128, 128, 128, 128, 128, 240, 128, 255, 128, 128,
    128, 128, 128, 128, 128, 128, 1, 134, 252, 255, 255, 128,
    128, 128, 128, 128, 128, 213, 62, 250, 255, 255, 128, 128,
    128, 128, 128, 128, 55, 93, 255, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
    202, 24, 213, 235, 186, 191, 220, 160, 240, 175, 255, 126,
    38, 182, 232, 169, 184, 228, 174, 255, 187, 128, 61, 46,
    138, 219, 151, 178, 240, 170, 255, 216, 128, 1, 112, 230,
    250, 199, 191, 247, 159, 255, 255, 128, 166, 109, 228, 252,
    211, 215, 255, 174, 128, 128, 128, 39, 77, 162, 232, 172,
    180, 245, 178, 255, 255, 128, 1, 52, 220, 246, 198, 199,
    249, 220, 255, 255, 128, 124, 74, 191, 243, 183, 193, 250,
    221, 255, 255, 128, 24, 71, 130, 219, 154, 170, 243, 182,
    255, 255, 128, 1, 182, 225, 249, 219, 240, 255, 224, 128,
    128, 128, 149, 150, 226, 252, 216, 205, 255, 171, 128, 128,
    128, 28, 108, 170, 242, 183, 194, 254, 223, 255, 255, 128,
    1, 81, 230, 252, 204, 203, 255, 192, 128, 128, 128, 123,
    102, 209, 247, 188, 196, 255, 233, 128, 128, 128, 20, 95,
    153, 243, 164, 173, 255, 203, 128, 128, 128, 1, 222, 248,
    255, 216, 213, 128, 128, 128, 128, 128, 168, 175, 246, 252,
    235, 205, 255, 255, 128, 128, 128, 47, 116, 215, 255, 211,
    212, 255, 255, 128, 128, 128, 1, 121, 236, 253, 212, 214,
    255, 255, 128, 128, 128, 141, 84, 213, 252, 201, 202, 255,
    219, 128, 128, 128, 42, 80, 160, 240, 162, 185, 255, 205,
    128, 128, 128, 1, 1, 255, 128, 128, 128, 128, 128, 128,
    128, 128, 244, 1, 255, 128, 128, 128, 128, 128, 128, 128,
    128, 238, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128,
};
static const u8 webp_coef_update_probs[1056] = {
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 176, 246, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 223, 241, 252, 255,
    255, 255, 255, 255, 255, 255, 255, 249, 253, 253, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 244, 252, 255, 255, 255,
    255, 255, 255, 255, 255, 234, 254, 254, 255, 255, 255, 255,
    255, 255, 255, 255, 253, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 246, 254, 255, 255, 255, 255, 255, 255,
    255, 255, 239, 253, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255, 251,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 253, 254,
    255, 255, 255, 255, 255, 255, 255, 255, 251, 254, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 254, 255, 254, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 254, 253, 255, 254, 255,
    255, 255, 255, 255, 255, 250, 255, 254, 255, 254, 255, 255,
    255, 255, 255, 255, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    217, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 225,
    252, 241, 253, 255, 255, 254, 255, 255, 255, 255, 234, 250,
    241, 250, 253, 255, 253, 254, 255, 255, 255, 255, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 223, 254, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 238, 253, 254, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 248, 254, 255, 255, 255,
    255, 255, 255, 255, 255, 249, 254, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 253, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 247, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255, 252,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 254, 254,
    255, 255, 255, 255, 255, 255, 255, 255, 253, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 254, 253, 255, 255, 255,
    255, 255, 255, 255, 255, 250, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    186, 251, 250, 255, 255, 255, 255, 255, 255, 255, 255, 234,
    251, 244, 254, 255, 255, 255, 255, 255, 255, 255, 251, 251,
    243, 253, 254, 255, 254, 255, 255, 255, 255, 255, 253, 254,
    255, 255, 255, 255, 255, 255, 255, 255, 236, 253, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 251, 253, 253, 254, 254,
    255, 255, 255, 255, 255, 255, 255, 254, 254, 255, 255, 255,
    255, 255, 255, 255, 255, 254, 254, 254, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 254,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    248, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 250,
    254, 252, 254, 255, 255, 255, 255, 255, 255, 255, 248, 254,
    249, 253, 255, 255, 255, 255, 255, 255, 255, 255, 253, 253,
    255, 255, 255, 255, 255, 255, 255, 255, 246, 253, 253, 255,
    255, 255, 255, 255, 255, 255, 255, 252, 254, 251, 254, 254,
    255, 255, 255, 255, 255, 255, 255, 254, 252, 255, 255, 255,
    255, 255, 255, 255, 255, 248, 254, 253, 255, 255, 255, 255,
    255, 255, 255, 255, 253, 255, 254, 254, 255, 255, 255, 255,
    255, 255, 255, 255, 251, 254, 255, 255, 255, 255, 255, 255,
    255, 255, 245, 251, 254, 255, 255, 255, 255, 255, 255, 255,
    255, 253, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 251, 253, 255, 255, 255, 255, 255, 255, 255, 255, 252,
    253, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 254,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 252, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 249, 255, 254, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 254, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 253, 255, 255, 255,
    255, 255, 255, 255, 255, 250, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255,
    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
};
static const u8 webp_kf_bmode_prob[900] = {
    231, 120, 48, 89, 115, 113, 120, 152, 112, 152, 179, 64,
    126, 170, 118, 46, 70, 95, 175, 69, 143, 80, 85, 82,
    72, 155, 103, 56, 58, 10, 171, 218, 189, 17, 13, 152,
    114, 26, 17, 163, 44, 195, 21, 10, 173, 121, 24, 80,
    195, 26, 62, 44, 64, 85, 144, 71, 10, 38, 171, 213,
    144, 34, 26, 170, 46, 55, 19, 136, 160, 33, 206, 71,
    63, 20, 8, 114, 114, 208, 12, 9, 226, 81, 40, 11,
    96, 182, 84, 29, 16, 36, 134, 183, 89, 137, 98, 101,
    106, 165, 148, 72, 187, 100, 130, 157, 111, 32, 75, 80,
    66, 102, 167, 99, 74, 62, 40, 234, 128, 41, 53, 9,
    178, 241, 141, 26, 8, 107, 74, 43, 26, 146, 73, 166,
    49, 23, 157, 65, 38, 105, 160, 51, 52, 31, 115, 128,
    104, 79, 12, 27, 217, 255, 87, 17, 7, 87, 68, 71,
    44, 114, 51, 15, 186, 23, 47, 41, 14, 110, 182, 183,
    21, 17, 194, 66, 45, 25, 102, 197, 189, 23, 18, 22,
    88, 88, 147, 150, 42, 46, 45, 196, 205, 43, 97, 183,
    117, 85, 38, 35, 179, 61, 39, 53, 200, 87, 26, 21,
    43, 232, 171, 56, 34, 51, 104, 114, 102, 29, 93, 77,
    39, 28, 85, 171, 58, 165, 90, 98, 64, 34, 22, 116,
    206, 23, 34, 43, 166, 73, 107, 54, 32, 26, 51, 1,
    81, 43, 31, 68, 25, 106, 22, 64, 171, 36, 225, 114,
    34, 19, 21, 102, 132, 188, 16, 76, 124, 62, 18, 78,
    95, 85, 57, 50, 48, 51, 193, 101, 35, 159, 215, 111,
    89, 46, 111, 60, 148, 31, 172, 219, 228, 21, 18, 111,
    112, 113, 77, 85, 179, 255, 38, 120, 114, 40, 42, 1,
    196, 245, 209, 10, 25, 109, 88, 43, 29, 140, 166, 213,
    37, 43, 154, 61, 63, 30, 155, 67, 45, 68, 1, 209,
    100, 80, 8, 43, 154, 1, 51, 26, 71, 142, 78, 78,
    16, 255, 128, 34, 197, 171, 41, 40, 5, 102, 211, 183,
    4, 1, 221, 51, 50, 17, 168, 209, 192, 23, 25, 82,
    138, 31, 36, 171, 27, 166, 38, 44, 229, 67, 87, 58,
    169, 82, 115, 26, 59, 179, 63, 59, 90, 180, 59, 166,
    93, 73, 154, 40, 40, 21, 116, 143, 209, 34, 39, 175,
    47, 15, 16, 183, 34, 223, 49, 45, 183, 46, 17, 33,
    183, 6, 98, 15, 32, 183, 57, 46, 22, 24, 128, 1,
    54, 17, 37, 65, 32, 73, 115, 28, 128, 23, 128, 205,
    40, 3, 9, 115, 51, 192, 18, 6, 223, 87, 37, 9,
    115, 59, 77, 64, 21, 47, 104, 55, 44, 218, 9, 54,
    53, 130, 226, 64, 90, 70, 205, 40, 41, 23, 26, 57,
    54, 57, 112, 184, 5, 41, 38, 166, 213, 30, 34, 26,
    133, 152, 116, 10, 32, 134, 39, 19, 53, 221, 26, 114,
    32, 73, 255, 31, 9, 65, 234, 2, 15, 1, 118, 73,
    75, 32, 12, 51, 192, 255, 160, 43, 51, 88, 31, 35,
    67, 102, 85, 55, 186, 85, 56, 21, 23, 111, 59, 205,
    45, 37, 192, 55, 38, 70, 124, 73, 102, 1, 34, 98,
    125, 98, 42, 88, 104, 85, 117, 175, 82, 95, 84, 53,
    89, 128, 100, 113, 101, 45, 75, 79, 123, 47, 51, 128,
    81, 171, 1, 57, 17, 5, 71, 102, 57, 53, 41, 49,
    38, 33, 13, 121, 57, 73, 26, 1, 85, 41, 10, 67,
    138, 77, 110, 90, 47, 114, 115, 21, 2, 10, 102, 255,
    166, 23, 6, 101, 29, 16, 10, 85, 128, 101, 196, 26,
    57, 18, 10, 102, 102, 213, 34, 20, 43, 117, 20, 15,
    36, 163, 128, 68, 1, 26, 102, 61, 71, 37, 34, 53,
    31, 243, 192, 69, 60, 71, 38, 73, 119, 28, 222, 37,
    68, 45, 128, 34, 1, 47, 11, 245, 171, 62, 17, 19,
    70, 146, 85, 55, 62, 70, 37, 43, 37, 154, 100, 163,
    85, 160, 1, 63, 9, 92, 136, 28, 64, 32, 201, 85,
    75, 15, 9, 9, 64, 255, 184, 119, 16, 86, 6, 28,
    5, 64, 255, 25, 248, 1, 56, 8, 17, 132, 137, 255,
    55, 116, 128, 58, 15, 20, 82, 135, 57, 26, 121, 40,
    164, 50, 31, 137, 154, 133, 25, 35, 218, 51, 103, 44,
    131, 131, 123, 31, 6, 158, 86, 40, 64, 135, 148, 224,
    45, 183, 128, 22, 26, 17, 131, 240, 154, 14, 1, 209,
    45, 16, 21, 91, 64, 222, 7, 1, 197, 56, 21, 39,
    155, 60, 138, 23, 102, 213, 83, 12, 13, 54, 192, 255,
    68, 47, 28, 85, 26, 85, 85, 128, 128, 32, 146, 171,
    18, 11, 7, 63, 144, 171, 4, 4, 246, 35, 27, 10,
    146, 174, 171, 12, 26, 128, 190, 80, 35, 99, 180, 80,
    126, 54, 45, 85, 126, 47, 87, 176, 51, 41, 20, 32,
    101, 75, 128, 139, 118, 146, 116, 128, 85, 56, 41, 15,
    176, 236, 85, 37, 9, 62, 71, 30, 17, 119, 118, 255,
    17, 18, 138, 101, 38, 60, 138, 55, 70, 43, 26, 142,
    146, 36, 19, 30, 171, 255, 97, 27, 20, 138, 45, 61,
    62, 219, 1, 81, 188, 64, 32, 41, 20, 117, 151, 142,
    20, 21, 163, 112, 19, 12, 61, 195, 128, 48, 4, 24,
};
static const u8 webp_dc_table[128] = {
    4, 5, 6, 7, 8, 9, 10, 10, 11, 12, 13, 14,
    15, 16, 17, 17, 18, 19, 20, 20, 21, 21, 22, 22,
    23, 23, 24, 25, 25, 26, 27, 28, 29, 30, 31, 32,
    33, 34, 35, 36, 37, 37, 38, 39, 40, 41, 42, 43,
    44, 45, 46, 46, 47, 48, 49, 50, 51, 52, 53, 54,
    55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66,
    67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 76, 77,
    78, 79, 80, 81, 82, 83, 84, 85, 86, 87, 88, 89,
    91, 93, 95, 96, 98, 100, 101, 102, 104, 106, 108, 110,
    112, 114, 116, 118, 122, 124, 126, 128, 130, 132, 134, 136,
    138, 140, 143, 145, 148, 151, 154, 157,
};
static const u16 webp_ac_table[128] = {
    4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27,
    28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39,
    40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51,
    52, 53, 54, 55, 56, 57, 58, 60, 62, 64, 66, 68,
    70, 72, 74, 76, 78, 80, 82, 84, 86, 88, 90, 92,
    94, 96, 98, 100, 102, 104, 106, 108, 110, 112, 114, 116,
    119, 122, 125, 128, 131, 134, 137, 140, 143, 146, 149, 152,
    155, 158, 161, 164, 167, 170, 173, 177, 181, 185, 189, 193,
    197, 201, 205, 209, 213, 217, 221, 225, 229, 234, 239, 245,
    249, 254, 259, 264, 269, 274, 279, 284,
};

/* ---------------- decoder state ---------------- */
#define WEBP_BPS 32 /* scratch stride, as the reference */
#define WEBP_MAX_MBW (WEBPDEC_MAX_W / 16)
#define WEBP_MAX_MBH (WEBPDEC_MAX_H / 16)

static u8 webp_y_plane[WEBPDEC_MAX_W * WEBPDEC_MAX_H];
static u8 webp_u_plane[(WEBPDEC_MAX_W / 2) * (WEBPDEC_MAX_H / 2)];
static u8 webp_v_plane[(WEBPDEC_MAX_W / 2) * (WEBPDEC_MAX_H / 2)];

/* per-macroblock reconstruction scratch: origin at (0,0),
   rows -1..15 (luma) / -1..7 (chroma), cols -4..19 */
static u8 webp_scr_y[17 * WEBP_BPS];
static u8 webp_scr_u[9 * WEBP_BPS];
static u8 webp_scr_v[9 * WEBP_BPS];
#define WEBP_YD (webp_scr_y + WEBP_BPS + 8)
#define WEBP_UD (webp_scr_u + WEBP_BPS + 8)
#define WEBP_VD (webp_scr_v + WEBP_BPS + 8)

/* bottom-row stash: the "top" samples for the next MB row */
static u8 webp_top_y[WEBP_MAX_MBW][16];
static u8 webp_top_u[WEBP_MAX_MBW][8];
static u8 webp_top_v[WEBP_MAX_MBW][8];

/* non-zero contexts: top (per column) and rolling left */
static u8 webp_tnz_y[WEBP_MAX_MBW][4];
static u8 webp_tnz_u[WEBP_MAX_MBW][2];
static u8 webp_tnz_v[WEBP_MAX_MBW][2];
static u8 webp_tnz_dc[WEBP_MAX_MBW];
static u8 webp_lnz_y[4], webp_lnz_u[2], webp_lnz_v[2], webp_lnz_dc;

/* intra mode contexts */
static u8 webp_top_modes[WEBP_MAX_MBW][4];
static u8 webp_left_modes[4];

/* per-MB record for the row being decoded */
static u8 webp_mb_segment[WEBP_MAX_MBW];
static u8 webp_mb_is4[WEBP_MAX_MBW];
static u8 webp_mb_uvmode[WEBP_MAX_MBW];
static u8 webp_mb_modes[WEBP_MAX_MBW][16];
static u8 webp_mb_skip[WEBP_MAX_MBW];
/* packed filter info per MB of the whole frame:
   bits 0-1 segment, bit 2 is_i4x4, bit 3 f_inner */
static u8 webp_finfo[WEBP_MAX_MBW * WEBP_MAX_MBH];

/* frame header state */
static int webp_w, webp_h, webp_mbw, webp_mbh;
static int webp_use_segment, webp_update_map, webp_abs_delta;
static int webp_seg_q[4], webp_seg_f[4];
static u8 webp_seg_probs[3];
static int webp_f_simple, webp_f_level, webp_f_sharp;
static int webp_use_lf_delta, webp_ref_lf[4], webp_mode_lf[4];
static int webp_filter_type, webp_num_parts;
static int webp_use_skip, webp_skip_p;
static u8 webp_probs[4][8][3][11];
static int webp_q_y1[4][2], webp_q_y2[4][2], webp_q_uv[4][2];
static int webp_fs_limit[4][2], webp_fs_ilevel[4][2],
           webp_fs_hev[4][2];
static webp_bd webp_hdr, webp_parts[8];
static u32 webp_cur_nz_y, webp_cur_nz_uv;
static short webp_coeffs[384];
/* padded plane strides (macroblock-rounded dimensions,
   as the reference decodes into): the visible picture is
   the top-left webp_w x webp_h crop */
static int webp_yw, webp_uw;

/* ---------------- frame header parsing ---------------- */
static int webp_clip_q(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

/* segment header (RFC 6386 paragraph 9.3) */
static void webp_parse_segment_header(webp_bd *br)
{
    int s;
    webp_use_segment = webp_bd_bit(br, 128);
    webp_update_map = 0;
    if (webp_use_segment) {
        webp_update_map = webp_bd_bit(br, 128);
        if (webp_bd_bit(br, 128)) { /* update data */
            webp_abs_delta = webp_bd_bit(br, 128);
            for (s = 0; s < 4; s++)
                webp_seg_q[s] = webp_bd_bit(br, 128) ?
                    webp_bd_signed(br, 7) : 0;
            for (s = 0; s < 4; s++)
                webp_seg_f[s] = webp_bd_bit(br, 128) ?
                    webp_bd_signed(br, 6) : 0;
        }
        if (webp_update_map) {
            for (s = 0; s < 3; s++)
                webp_seg_probs[s] = webp_bd_bit(br, 128) ?
                    (u8)webp_bd_value(br, 8) : 255;
        }
    }
}

/* filter header (paragraph 9.4) */
static void webp_parse_filter_header(webp_bd *br)
{
    int i;
    webp_f_simple = webp_bd_bit(br, 128);
    webp_f_level = webp_bd_value(br, 6);
    webp_f_sharp = webp_bd_value(br, 3);
    webp_use_lf_delta = webp_bd_bit(br, 128);
    if (webp_use_lf_delta && webp_bd_bit(br, 128)) {
        for (i = 0; i < 4; i++)
            if (webp_bd_bit(br, 128))
                webp_ref_lf[i] = webp_bd_signed(br, 6);
        for (i = 0; i < 4; i++)
            if (webp_bd_bit(br, 128))
                webp_mode_lf[i] = webp_bd_signed(br, 6);
    }
    webp_filter_type = webp_f_level == 0 ? 0 :
                       webp_f_simple ? 1 : 2;
}

/* quantizer setup (paragraph 9.5 in the reference's
   numbering; VP8ParseQuant) */
static void webp_parse_quant(webp_bd *br)
{
    const int base_q0 = webp_bd_value(br, 7);
    const int dq_y1_dc = webp_bd_bit(br, 128) ?
        webp_bd_signed(br, 4) : 0;
    const int dq_y2_dc = webp_bd_bit(br, 128) ?
        webp_bd_signed(br, 4) : 0;
    const int dq_y2_ac = webp_bd_bit(br, 128) ?
        webp_bd_signed(br, 4) : 0;
    const int dq_uv_dc = webp_bd_bit(br, 128) ?
        webp_bd_signed(br, 4) : 0;
    const int dq_uv_ac = webp_bd_bit(br, 128) ?
        webp_bd_signed(br, 4) : 0;
    int i;
    for (i = 0; i < 4; i++) {
        int q;
        if (webp_use_segment) {
            q = webp_seg_q[i];
            if (!webp_abs_delta)
                q += base_q0;
        } else {
            if (i > 0) {
                webp_q_y1[i][0] = webp_q_y1[0][0];
                webp_q_y1[i][1] = webp_q_y1[0][1];
                webp_q_y2[i][0] = webp_q_y2[0][0];
                webp_q_y2[i][1] = webp_q_y2[0][1];
                webp_q_uv[i][0] = webp_q_uv[0][0];
                webp_q_uv[i][1] = webp_q_uv[0][1];
                continue;
            }
            q = base_q0;
        }
        webp_q_y1[i][0] = webp_dc_table[webp_clip_q(q + dq_y1_dc, 127)];
        webp_q_y1[i][1] = webp_ac_table[webp_clip_q(q, 127)];
        webp_q_y2[i][0] = webp_dc_table[webp_clip_q(q + dq_y2_dc, 127)] * 2;
        webp_q_y2[i][1] = (webp_ac_table[webp_clip_q(q + dq_y2_ac, 127)]
                           * 101581) >> 16;
        if (webp_q_y2[i][1] < 8)
            webp_q_y2[i][1] = 8;
        webp_q_uv[i][0] = webp_dc_table[webp_clip_q(q + dq_uv_dc, 117)];
        webp_q_uv[i][1] = webp_ac_table[webp_clip_q(q + dq_uv_ac, 127)];
    }
}

/* coefficient probability setup (paragraph 9.9/13):
   start from the defaults, apply the per-entry updates
   the stream carries, then the skip probability */
static void webp_parse_proba(webp_bd *br)
{
    int t, b, c, p;
    for (t = 0; t < 4; t++)
        for (b = 0; b < 8; b++)
            for (c = 0; c < 3; c++)
                for (p = 0; p < 11; p++) {
                    const int idx = ((t * 8 + b) * 3 + c) * 11 + p;
                    webp_probs[t][b][c][p] =
                        webp_bd_bit(br, webp_coef_update_probs[idx]) ?
                        (u8)webp_bd_value(br, 8) :
                        webp_coef_probs0[idx];
                }
    webp_use_skip = webp_bd_bit(br, 128);
    if (webp_use_skip)
        webp_skip_p = webp_bd_value(br, 8);
}

/* filter strengths per (segment, is_i4x4), precomputed
   once per frame exactly as the reference does */
static void webp_precompute_filter_strengths(void)
{
    int s, i4;
    if (webp_filter_type == 0)
        return;
    for (s = 0; s < 4; s++) {
        int base = webp_f_level;
        if (webp_use_segment) {
            base = webp_seg_f[s];
            if (!webp_abs_delta)
                base += webp_f_level;
        }
        for (i4 = 0; i4 <= 1; i4++) {
            int level = base;
            if (webp_use_lf_delta) {
                level += webp_ref_lf[0];
                if (i4)
                    level += webp_mode_lf[0];
            }
            level = level < 0 ? 0 : level > 63 ? 63 : level;
            if (level > 0) {
                int ilevel = level;
                if (webp_f_sharp > 0) {
                    ilevel >>= webp_f_sharp > 4 ? 2 : 1;
                    if (ilevel > 9 - webp_f_sharp)
                        ilevel = 9 - webp_f_sharp;
                }
                if (ilevel < 1)
                    ilevel = 1;
                webp_fs_ilevel[s][i4] = ilevel;
                webp_fs_limit[s][i4] = 2 * level + ilevel;
                webp_fs_hev[s][i4] = level >= 40 ? 2 :
                                     level >= 15 ? 1 : 0;
            } else {
                webp_fs_limit[s][i4] = 0;
                webp_fs_ilevel[s][i4] = 0;
                webp_fs_hev[s][i4] = 0;
            }
        }
    }
}

/* ---------------- intra mode parsing ----------------
   B-mode numbering (the reference's order, matching its
   hardcoded trees): 0 DC, 1 TM, 2 VE, 3 HE, 4 RD, 5 VR,
   6 LD, 7 VL, 8 HD, 9 HU. 16x16/chroma modes: 0 DC,
   1 TM, 2 V, 3 H. */
static void webp_parse_intra_mode(webp_bd *br, int mb_x)
{
    u8 *top = webp_top_modes[mb_x];
    u8 *left = webp_left_modes;
    if (webp_update_map) {
        /* hardcoded segment tree */
        webp_mb_segment[mb_x] =
            !webp_bd_bit(br, webp_seg_probs[0]) ?
                webp_bd_bit(br, webp_seg_probs[1]) :
                webp_bd_bit(br, webp_seg_probs[2]) + 2;
    } else {
        webp_mb_segment[mb_x] = 0;
    }
    if (webp_use_skip)
        webp_mb_skip[mb_x] = (u8)webp_bd_bit(br, webp_skip_p);
    else
        webp_mb_skip[mb_x] = 0;
    webp_mb_is4[mb_x] = !webp_bd_bit(br, 145);
    if (!webp_mb_is4[mb_x]) {
        const int ymode = webp_bd_bit(br, 156) ?
            (webp_bd_bit(br, 128) ? 1 : 3) :
            (webp_bd_bit(br, 163) ? 2 : 0);
        int i;
        webp_mb_modes[mb_x][0] = (u8)ymode;
        for (i = 0; i < 4; i++) {
            top[i] = (u8)ymode;
            left[i] = (u8)ymode;
        }
    } else {
        u8 *modes = webp_mb_modes[mb_x];
        int x, y;
        for (y = 0; y < 4; y++) {
            int ymode = left[y];
            for (x = 0; x < 4; x++) {
                const u8 *prob = &webp_kf_bmode_prob[
                    (top[x] * 10 + ymode) * 9];
                ymode = !webp_bd_bit(br, prob[0]) ? 0 :
                        !webp_bd_bit(br, prob[1]) ? 1 :
                        !webp_bd_bit(br, prob[2]) ? 2 :
                        !webp_bd_bit(br, prob[3]) ?
                            (!webp_bd_bit(br, prob[4]) ? 3 :
                                (!webp_bd_bit(br, prob[5]) ? 4 : 5)) :
                        (!webp_bd_bit(br, prob[6]) ? 6 :
                            (!webp_bd_bit(br, prob[7]) ? 7 :
                                (!webp_bd_bit(br, prob[8]) ? 8 : 9)));
                top[x] = (u8)ymode;
            }
            for (x = 0; x < 4; x++)
                modes[y * 4 + x] = top[x];
            left[y] = (u8)ymode;
        }
    }
    webp_mb_uvmode[mb_x] = !webp_bd_bit(br, 142) ? 0 :
                            !webp_bd_bit(br, 114) ? 2 :
                            webp_bd_bit(br, 183) ? 1 : 3;
}

/* ---------------- coefficient decoding ---------------- */
static const u8 webp_kbands[17] = {
    0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0
};
static const u8 webp_zigzag[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const u8 webp_cat3[4] = { 173, 148, 140, 0 };
static const u8 webp_cat4[5] = { 176, 155, 140, 135, 0 };
static const u8 webp_cat5[6] = { 180, 157, 141, 134, 130, 0 };
static const u8 webp_cat6[12] = {
    254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0
};

static int webp_get_large_value(webp_bd *br, const u8 *p)
{
    int v;
    if (!webp_bd_bit(br, p[3])) {
        if (!webp_bd_bit(br, p[4])) {
            v = 2;
        } else {
            v = 3 + webp_bd_bit(br, p[5]);
        }
    } else {
        if (!webp_bd_bit(br, p[6])) {
            if (!webp_bd_bit(br, p[7])) {
                v = 5 + webp_bd_bit(br, 159);
            } else {
                v = 7 + 2 * webp_bd_bit(br, 165);
                v += webp_bd_bit(br, 145);
            }
        } else {
            const u8 *tab;
            const int bit1 = webp_bd_bit(br, p[8]);
            const int bit0 = webp_bd_bit(br, p[9 + bit1]);
            const int cat = 2 * bit1 + bit0;
            v = 0;
            for (tab = cat == 0 ? webp_cat3 : cat == 1 ?
                        webp_cat4 : cat == 2 ? webp_cat5 :
                        webp_cat6; *tab; ++tab)
                v += v + webp_bd_bit(br, *tab);
            v += 3 + (8 << cat);
        }
    }
    return v;
}

/* Decode one 4x4 block's coefficients into out[16]
   (raster order, pre-zeroed by the caller). Returns the
   position after the last non-zero coefficient. type:
   0 = luma AC (16x16 MB), 1 = luma DC (Y2), 2 = chroma,
   3 = luma (4x4 MB). */
static int webp_get_coeffs(webp_bd *br, int type, int ctx,
                           const int dq[2], int n, short *out)
{
    const u8 *p = webp_probs[type][webp_kbands[n]][ctx];
    for (; n < 16; ++n) {
        if (!webp_bd_bit(br, p[0]))
            return n; /* previous coeff was the last one */
        while (!webp_bd_bit(br, p[1])) { /* zero run */
            p = webp_probs[type][webp_kbands[++n]][0];
            if (n == 16)
                return 16;
        }
        {
            int v, nextctx;
            if (!webp_bd_bit(br, p[2])) {
                v = 1;
                nextctx = 1;
            } else {
                v = webp_get_large_value(br, p);
                nextctx = 2;
            }
            out[webp_zigzag[n]] =
                (short)(webp_bd_sign(br, v) * dq[n > 0]);
            p = webp_probs[type][webp_kbands[n + 1]][nextctx];
        }
    }
    return 16;
}

/* inverse Walsh-Hadamard for the Y2 DC block: spreads
   dc[16] into the DC slots of the 16 luma blocks */
static void webp_transform_wht(const short *in, short *out)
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
        out[0] = (short)((a0 + a1) >> 3);
        out[16] = (short)((a3 + a2) >> 3);
        out[32] = (short)((a0 - a1) >> 3);
        out[48] = (short)((a3 - a2) >> 3);
        out += 64;
    }
}

static int webp_nz_code(int nz, int dc_nz)
{
    return nz > 3 ? 3 : nz > 1 ? 2 : dc_nz;
}

/* Parse one macroblock's residuals into coeffs[384]
   (16 luma blocks, then 4 U, then 4 V, 16 each).
   Returns 1 when every coefficient was zero (the block
   counts as skipped). Updates the non-zero contexts. */
static int webp_parse_residuals(webp_bd *br, int mb_x,
                                short *coeffs)
{
    const int seg = webp_mb_segment[mb_x];
    const int is4 = webp_mb_is4[mb_x];
    const int *y1 = webp_q_y1[seg], *y2 = webp_q_y2[seg],
              *uv = webp_q_uv[seg];
    short *dst = coeffs;
    u32 non_zero_y = 0, non_zero_uv = 0;
    int first, x, y, i;
    for (i = 0; i < 384; i++)
        coeffs[i] = 0;
    if (!is4) { /* Y2 DC block first */
        short dc[16];
        int ctx, nz;
        for (i = 0; i < 16; i++)
            dc[i] = 0;
        ctx = webp_tnz_dc[mb_x] + webp_lnz_dc;
        nz = webp_get_coeffs(br, 1, ctx, y2, 0, dc);
        webp_tnz_dc[mb_x] = webp_lnz_dc = (u8)(nz > 0);
        if (nz > 1) {
            webp_transform_wht(dc, coeffs);
        } else {
            const int dc0 = (dc[0] + 3) >> 3;
            for (i = 0; i < 16 * 16; i += 16)
                coeffs[i] = (short)dc0;
        }
        first = 1;
    } else {
        first = 0;
    }
    { /* luma: top flags work array, updated per block row */
        u8 topf[4], botf[4];
        const int type = is4 ? 3 : 0;
        for (x = 0; x < 4; x++)
            topf[x] = webp_tnz_y[mb_x][x];
        for (y = 0; y < 4; y++) {
            u32 code = 0;
            int l = webp_lnz_y[y];
            for (x = 0; x < 4; x++) {
                const int ctx = l + topf[x];
                const int nz = webp_get_coeffs(br, type, ctx,
                                               y1, first, dst);
                l = nz > first;
                topf[x] = (u8)l;
                botf[x] = (u8)l;
                code = (code << 2) |
                       (u32)webp_nz_code(nz, dst[0] != 0);
                dst += 16;
            }
            webp_lnz_y[y] = (u8)l;
            non_zero_y = (non_zero_y << 8) | code;
        }
        for (x = 0; x < 4; x++)
            webp_tnz_y[mb_x][x] = botf[x];
    }
    { /* chroma: U blocks then V blocks */
        int ch;
        for (ch = 0; ch < 2; ch++) {
            u8 topf[2], botf[2];
            u32 code = 0;
            u8 *tnz = ch ? webp_tnz_v[mb_x] : webp_tnz_u[mb_x];
            u8 *lnz = ch ? webp_lnz_v : webp_lnz_u;
            for (x = 0; x < 2; x++)
                topf[x] = tnz[x];
            for (y = 0; y < 2; y++) {
                int l = lnz[y];
                for (x = 0; x < 2; x++) {
                    const int ctx = l + topf[x];
                    const int nz = webp_get_coeffs(br, 2, ctx,
                                                   uv, 0, dst);
                    l = nz > 0;
                    topf[x] = (u8)l;
                    botf[x] = (u8)l;
                    code = (code << 2) |
                           (u32)webp_nz_code(nz, dst[0] != 0);
                    dst += 16;
                }
                lnz[y] = (u8)l;
            }
            for (x = 0; x < 2; x++)
                tnz[x] = botf[x];
            non_zero_uv |= code << (8 * ch);
        }
    }
    webp_cur_nz_y = non_zero_y;
    webp_cur_nz_uv = non_zero_uv;
    return !(non_zero_y | non_zero_uv);
}

/* ---------------- inverse transform ----------------
   The 4x4 VP8 DCT (paragraph 14.4): MUL1/MUL2 are the
   reference's fixed-point cosine factors. */
#define WEBP_MUL1(x) ((((x) * 20091) >> 16) + (x))
#define WEBP_MUL2(x) (((x) * 35468) >> 16)
#define WEBP_STORE(dst, x, y, v) \
    (dst)[(x) + (y) * WEBP_BPS] = (u8)webp_clip8( \
        (dst)[(x) + (y) * WEBP_BPS] + ((v) >> 3))

static void webp_transform_one(const short *in, u8 *dst)
{
    int C[16], i;
    for (i = 0; i < 4; i++) { /* vertical pass */
        const int a = in[0] + in[8];
        const int b = in[0] - in[8];
        const int c = WEBP_MUL2(in[4]) - WEBP_MUL1(in[12]);
        const int d = WEBP_MUL1(in[4]) + WEBP_MUL2(in[12]);
        C[i * 4 + 0] = a + d;
        C[i * 4 + 1] = b + c;
        C[i * 4 + 2] = b - c;
        C[i * 4 + 3] = a - d;
        in++;
    }
    in -= 4;
    /* C is column-major after the vertical pass: the
       horizontal pass over row i reads C[i + 4*k] */
    for (i = 0; i < 4; i++) { /* horizontal pass */
        const int dc = C[i] + 4;
        const int a = dc + C[i + 8];
        const int b = dc - C[i + 8];
        const int c = WEBP_MUL2(C[i + 4]) -
                      WEBP_MUL1(C[i + 12]);
        const int d = WEBP_MUL1(C[i + 4]) +
                      WEBP_MUL2(C[i + 12]);
        WEBP_STORE(dst, 0, i, a + d);
        WEBP_STORE(dst, 1, i, b + c);
        WEBP_STORE(dst, 2, i, b - c);
        WEBP_STORE(dst, 3, i, a - d);
    }
}

/* simplified transform when only in[0], in[1], in[4]
   can be non-zero */
static void webp_transform_ac3(const short *in, u8 *dst)
{
    const int a = in[0] + 4;
    const int c4 = WEBP_MUL2(in[4]);
    const int d4 = WEBP_MUL1(in[4]);
    const int c1 = WEBP_MUL2(in[1]);
    const int d1 = WEBP_MUL1(in[1]);
    int dc;
    dc = a + d4;
    WEBP_STORE(dst, 0, 0, dc + d1);
    WEBP_STORE(dst, 1, 0, dc + c1);
    WEBP_STORE(dst, 2, 0, dc - c1);
    WEBP_STORE(dst, 3, 0, dc - d1);
    dc = a + c4;
    WEBP_STORE(dst, 0, 1, dc + d1);
    WEBP_STORE(dst, 1, 1, dc + c1);
    WEBP_STORE(dst, 2, 1, dc - c1);
    WEBP_STORE(dst, 3, 1, dc - d1);
    dc = a - c4;
    WEBP_STORE(dst, 0, 2, dc + d1);
    WEBP_STORE(dst, 1, 2, dc + c1);
    WEBP_STORE(dst, 2, 2, dc - c1);
    WEBP_STORE(dst, 3, 2, dc - d1);
    dc = a - d4;
    WEBP_STORE(dst, 0, 3, dc + d1);
    WEBP_STORE(dst, 1, 3, dc + c1);
    WEBP_STORE(dst, 2, 3, dc - c1);
    WEBP_STORE(dst, 3, 3, dc - d1);
}

static void webp_transform_dc(const short *in, u8 *dst)
{
    const int dc = in[0] + 4;
    int i, j;
    for (j = 0; j < 4; j++)
        for (i = 0; i < 4; i++)
            WEBP_STORE(dst, i, j, dc);
}

/* dispatch on the block's 2-bit non-zero code */
static void webp_do_transform(u32 bits, const short *src, u8 *dst)
{
    switch (bits >> 30) {
    case 3:
        webp_transform_one(src, dst);
        break;
    case 2:
        webp_transform_ac3(src, dst);
        break;
    case 1:
        webp_transform_dc(src, dst);
        break;
    default:
        break;
    }
}

static void webp_do_uv_transform(u32 bits, const short *src,
                                 u8 *dst)
{
    if (bits & 0xff) {          /* any non-zero coeff? */
        if (bits & 0xaa) {      /* any non-zero AC? */
            webp_transform_one(src + 0 * 16, dst);
            webp_transform_one(src + 1 * 16, dst + 4);
            webp_transform_one(src + 2 * 16, dst + 4 * WEBP_BPS);
            webp_transform_one(src + 3 * 16, dst + 4 * WEBP_BPS + 4);
        } else {
            if (src[0 * 16])
                webp_transform_dc(src + 0 * 16, dst);
            if (src[1 * 16])
                webp_transform_dc(src + 1 * 16, dst + 4);
            if (src[2 * 16])
                webp_transform_dc(src + 2 * 16, dst + 4 * WEBP_BPS);
            if (src[3 * 16])
                webp_transform_dc(src + 3 * 16,
                                  dst + 4 * WEBP_BPS + 4);
        }
    }
}
#undef WEBP_STORE
#undef WEBP_MUL1
#undef WEBP_MUL2


/* ---------------- intra prediction ----------------
   All predictors work on the scratch block whose (0,0)
   sample is dst[0]; dst[-1] is the left column, dst[-BPS]
   the row above, dst[-1 - BPS] the corner. */
#define WEBP_DST(x, y) dst[(x) + (y) * WEBP_BPS]
#define WEBP_AVG3(a, b, c) ((u8)(((a) + 2 * (b) + (c) + 2) >> 2))
#define WEBP_AVG2(a, b) ((u8)(((a) + (b) + 1) >> 1))

static void webp_pred_tm(u8 *dst, int size)
{
    const u8 *top = dst - WEBP_BPS;
    const int corner = top[-1];
    int x, y;
    for (y = 0; y < size; y++) {
        const int left = dst[-1];
        for (x = 0; x < size; x++)
            dst[x] = (u8)webp_clip8(left + top[x] - corner);
        dst += WEBP_BPS;
    }
}

/* 16x16 luma predictors; mode: 0 DC, 1 TM, 2 V, 3 H,
   4 DC-no-top, 5 DC-no-left, 6 DC-no-top-left (the
   position-adjusted DC variants) */
static void webp_pred_luma16(u8 *dst, int mode)
{
    int i, j;
    switch (mode) {
    case 1: /* TM */
        webp_pred_tm(dst, 16);
        return;
    case 2: /* V: copy the row above */
        for (j = 0; j < 16; j++)
            webp_memcpy(dst + j * WEBP_BPS, dst - WEBP_BPS, 16);
        return;
    case 3: /* H: extend the left column */
        for (j = 0; j < 16; j++)
            webp_memset(dst + j * WEBP_BPS, dst[-1 + j * WEBP_BPS],
                        16);
        return;
    case 4: { /* DC, no top */
        int dc = 8;
        for (j = 0; j < 16; j++)
            dc += dst[-1 + j * WEBP_BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            webp_memset(dst + j * WEBP_BPS, dc, 16);
        return;
    }
    case 5: { /* DC, no left */
        int dc = 8;
        for (i = 0; i < 16; i++)
            dc += dst[i - WEBP_BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            webp_memset(dst + j * WEBP_BPS, dc, 16);
        return;
    }
    case 6: /* DC, neither */
        for (j = 0; j < 16; j++)
            webp_memset(dst + j * WEBP_BPS, 0x80, 16);
        return;
    default: { /* 0: DC */
        int dc = 16;
        for (j = 0; j < 16; j++)
            dc += dst[-1 + j * WEBP_BPS] + dst[j - WEBP_BPS];
        dc >>= 5;
        for (j = 0; j < 16; j++)
            webp_memset(dst + j * WEBP_BPS, dc, 16);
        return;
    }
    }
}

/* 4x4 luma predictors, modes 0..9 as parsed */
static void webp_pred_luma4(u8 *dst, int mode)
{
    int i;
    switch (mode) {
    case 0: { /* DC */
        u32 dc = 4;
        for (i = 0; i < 4; i++)
            dc += dst[i - WEBP_BPS] + dst[-1 + i * WEBP_BPS];
        dc >>= 3;
        for (i = 0; i < 4; i++)
            webp_memset(dst + i * WEBP_BPS, (int)dc, 4);
        return;
    }
    case 1: /* TM */
        webp_pred_tm(dst, 4);
        return;
    case 2: { /* VE */
        const u8 *top = dst - WEBP_BPS;
        const u8 vals[4] = {
            WEBP_AVG3(top[-1], top[0], top[1]),
            WEBP_AVG3(top[0], top[1], top[2]),
            WEBP_AVG3(top[1], top[2], top[3]),
            WEBP_AVG3(top[2], top[3], top[4])
        };
        for (i = 0; i < 4; i++)
            webp_memcpy(dst + i * WEBP_BPS, vals, 4);
        return;
    }
    case 3: { /* HE */
        const int A = dst[-1 - WEBP_BPS], B = dst[-1];
        const int C = dst[-1 + WEBP_BPS], D = dst[-1 + 2 * WEBP_BPS];
        const int E = dst[-1 + 3 * WEBP_BPS];
        const u8 v0 = WEBP_AVG3(A, B, C), v1 = WEBP_AVG3(B, C, D);
        const u8 v2 = WEBP_AVG3(C, D, E), v3 = WEBP_AVG3(D, E, E);
        webp_memset(dst + 0 * WEBP_BPS, v0, 4);
        webp_memset(dst + 1 * WEBP_BPS, v1, 4);
        webp_memset(dst + 2 * WEBP_BPS, v2, 4);
        webp_memset(dst + 3 * WEBP_BPS, v3, 4);
        return;
    }
    case 4: { /* RD */
        const int I = dst[-1], J = dst[-1 + WEBP_BPS];
        const int K = dst[-1 + 2 * WEBP_BPS],
                  L = dst[-1 + 3 * WEBP_BPS];
        const int X = dst[-1 - WEBP_BPS];
        const int A = dst[0 - WEBP_BPS], B = dst[1 - WEBP_BPS];
        const int C = dst[2 - WEBP_BPS], D = dst[3 - WEBP_BPS];
        WEBP_DST(0, 3) = WEBP_AVG3(J, K, L);
        WEBP_DST(1, 3) = WEBP_DST(0, 2) = WEBP_AVG3(I, J, K);
        WEBP_DST(2, 3) = WEBP_DST(1, 2) = WEBP_DST(0, 1) =
            WEBP_AVG3(X, I, J);
        WEBP_DST(3, 3) = WEBP_DST(2, 2) = WEBP_DST(1, 1) =
            WEBP_DST(0, 0) = WEBP_AVG3(A, X, I);
        WEBP_DST(3, 2) = WEBP_DST(2, 1) = WEBP_DST(1, 0) =
            WEBP_AVG3(B, A, X);
        WEBP_DST(3, 1) = WEBP_DST(2, 0) = WEBP_AVG3(C, B, A);
        WEBP_DST(3, 0) = WEBP_AVG3(D, C, B);
        return;
    }
    case 5: { /* VR */
        const int I = dst[-1], J = dst[-1 + WEBP_BPS];
        const int K = dst[-1 + 2 * WEBP_BPS];
        const int X = dst[-1 - WEBP_BPS];
        const int A = dst[0 - WEBP_BPS], B = dst[1 - WEBP_BPS];
        const int C = dst[2 - WEBP_BPS], D = dst[3 - WEBP_BPS];
        WEBP_DST(0, 0) = WEBP_DST(1, 2) = WEBP_AVG2(X, A);
        WEBP_DST(1, 0) = WEBP_DST(2, 2) = WEBP_AVG2(A, B);
        WEBP_DST(2, 0) = WEBP_DST(3, 2) = WEBP_AVG2(B, C);
        WEBP_DST(3, 0) = WEBP_AVG2(C, D);
        WEBP_DST(0, 3) = WEBP_AVG3(K, J, I);
        WEBP_DST(0, 2) = WEBP_AVG3(J, I, X);
        WEBP_DST(0, 1) = WEBP_DST(1, 3) = WEBP_AVG3(I, X, A);
        WEBP_DST(1, 1) = WEBP_DST(2, 3) = WEBP_AVG3(X, A, B);
        WEBP_DST(2, 1) = WEBP_DST(3, 3) = WEBP_AVG3(A, B, C);
        WEBP_DST(3, 1) = WEBP_AVG3(B, C, D);
        return;
    }
    case 6: { /* LD */
        const int A = dst[0 - WEBP_BPS], B = dst[1 - WEBP_BPS];
        const int C = dst[2 - WEBP_BPS], D = dst[3 - WEBP_BPS];
        const int E = dst[4 - WEBP_BPS], F = dst[5 - WEBP_BPS];
        const int G = dst[6 - WEBP_BPS], H = dst[7 - WEBP_BPS];
        WEBP_DST(0, 0) = WEBP_AVG3(A, B, C);
        WEBP_DST(1, 0) = WEBP_DST(0, 1) = WEBP_AVG3(B, C, D);
        WEBP_DST(2, 0) = WEBP_DST(1, 1) = WEBP_DST(0, 2) =
            WEBP_AVG3(C, D, E);
        WEBP_DST(3, 0) = WEBP_DST(2, 1) = WEBP_DST(1, 2) =
            WEBP_DST(0, 3) = WEBP_AVG3(D, E, F);
        WEBP_DST(3, 1) = WEBP_DST(2, 2) = WEBP_DST(1, 3) =
            WEBP_AVG3(E, F, G);
        WEBP_DST(3, 2) = WEBP_DST(2, 3) = WEBP_AVG3(F, G, H);
        WEBP_DST(3, 3) = WEBP_AVG3(G, H, H);
        return;
    }
    case 7: { /* VL */
        const int A = dst[0 - WEBP_BPS], B = dst[1 - WEBP_BPS];
        const int C = dst[2 - WEBP_BPS], D = dst[3 - WEBP_BPS];
        const int E = dst[4 - WEBP_BPS], F = dst[5 - WEBP_BPS];
        const int G = dst[6 - WEBP_BPS], H = dst[7 - WEBP_BPS];
        WEBP_DST(0, 0) = WEBP_AVG2(A, B);
        WEBP_DST(1, 0) = WEBP_DST(0, 2) = WEBP_AVG2(B, C);
        WEBP_DST(2, 0) = WEBP_DST(1, 2) = WEBP_AVG2(C, D);
        WEBP_DST(3, 0) = WEBP_DST(2, 2) = WEBP_AVG2(D, E);
        WEBP_DST(0, 1) = WEBP_AVG3(A, B, C);
        WEBP_DST(1, 1) = WEBP_DST(0, 3) = WEBP_AVG3(B, C, D);
        WEBP_DST(2, 1) = WEBP_DST(1, 3) = WEBP_AVG3(C, D, E);
        WEBP_DST(3, 1) = WEBP_DST(2, 3) = WEBP_AVG3(D, E, F);
        WEBP_DST(3, 2) = WEBP_AVG3(E, F, G);
        WEBP_DST(3, 3) = WEBP_AVG3(F, G, H);
        return;
    }
    case 8: { /* HD */
        const int I = dst[-1], J = dst[-1 + WEBP_BPS];
        const int K = dst[-1 + 2 * WEBP_BPS],
                  L = dst[-1 + 3 * WEBP_BPS];
        const int X = dst[-1 - WEBP_BPS];
        const int A = dst[0 - WEBP_BPS], B = dst[1 - WEBP_BPS];
        const int C = dst[2 - WEBP_BPS];
        WEBP_DST(0, 0) = WEBP_DST(2, 1) = WEBP_AVG2(I, X);
        WEBP_DST(0, 1) = WEBP_DST(2, 2) = WEBP_AVG2(J, I);
        WEBP_DST(0, 2) = WEBP_DST(2, 3) = WEBP_AVG2(K, J);
        WEBP_DST(0, 3) = WEBP_AVG2(L, K);
        WEBP_DST(3, 0) = WEBP_AVG3(A, B, C);
        WEBP_DST(2, 0) = WEBP_AVG3(X, A, B);
        WEBP_DST(1, 0) = WEBP_DST(3, 1) = WEBP_AVG3(I, X, A);
        WEBP_DST(1, 1) = WEBP_DST(3, 2) = WEBP_AVG3(J, I, X);
        WEBP_DST(1, 2) = WEBP_DST(3, 3) = WEBP_AVG3(K, J, I);
        WEBP_DST(1, 3) = WEBP_AVG3(L, K, J);
        return;
    }
    default: { /* 9: HU */
        const int I = dst[-1], J = dst[-1 + WEBP_BPS];
        const int K = dst[-1 + 2 * WEBP_BPS],
                  L = dst[-1 + 3 * WEBP_BPS];
        WEBP_DST(0, 0) = WEBP_AVG2(I, J);
        WEBP_DST(2, 0) = WEBP_DST(0, 1) = WEBP_AVG2(J, K);
        WEBP_DST(2, 1) = WEBP_DST(0, 2) = WEBP_AVG2(K, L);
        WEBP_DST(1, 0) = WEBP_AVG3(I, J, K);
        WEBP_DST(3, 0) = WEBP_DST(1, 1) = WEBP_AVG3(J, K, L);
        WEBP_DST(3, 1) = WEBP_DST(1, 2) = WEBP_AVG3(K, L, L);
        WEBP_DST(3, 2) = WEBP_DST(2, 2) = WEBP_DST(0, 3) =
            WEBP_DST(1, 3) = WEBP_DST(2, 3) = WEBP_DST(3, 3) =
            (u8)L;
        return;
    }
    }
}

/* 8x8 chroma predictors; mode uses the same position
   adjustment as luma16 (DC variants 4/5/6) */
static void webp_pred_chroma8(u8 *dst, int mode)
{
    int i, j;
    switch (mode) {
    case 1: /* TM */
        webp_pred_tm(dst, 8);
        return;
    case 2: /* V */
        for (j = 0; j < 8; j++)
            webp_memcpy(dst + j * WEBP_BPS, dst - WEBP_BPS, 8);
        return;
    case 3: /* H */
        for (j = 0; j < 8; j++)
            webp_memset(dst + j * WEBP_BPS, dst[-1 + j * WEBP_BPS],
                        8);
        return;
    case 4: { /* DC, no top */
        int dc = 4;
        for (i = 0; i < 8; i++)
            dc += dst[-1 + i * WEBP_BPS];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            webp_memset(dst + j * WEBP_BPS, (u8)dc, 8);
        return;
    }
    case 5: { /* DC, no left */
        int dc = 4;
        for (i = 0; i < 8; i++)
            dc += dst[i - WEBP_BPS];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            webp_memset(dst + j * WEBP_BPS, (u8)dc, 8);
        return;
    }
    case 6: /* DC, neither */
        for (j = 0; j < 8; j++)
            webp_memset(dst + j * WEBP_BPS, 0x80, 8);
        return;
    default: { /* 0: DC */
        int dc = 8;
        for (i = 0; i < 8; i++)
            dc += dst[i - WEBP_BPS] + dst[-1 + i * WEBP_BPS];
        dc >>= 4;
        for (j = 0; j < 8; j++)
            webp_memset(dst + j * WEBP_BPS, (u8)dc, 8);
        return;
    }
    }
}

/* position adjustment: only DC changes with position */
static int webp_check_mode(int mb_x, int mb_y, int mode)
{
    if (mode == 0) {
        if (mb_x == 0)
            return mb_y == 0 ? 6 : 5;
        return mb_y == 0 ? 4 : 0;
    }
    return mode;
}
#undef WEBP_DST
#undef WEBP_AVG3
#undef WEBP_AVG2

/* ---------------- reconstruction ---------------- */
static const u16 webp_scan[16] = {
    0, 4, 8, 12,
    0 + 4 * WEBP_BPS, 4 + 4 * WEBP_BPS,
    8 + 4 * WEBP_BPS, 12 + 4 * WEBP_BPS,
    0 + 8 * WEBP_BPS, 4 + 8 * WEBP_BPS,
    8 + 8 * WEBP_BPS, 12 + 8 * WEBP_BPS,
    0 + 12 * WEBP_BPS, 4 + 12 * WEBP_BPS,
    8 + 12 * WEBP_BPS, 12 + 12 * WEBP_BPS
};

/* Reconstruct one macroblock in the scratch and copy it
   into the planes. The scratch setup (left column 129,
   corner handling, left rotation, top stash) follows the
   reference's ReconstructRow exactly. */
static void webp_reconstruct_mb(int mb_x, int mb_y,
                                const short *coeffs)
{
    u8 *yd = WEBP_YD, *ud = WEBP_UD, *vd = WEBP_VD;
    int j, n;
    if (mb_x > 0) { /* rotate in the left samples */
        for (j = -1; j < 16; j++) {
            u8 *d = yd + j * WEBP_BPS - 4;
            const u8 *s = yd + j * WEBP_BPS + 12;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        }
        for (j = -1; j < 8; j++) {
            u8 *d = ud + j * WEBP_BPS - 4;
            const u8 *s = ud + j * WEBP_BPS + 4;
            u8 *dv = vd + j * WEBP_BPS - 4;
            const u8 *sv = vd + j * WEBP_BPS + 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
            dv[0] = sv[0]; dv[1] = sv[1]; dv[2] = sv[2];
            dv[3] = sv[3];
        }
    }
    if (mb_y > 0) { /* bring the top samples in */
        webp_memcpy(yd - WEBP_BPS, webp_top_y[mb_x], 16);
        webp_memcpy(ud - WEBP_BPS, webp_top_u[mb_x], 8);
        webp_memcpy(vd - WEBP_BPS, webp_top_v[mb_x], 8);
    }
    if (webp_mb_is4[mb_x]) { /* 4x4 */
        u8 *tr = yd - WEBP_BPS + 16; /* top-right extension */
        u32 bits = webp_cur_nz_y;
        if (mb_y > 0) {
            if (mb_x >= webp_mbw - 1) {
                webp_memset(tr, webp_top_y[mb_x][15], 4);
            } else {
                webp_memcpy(tr, webp_top_y[mb_x + 1], 4);
            }
        }
        /* replicate the top-right 4 samples down to the
           block rows below (rows 3, 7, 11) */
        webp_memcpy(tr + 4 * WEBP_BPS, tr, 4);
        webp_memcpy(tr + 8 * WEBP_BPS, tr, 4);
        webp_memcpy(tr + 12 * WEBP_BPS, tr, 4);
        for (n = 0; n < 16; n++, bits <<= 2) {
            u8 *dst = yd + webp_scan[n];
            webp_pred_luma4(dst, webp_mb_modes[mb_x][n]);
            webp_do_transform(bits, coeffs + n * 16, dst);
        }
    } else { /* 16x16 */
        const int pred = webp_check_mode(mb_x, mb_y,
                                         webp_mb_modes[mb_x][0]);
        u32 bits = webp_cur_nz_y;
        webp_pred_luma16(yd, pred);
        if (bits != 0) {
            for (n = 0; n < 16; n++, bits <<= 2)
                webp_do_transform(bits, coeffs + n * 16,
                                  yd + webp_scan[n]);
        }
    }
    { /* chroma */
        const u32 bits_uv = webp_cur_nz_uv;
        const int pred = webp_check_mode(mb_x, mb_y,
                                         webp_mb_uvmode[mb_x]);
        webp_pred_chroma8(ud, pred);
        webp_pred_chroma8(vd, pred);
        webp_do_uv_transform(bits_uv, coeffs + 16 * 16, ud);
        webp_do_uv_transform(bits_uv >> 8, coeffs + 20 * 16, vd);
    }
    /* stash the bottom row as the next row's top */
    if (mb_y < webp_mbh - 1) {
        webp_memcpy(webp_top_y[mb_x], yd + 15 * WEBP_BPS, 16);
        webp_memcpy(webp_top_u[mb_x], ud + 7 * WEBP_BPS, 8);
        webp_memcpy(webp_top_v[mb_x], vd + 7 * WEBP_BPS, 8);
    }
    { /* copy the block into the (padded) planes */
        const int yw = webp_yw, uw = webp_uw;
        for (j = 0; j < 16; j++)
            webp_memcpy(webp_y_plane +
                        (mb_y * 16 + j) * yw + mb_x * 16,
                        yd + j * WEBP_BPS, 16);
        for (j = 0; j < 8; j++) {
            webp_memcpy(webp_u_plane +
                        (mb_y * 8 + j) * uw + mb_x * 8,
                        ud + j * WEBP_BPS, 8);
            webp_memcpy(webp_v_plane +
                        (mb_y * 8 + j) * uw + mb_x * 8,
                        vd + j * WEBP_BPS, 8);
        }
    }
}

/* prepare the scratch for a new macroblock row */
static void webp_reconstruct_row_init(int mb_y)
{
    u8 *yd = WEBP_YD, *ud = WEBP_UD, *vd = WEBP_VD;
    int j;
    for (j = 0; j < 16; j++)
        yd[j * WEBP_BPS - 1] = 129;
    for (j = 0; j < 8; j++) {
        ud[j * WEBP_BPS - 1] = 129;
        vd[j * WEBP_BPS - 1] = 129;
    }
    if (mb_y > 0) {
        yd[-1 - WEBP_BPS] = 129;
        ud[-1 - WEBP_BPS] = 129;
        vd[-1 - WEBP_BPS] = 129;
    } else {
        webp_memset(yd - WEBP_BPS - 1, 127, 16 + 4 + 1);
        webp_memset(ud - WEBP_BPS - 1, 127, 8 + 1);
        webp_memset(vd - WEBP_BPS - 1, 127, 8 + 1);
    }
}

/* ---------------- loop filter ----------------
   The reference filters row y once row y + 1 exists;
   filtering the finished planes in macroblock raster
   order touches every edge in the same order with the
   same inputs (an edge's filter reads only samples the
   streaming order has already finalized), so the result
   is identical. */
static void webp_filter2(u8 *p, int step)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    const int a = 3 * (q0 - p0) + webp_sclip1(p1 - q1);
    const int a1 = webp_sclip2((a + 4) >> 3);
    const int a2 = webp_sclip2((a + 3) >> 3);
    p[-step] = (u8)webp_clip8(p0 + a2);
    p[0] = (u8)webp_clip8(q0 - a1);
}

static void webp_filter4(u8 *p, int step)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    const int a = 3 * (q0 - p0);
    const int a1 = webp_sclip2((a + 4) >> 3);
    const int a2 = webp_sclip2((a + 3) >> 3);
    const int a3 = (a1 + 1) >> 1;
    p[-2 * step] = (u8)webp_clip8(p1 + a3);
    p[-step] = (u8)webp_clip8(p0 + a2);
    p[0] = (u8)webp_clip8(q0 - a1);
    p[step] = (u8)webp_clip8(q1 - a3);
}

static void webp_filter6(u8 *p, int step)
{
    const int p2 = p[-3 * step], p1 = p[-2 * step],
              p0 = p[-step];
    const int q0 = p[0], q1 = p[step], q2 = p[2 * step];
    const int a = webp_sclip1(3 * (q0 - p0) +
                              webp_sclip1(p1 - q1));
    const int a1 = (27 * a + 63) >> 7;
    const int a2 = (18 * a + 63) >> 7;
    const int a3 = (9 * a + 63) >> 7;
    p[-3 * step] = (u8)webp_clip8(p2 + a3);
    p[-2 * step] = (u8)webp_clip8(p1 + a2);
    p[-step] = (u8)webp_clip8(p0 + a1);
    p[0] = (u8)webp_clip8(q0 - a1);
    p[step] = (u8)webp_clip8(q1 - a2);
    p[2 * step] = (u8)webp_clip8(q2 - a3);
}

static int webp_hev(const u8 *p, int step, int thresh)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    return webp_abs(p1 - p0) > thresh ||
           webp_abs(q1 - q0) > thresh;
}

static int webp_needs_filter(const u8 *p, int step, int t)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    return (4 * webp_abs(p0 - q0) + webp_abs(p1 - q1)) <= t;
}

static int webp_needs_filter2(const u8 *p, int step, int t,
                              int it)
{
    const int p3 = p[-4 * step], p2 = p[-3 * step],
              p1 = p[-2 * step], p0 = p[-step], q0 = p[0];
    const int q1 = p[step], q2 = p[2 * step], q3 = p[3 * step];
    if ((4 * webp_abs(p0 - q0) + webp_abs(p1 - q1)) > t)
        return 0;
    return webp_abs(p3 - p2) <= it && webp_abs(p2 - p1) <= it &&
           webp_abs(p1 - p0) <= it && webp_abs(q3 - q2) <= it &&
           webp_abs(q2 - q1) <= it && webp_abs(q1 - q0) <= it;
}

/* one edge of length `size`, complex form: step_across is
   the offset between the edge's sample lines, step_along
   the offset along the edge */
static void webp_filter_loop26(u8 *p, int step_across,
                               int step_along, int size,
                               int thresh, int ithresh,
                               int hev_thresh)
{
    const int thresh2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (webp_needs_filter2(p, step_across, thresh2,
                               ithresh)) {
            if (webp_hev(p, step_across, hev_thresh))
                webp_filter2(p, step_across);
            else
                webp_filter6(p, step_across);
        }
        p += step_along;
    }
}

static void webp_filter_loop24(u8 *p, int step_across,
                               int step_along, int size,
                               int thresh, int ithresh,
                               int hev_thresh)
{
    const int thresh2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (webp_needs_filter2(p, step_across, thresh2,
                               ithresh)) {
            if (webp_hev(p, step_across, hev_thresh))
                webp_filter2(p, step_across);
            else
                webp_filter4(p, step_across);
        }
        p += step_along;
    }
}

/* filter one macroblock's edges in the planes, in the
   reference's order: horizontal (left) edge, horizontal
   inner edges, vertical (top) edge, vertical inner */
static void webp_filter_mb(int mb_x, int mb_y)
{
    const u8 fi = webp_finfo[mb_y * webp_mbw + mb_x];
    const int seg = fi & 3, is4 = (fi >> 2) & 1,
              inner = (fi >> 3) & 1;
    const int limit = webp_fs_limit[seg][is4];
    const int ilevel = webp_fs_ilevel[seg][is4];
    const int hev = webp_fs_hev[seg][is4];
    const int yw = webp_yw, uw = webp_uw;
    u8 *yd = webp_y_plane + mb_y * 16 * yw + mb_x * 16;
    u8 *ud = webp_u_plane + mb_y * 8 * uw + mb_x * 8;
    u8 *vd = webp_v_plane + mb_y * 8 * uw + mb_x * 8;
    int i, k;
    if (limit == 0)
        return;
    if (webp_filter_type == 1) { /* simple: luma only */
        if (mb_x > 0) { /* left edge: across = 1 */
            const int t2 = 2 * (limit + 4) + 1;
            for (i = 0; i < 16; i++)
                if (webp_needs_filter(yd + i * yw, 1, t2))
                    webp_filter2(yd + i * yw, 1);
        }
        if (inner) {
            const int t2 = 2 * limit + 1;
            for (k = 1; k <= 3; k++)
                for (i = 0; i < 16; i++)
                    if (webp_needs_filter(yd + i * yw + 4 * k,
                                          1, t2))
                        webp_filter2(yd + i * yw + 4 * k, 1);
        }
        if (mb_y > 0) { /* top edge: across = stride */
            const int t2 = 2 * (limit + 4) + 1;
            for (i = 0; i < 16; i++)
                if (webp_needs_filter(yd + i, yw, t2))
                    webp_filter2(yd + i, yw);
        }
        if (inner) {
            const int t2 = 2 * limit + 1;
            for (k = 1; k <= 3; k++)
                for (i = 0; i < 16; i++)
                    if (webp_needs_filter(yd + 4 * k * yw + i,
                                          yw, t2))
                        webp_filter2(yd + 4 * k * yw + i, yw);
        }
        return;
    }
    /* complex: (p, step_across, step_along, size, ...) */
    if (mb_x > 0) { /* left edges: across = 1 */
        webp_filter_loop26(yd, 1, yw, 16, limit + 4, ilevel,
                           hev);
        webp_filter_loop26(ud, 1, uw, 8, limit + 4, ilevel,
                           hev);
        webp_filter_loop26(vd, 1, uw, 8, limit + 4, ilevel,
                           hev);
    }
    if (inner) {
        for (k = 1; k <= 3; k++)
            webp_filter_loop24(yd + 4 * k, 1, yw, 16, limit,
                               ilevel, hev);
        webp_filter_loop24(ud + 4, 1, uw, 8, limit, ilevel,
                           hev);
        webp_filter_loop24(vd + 4, 1, uw, 8, limit, ilevel,
                           hev);
    }
    if (mb_y > 0) { /* top edges: across = stride */
        webp_filter_loop26(yd, yw, 1, 16, limit + 4, ilevel,
                           hev);
        webp_filter_loop26(ud, uw, 1, 8, limit + 4, ilevel,
                           hev);
        webp_filter_loop26(vd, uw, 1, 8, limit + 4, ilevel,
                           hev);
    }
    if (inner) {
        for (k = 1; k <= 3; k++)
            webp_filter_loop24(yd + 4 * k * yw, yw, 1, 16,
                               limit, ilevel, hev);
        webp_filter_loop24(ud + 4 * uw, uw, 1, 8, limit,
                           ilevel, hev);
        webp_filter_loop24(vd + 4 * uw, uw, 1, 8, limit,
                           ilevel, hev);
    }
}

static void webp_filter_frame(void)
{
    int mb_x, mb_y;
    if (webp_filter_type == 0)
        return;
    for (mb_y = 0; mb_y < webp_mbh; mb_y++)
        for (mb_x = 0; mb_x < webp_mbw; mb_x++)
            webp_filter_mb(mb_x, mb_y);
}

/* ---------------- frame decode driver ---------------- */
static void webp_reset_header_state(void)
{
    int s;
    webp_use_segment = 0;
    webp_update_map = 0;
    webp_abs_delta = 1;
    for (s = 0; s < 4; s++) {
        webp_seg_q[s] = 0;
        webp_seg_f[s] = 0;
        webp_ref_lf[s] = 0;
        webp_mode_lf[s] = 0;
    }
    for (s = 0; s < 3; s++)
        webp_seg_probs[s] = 255;
    webp_use_skip = 0;
    webp_skip_p = 0;
}

static int webp_decode_frame(const u8 *data, int len,
                             webpdec_info *info)
{
    u32 bits;
    int part0_len, token_len, nparts_m1, p, mb_x, mb_y, i;
    const u8 *token_area;
    webp_reset_header_state();
    if (len < 10)
        return WEBPDEC_E_TRUNC;
    bits = (u32)data[0] | ((u32)data[1] << 8) |
           ((u32)data[2] << 16);
    if (bits & 1)
        return WEBPDEC_E_UNSUP; /* not a key frame */
    if (((bits >> 1) & 7) > 3)
        return WEBPDEC_E_FORMAT;
    if (!((bits >> 4) & 1))
        return WEBPDEC_E_UNSUP; /* frame not shown */
    part0_len = (int)(bits >> 5);
    if (data[3] != 0x9d || data[4] != 0x01 || data[5] != 0x2a)
        return WEBPDEC_E_FORMAT;
    webp_w = (data[6] | (data[7] << 8)) & 0x3fff;
    webp_h = (data[8] | (data[9] << 8)) & 0x3fff;
    if (webp_w == 0 || webp_h == 0)
        return WEBPDEC_E_FORMAT;
    if (webp_w > WEBPDEC_MAX_W || webp_h > WEBPDEC_MAX_H)
        return WEBPDEC_E_TOOBIG;
    if (10 + part0_len > len)
        return WEBPDEC_E_TRUNC;
    webp_mbw = (webp_w + 15) >> 4;
    webp_mbh = (webp_h + 15) >> 4;
    webp_yw = webp_mbw * 16;
    webp_uw = webp_mbw * 8;
    webp_bd_init(&webp_hdr, data + 10, part0_len);
    /* colorspace and clamp-type bits: read and ignored,
       exactly like the reference decoder */
    (void)webp_bd_bit(&webp_hdr, 128);
    (void)webp_bd_bit(&webp_hdr, 128);
    webp_parse_segment_header(&webp_hdr);
    if (webp_hdr.eof)
        return WEBPDEC_E_TRUNC;
    webp_parse_filter_header(&webp_hdr);
    if (webp_hdr.eof)
        return WEBPDEC_E_TRUNC;
    /* token partitions */
    nparts_m1 = (1 << webp_bd_value(&webp_hdr, 2)) - 1;
    webp_num_parts = nparts_m1 + 1;
    token_area = data + 10 + part0_len;
    token_len = len - 10 - part0_len;
    if (token_len < 3 * nparts_m1)
        return WEBPDEC_E_TRUNC;
    {
        const u8 *pos = token_area + 3 * nparts_m1;
        int remaining = token_len - 3 * nparts_m1;
        for (p = 0; p < nparts_m1; p++) {
            int sz = token_area[3 * p] |
                     (token_area[3 * p + 1] << 8) |
                     (token_area[3 * p + 2] << 16);
            if (sz > remaining)
                sz = remaining; /* the reference clamps too;
                                   the readers flag the eof */
            webp_bd_init(&webp_parts[p], pos, sz);
            pos += sz;
            remaining -= sz;
        }
        webp_bd_init(&webp_parts[nparts_m1], pos, remaining);
    }
    webp_parse_quant(&webp_hdr);
    (void)webp_bd_bit(&webp_hdr, 128); /* update_proba: ignored */
    webp_parse_proba(&webp_hdr);
    webp_precompute_filter_strengths();
    /* reset the per-frame contexts */
    for (i = 0; i < webp_mbw; i++) {
        int k;
        for (k = 0; k < 4; k++) {
            webp_tnz_y[i][k] = 0;
            webp_top_modes[i][k] = 0;
        }
        for (k = 0; k < 2; k++) {
            webp_tnz_u[i][k] = 0;
            webp_tnz_v[i][k] = 0;
        }
        webp_tnz_dc[i] = 0;
    }
    for (mb_y = 0; mb_y < webp_mbh; mb_y++) {
        webp_bd *token_br = &webp_parts[mb_y & nparts_m1];
        for (i = 0; i < 4; i++) {
            webp_lnz_y[i] = 0;
            webp_left_modes[i] = 0;
        }
        webp_lnz_u[0] = webp_lnz_u[1] = 0;
        webp_lnz_v[0] = webp_lnz_v[1] = 0;
        webp_lnz_dc = 0;
        for (mb_x = 0; mb_x < webp_mbw; mb_x++)
            webp_parse_intra_mode(&webp_hdr, mb_x);
        if (webp_hdr.eof)
            return WEBPDEC_E_TRUNC;
        webp_reconstruct_row_init(mb_y);
        for (mb_x = 0; mb_x < webp_mbw; mb_x++) {
            int skip = webp_use_skip ? webp_mb_skip[mb_x] : 0;
            if (!skip) {
                skip = webp_parse_residuals(token_br, mb_x,
                                            webp_coeffs);
            } else {
                int k;
                for (k = 0; k < 4; k++) {
                    webp_tnz_y[mb_x][k] = 0;
                    webp_lnz_y[k] = 0;
                }
                for (k = 0; k < 2; k++) {
                    webp_tnz_u[mb_x][k] = 0;
                    webp_tnz_v[mb_x][k] = 0;
                    webp_lnz_u[k] = 0;
                    webp_lnz_v[k] = 0;
                }
                if (!webp_mb_is4[mb_x]) {
                    webp_tnz_dc[mb_x] = 0;
                    webp_lnz_dc = 0;
                }
                webp_cur_nz_y = 0;
                webp_cur_nz_uv = 0;
            }
            if (token_br->eof)
                return WEBPDEC_E_TRUNC;
            if (webp_filter_type > 0) {
                const int seg = webp_mb_segment[mb_x];
                const int is4 = webp_mb_is4[mb_x];
                webp_finfo[mb_y * webp_mbw + mb_x] =
                    (u8)(seg | (is4 << 2) |
                         ((is4 || !skip) << 3));
            }
            webp_reconstruct_mb(mb_x, mb_y, webp_coeffs);
        }
    }
    webp_filter_frame();
    info->w = webp_w;
    info->h = webp_h;
    info->filter_type = webp_filter_type;
    info->partitions = webp_num_parts;
    return WEBPDEC_OK;
}

/* ---------------- YUV -> RGB conversion ----------------
   The reference's fixed-point BT.601 conversion. */
static int webp_mulhi(int v, int c)
{
    return (v * c) >> 8;
}
static int webp_yuv_r(int y, int v)
{
    return webp_clip8((webp_mulhi(y, 19077) +
                       webp_mulhi(v, 26149) - 14234) >> 6);
}
static int webp_yuv_g(int y, int u, int v)
{
    return webp_clip8((webp_mulhi(y, 19077) -
                       webp_mulhi(u, 6419) -
                       webp_mulhi(v, 13320) + 8708) >> 6);
}
static int webp_yuv_b(int y, int u)
{
    return webp_clip8((webp_mulhi(y, 19077) +
                       webp_mulhi(u, 33050) - 17685) >> 6);
}

/* chroma upsampling mode: 1 = fancy (bilinear, the
   reference default), 0 = point sampling. The host test
   flips this to measure both against Pillow; the guest
   always runs the default. */
static int webp_upsample_fancy = 1;

static void webp_put_px(int mode, u8 *out, int idx, int y,
                        int u, int v)
{
    const int r = webp_yuv_r(y, v);
    const int g = webp_yuv_g(y, u, v);
    const int b = webp_yuv_b(y, u);
    if (mode == 0) {
        const int rg = (r & 0xf8) | (g >> 5);
        const int gb = ((g << 3) & 0xe0) | (b >> 3);
        ((u16 *)out)[idx] = (u16)((rg << 8) | gb);
    } else {
        out[idx * 3 + 0] = (u8)r;
        out[idx * 3 + 1] = (u8)g;
        out[idx * 3 + 2] = (u8)b;
    }
}

/* One fancy line pair over the padded width. y1 may be
   NULL (single line). Rows are stored only when their
   index is visible (< webp_h) and only x < webp_w. */
static void webp_fancy_pair(const u8 *y0, const u8 *y1,
                            const u8 *tu, const u8 *tv,
                            const u8 *cu, const u8 *cv,
                            int row0, int mode, u8 *out)
{
    const int len = webp_yw; /* padded width */
    const int w = webp_w;
    const int have1 = y1 != 0 && row0 + 1 < webp_h;
    const int have0 = row0 < webp_h;
    u8 *dst0 = out + (mode == 0 ? row0 * w * 2 : row0 * w * 3);
    u8 *dst1 = out + (mode == 0 ? (row0 + 1) * w * 2 :
                                  (row0 + 1) * w * 3);
    int tl_u = tu[0], tl_v = tv[0], l_u = cu[0], l_v = cv[0];
    int x;
    if (have0)
        webp_put_px(mode, dst0, 0, y0[0],
                    (3 * tl_u + l_u + 2) >> 2,
                    (3 * tl_v + l_v + 2) >> 2);
    if (have1)
        webp_put_px(mode, dst1, 0, y1[0],
                    (3 * l_u + tl_u + 2) >> 2,
                    (3 * l_v + tl_v + 2) >> 2);
    for (x = 1; x <= ((len - 1) >> 1); x++) {
        const int t_u = tu[x], t_v = tv[x];
        const int c_u = cu[x], c_v = cv[x];
        const int avg_u = tl_u + t_u + l_u + c_u + 8;
        const int avg_v = tl_v + t_v + l_v + c_v + 8;
        const int d12_u = (avg_u + 2 * (t_u + l_u)) >> 3;
        const int d12_v = (avg_v + 2 * (t_v + l_v)) >> 3;
        const int d03_u = (avg_u + 2 * (tl_u + c_u)) >> 3;
        const int d03_v = (avg_v + 2 * (tl_v + c_v)) >> 3;
        if (have0) {
            if (2 * x - 1 < w)
                webp_put_px(mode, dst0, 2 * x - 1, y0[2 * x - 1],
                            (d12_u + tl_u) >> 1,
                            (d12_v + tl_v) >> 1);
            if (2 * x < w)
                webp_put_px(mode, dst0, 2 * x, y0[2 * x],
                            (d03_u + t_u) >> 1,
                            (d03_v + t_v) >> 1);
        }
        if (have1) {
            if (2 * x - 1 < w)
                webp_put_px(mode, dst1, 2 * x - 1, y1[2 * x - 1],
                            (d03_u + l_u) >> 1,
                            (d03_v + l_v) >> 1);
            if (2 * x < w)
                webp_put_px(mode, dst1, 2 * x, y1[2 * x],
                            (d12_u + c_u) >> 1,
                            (d12_v + c_v) >> 1);
        }
        tl_u = t_u; tl_v = t_v; l_u = c_u; l_v = c_v;
    }
    if (!(len & 1)) {
        if (have0 && len - 1 < w)
            webp_put_px(mode, dst0, len - 1, y0[len - 1],
                        (3 * tl_u + l_u + 2) >> 2,
                        (3 * tl_v + l_v + 2) >> 2);
        if (have1 && len - 1 < w)
            webp_put_px(mode, dst1, len - 1, y1[len - 1],
                        (3 * l_u + tl_u + 2) >> 2,
                        (3 * l_v + tl_v + 2) >> 2);
    }
}

static void webp_convert(int mode, u8 *out)
{
    const int hp = webp_mbh * 16; /* padded height */
    int r;
    if (!webp_upsample_fancy) {
        /* point sampling: pixel (x, y) takes chroma
           (x/2, y/2) of the padded planes */
        int x, y;
        for (y = 0; y < webp_h; y++) {
            const u8 *yr = webp_y_plane + y * webp_yw;
            const u8 *ur = webp_u_plane + (y >> 1) * webp_uw;
            const u8 *vr = webp_v_plane + (y >> 1) * webp_uw;
            u8 *dst = out + (mode == 0 ? y * webp_w * 2 :
                                         y * webp_w * 3);
            for (x = 0; x < webp_w; x++)
                webp_put_px(mode, dst, x, yr[x], ur[x >> 1],
                            vr[x >> 1]);
        }
        return;
    }
    /* fancy: the reference's line-pair driver, run over
       the padded picture. Row 0 is a single with the
       chroma row mirrored; rows (2r-1, 2r) pair chroma
       rows (r-1, r); an even padded height ends with a
       single last row on its own chroma row. */
    webp_fancy_pair(webp_y_plane, 0,
                    webp_u_plane, webp_v_plane,
                    webp_u_plane, webp_v_plane, 0, mode, out);
    for (r = 1; 2 * r <= hp - 1; r++) {
        const u8 *y0 = webp_y_plane + (2 * r - 1) * webp_yw;
        const u8 *y1 = y0 + webp_yw;
        const u8 *tu = webp_u_plane + (r - 1) * webp_uw;
        const u8 *tv = webp_v_plane + (r - 1) * webp_uw;
        const u8 *cu = webp_u_plane + r * webp_uw;
        const u8 *cv = webp_v_plane + r * webp_uw;
        if (2 * r - 1 >= webp_h)
            break;
        webp_fancy_pair(y0, y1, tu, tv, cu, cv, 2 * r - 1,
                        mode, out);
    }
    if (!(hp & 1) && hp - 1 < webp_h) {
        const int q = hp / 2 - 1;
        webp_fancy_pair(webp_y_plane + (hp - 1) * webp_yw, 0,
                        webp_u_plane + q * webp_uw,
                        webp_v_plane + q * webp_uw,
                        webp_u_plane + q * webp_uw,
                        webp_v_plane + q * webp_uw,
                        hp - 1, mode, out);
    }
}

/* ---------------- VP8L lossless + ALPH ------------
   WEBP-S2: the lossless format and the lossy format's
   alpha channel, written from the WebP Lossless
   Bitstream Specification and cross-checked against
   libwebp's decoder source where the prose is
   ambiguous (see below). A Python prototype of this
   exact code decoded the full host battery (21 VP8L
   samples + 60 randomized fuzz images) pixel-exact
   against Pillow/libwebp, and all 9 ALPH samples
   alpha-exact.

   Semantics pinned by that prototype:
   - A spatially-coded image is: color-cache-info,
     meta-prefix section, prefix-code groups, pixels.
     Sub-images (entropy/predictor/color/palette) have
     cache-info + data only.
   - The "max_symbol" field of a normal prefix code
     bounds the number of code-length TOKENS read
     (libwebp ReadHuffmanCodeLengths), not the number
     of length entries produced; entries are bounded
     by the alphabet size, and a run crossing it is an
     error. Misreading this desyncs every trimmed code
     whose runs jump (e.g. lengths {0:1, 42:2, 43:2}
     stored as 4 tokens).
   - Prefix codes must be complete (full tree) or a
     single leaf; a single leaf consumes no bits.
     Duplicate symbols in a simple code collapse.
   - Distance codes 1..120 use the plane mapping
     (table verified entry-by-entry against libwebp's
     kCodeToPlane).
   - The palette image is per-channel delta coded.
   - ALPH compression=1 is a headerless VP8L stream;
     the alpha plane is its green channel; the stored
     filter (0..3) is then undone.

   Limits (explicit errors, never a crash): image
   dimensions as the VP8 path (1024x1024), at most
   WL_GROUPS_MAX meta prefix groups. */

typedef struct {
    const u8 *next, *end;
    u32 window;     /* pending bits, LSB first */
    int nbits;      /* valid bits in window */
    int eof;        /* a read needed bits past the end */
} wl_br;

static void wl_br_init(wl_br *br, const u8 *p, int len)
{
    br->next = p;
    br->end = p + len;
    br->window = 0;
    br->nbits = 0;
    br->eof = 0;
}

/* n in [0, 24]; reads past the end yield zero bits and
   raise eof (libwebp bit-reader semantics) */
static int wl_read(wl_br *br, int n)
{
    int v;
    while (br->nbits < n) {
        if (br->next >= br->end) {
            br->eof = 1;
            break;
        }
        br->window |= (u32)(*br->next++) << br->nbits;
        br->nbits += 8;
    }
    v = (int)(br->window & ((1u << n) - 1));
    br->window >>= n;
    br->nbits -= n;
    if (br->nbits < 0)
        br->nbits = 0;
    return v;
}

/* ---- prefix codes ---- */
typedef struct {
    u16 counts[16]; /* codes per length */
    int total;      /* nonzero lengths */
    int single;     /* symbol when total == 1, else -1 */
    u16 *syms;      /* canonical-order symbols (pool) */
} wl_huff;

#define WL_GROUPS_MAX 32
#define WL_POOL_MAX (WL_GROUPS_MAX * 3200)
static u16 wl_pool[WL_POOL_MAX];
static int wl_pool_used;
static u8 wl_len_scratch[256 + 24 + 2048];

typedef struct {
    wl_huff c[5];   /* green, red, blue, alpha, dist */
} wl_group;
static wl_group wl_groups[WL_GROUPS_MAX];

/* Build a prefix code from code lengths. Returns 0 on
   success, -1 on an invalid code (empty, oversubscribed
   or incomplete multi-symbol). */
static int wl_build(const u8 *lengths, int alphabet,
                    wl_huff *h)
{
    int i, len, left = 1, offs[17];
    h->total = 0;
    h->single = -1;
    h->syms = 0;
    for (i = 0; i < 16; i++)
        h->counts[i] = 0;
    for (i = 0; i < alphabet; i++) {
        if (lengths[i] > 15)
            return -1;
        if (lengths[i]) {
            h->counts[lengths[i]]++;
            h->total++;
            h->single = i;
        }
    }
    if (h->total == 0)
        return -1;
    if (h->total == 1)
        return 0; /* single leaf: consumes no bits */
    for (len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->counts[len];
        if (left < 0)
            return -1; /* oversubscribed */
    }
    if (left != 0)
        return -1; /* incomplete */
    offs[1] = 0;
    for (len = 1; len < 16; len++)
        offs[len + 1] = offs[len] + h->counts[len];
    if (wl_pool_used + h->total > WL_POOL_MAX)
        return -1;
    h->syms = wl_pool + wl_pool_used;
    wl_pool_used += h->total;
    for (i = 0; i < alphabet; i++) {
        if (lengths[i])
            h->syms[offs[lengths[i]]++] = (u16)i;
    }
    h->single = -1;
    return 0;
}

static int wl_huff_decode(wl_br *br, const wl_huff *h)
{
    int code = 0, first = 0, index = 0, len;
    if (h->total == 1)
        return h->single;
    for (len = 1; len <= 15; len++) {
        code |= wl_read(br, 1);
        if (code - first < h->counts[len])
            return h->syms[index + code - first];
        index += h->counts[len];
        first = (first + h->counts[len]) << 1;
        code <<= 1;
    }
    return -1;
}

static const u8 wl_cl_order[19] = {
    17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11,
    12, 13, 14, 15
};

/* Read one prefix code (simple or normal form). */
static int wl_read_code(wl_br *br, int alphabet,
                        wl_huff *out)
{
    int i;
    if (wl_read(br, 1)) { /* simple code */
        int num = wl_read(br, 1) + 1;
        int is8 = wl_read(br, 1);
        int s0 = wl_read(br, is8 ? 8 : 1);
        for (i = 0; i < alphabet; i++)
            wl_len_scratch[i] = 0;
        if (s0 >= alphabet)
            return -1;
        wl_len_scratch[s0] = 1;
        if (num == 2) {
            int s1 = wl_read(br, 8);
            if (s1 >= alphabet)
                return -1;
            wl_len_scratch[s1] = 1;
        }
        return wl_build(wl_len_scratch, alphabet, out);
    }
    { /* normal code */
        u8 cl_len[19];
        wl_huff cl;
        int num_cl = 4 + wl_read(br, 4);
        int max_tokens, prev = 8, pos = 0, tokens = 0;
        int save = wl_pool_used;
        for (i = 0; i < 19; i++)
            cl_len[i] = 0;
        for (i = 0; i < num_cl; i++)
            cl_len[wl_cl_order[i]] = (u8)wl_read(br, 3);
        if (wl_build(cl_len, 19, &cl))
            return -1;
        if (wl_read(br, 1)) {
            int nbits = 2 + 2 * wl_read(br, 3);
            max_tokens = 2 + wl_read(br, nbits);
            if (max_tokens > alphabet)
                return -1;
        } else {
            max_tokens = alphabet;
        }
        for (i = 0; i < alphabet; i++)
            wl_len_scratch[i] = 0;
        while (pos < alphabet && tokens < max_tokens) {
            int sym = wl_huff_decode(br, &cl);
            if (sym < 0)
                return -1;
            tokens++;
            if (sym < 16) {
                wl_len_scratch[pos++] = (u8)sym;
                if (sym)
                    prev = sym;
            } else {
                int rep, v = 0, k;
                if (sym == 16) {
                    rep = 3 + wl_read(br, 2);
                    v = prev;
                } else if (sym == 17) {
                    rep = 3 + wl_read(br, 3);
                } else {
                    rep = 11 + wl_read(br, 7);
                }
                if (pos + rep > alphabet)
                    return -1;
                for (k = 0; k < rep; k++)
                    wl_len_scratch[pos++] = (u8)v;
            }
        }
        wl_pool_used = save; /* release the CL table */
        return wl_build(wl_len_scratch, alphabet, out);
    }
}

static int wl_prefix_value(wl_br *br, int code)
{
    if (code < 4)
        return code + 1;
    {
        int extra = (code - 2) >> 1;
        int offset = (2 + (code & 1)) << extra;
        return offset + wl_read(br, extra) + 1;
    }
}

/* distance plane mapping for codes 1..120: (xi, yi);
   verified equal to libwebp's kCodeToPlane */
static const signed char wl_dist_xy[120][2] = {
    {0,1}, {1,0}, {1,1}, {-1,1}, {0,2}, {2,0},
    {1,2}, {-1,2}, {2,1}, {-2,1}, {2,2}, {-2,2},
    {0,3}, {3,0}, {1,3}, {-1,3}, {3,1}, {-3,1},
    {2,3}, {-2,3}, {3,2}, {-3,2}, {0,4}, {4,0},
    {1,4}, {-1,4}, {4,1}, {-4,1}, {3,3}, {-3,3},
    {2,4}, {-2,4}, {4,2}, {-4,2}, {0,5}, {3,4},
    {-3,4}, {4,3}, {-4,3}, {5,0}, {1,5}, {-1,5},
    {5,1}, {-5,1}, {2,5}, {-2,5}, {5,2}, {-5,2},
    {4,4}, {-4,4}, {3,5}, {-3,5}, {5,3}, {-5,3},
    {0,6}, {6,0}, {1,6}, {-1,6}, {6,1}, {-6,1},
    {2,6}, {-2,6}, {6,2}, {-6,2}, {4,5}, {-4,5},
    {5,4}, {-5,4}, {3,6}, {-3,6}, {6,3}, {-6,3},
    {0,7}, {7,0}, {1,7}, {-1,7}, {5,5}, {-5,5},
    {7,1}, {-7,1}, {4,6}, {-4,6}, {6,4}, {-6,4},
    {2,7}, {-2,7}, {7,2}, {-7,2}, {3,7}, {-3,7},
    {7,3}, {-7,3}, {5,6}, {-5,6}, {6,5}, {-6,5},
    {8,0}, {4,7}, {-4,7}, {7,4}, {-7,4}, {8,1},
    {8,2}, {6,6}, {-6,6}, {8,3}, {5,7}, {-5,7},
    {7,5}, {-7,5}, {8,4}, {6,7}, {-6,7}, {7,6},
    {-7,6}, {8,5}, {7,7}, {-7,7}, {8,6}, {8,7},
};

static u32 wl_cache[2048];

static int wl_decode_pixels(wl_br *br, int w, int h,
                            const u16 *meta,
                            int prefix_bits, int meta_w,
                            int cache_bits, u32 *out)
{
    const int cache_size = cache_bits ? (1 << cache_bits) : 0;
    int i = 0, k;
    const int n = w * h;
    for (k = 0; k < cache_size; k++)
        wl_cache[k] = 0;
    while (i < n) {
        const wl_group *g;
        int s;
        if (meta) {
            int x = i % w, y = i / w;
            g = &wl_groups[meta[(y >> prefix_bits) * meta_w +
                                (x >> prefix_bits)]];
        } else {
            g = &wl_groups[0];
        }
        s = wl_huff_decode(br, &g->c[0]);
        if (s < 0)
            return -1;
        if (s < 256) {
            int r = wl_huff_decode(br, &g->c[1]);
            int b = wl_huff_decode(br, &g->c[2]);
            int a = wl_huff_decode(br, &g->c[3]);
            u32 px;
            if (r < 0 || b < 0 || a < 0)
                return -1;
            px = ((u32)a << 24) | ((u32)r << 16) |
                 ((u32)s << 8) | (u32)b;
            out[i++] = px;
            if (cache_size)
                wl_cache[(0x1e35a7bdu * px) >>
                         (32 - cache_bits)] = px;
        } else if (s < 280) {
            int length = wl_prefix_value(br, s - 256);
            int dsym = wl_huff_decode(br, &g->c[4]);
            int dcode, dist;
            if (dsym < 0)
                return -1;
            dcode = wl_prefix_value(br, dsym);
            if (dcode <= 120) {
                dist = wl_dist_xy[dcode - 1][0] +
                       wl_dist_xy[dcode - 1][1] * w;
                if (dist < 1)
                    dist = 1;
            } else {
                dist = dcode - 120;
            }
            if (dist > i || i + length > n)
                return -1;
            for (k = 0; k < length; k++) {
                u32 px = out[i - dist];
                out[i++] = px;
                if (cache_size)
                    wl_cache[(0x1e35a7bdu * px) >>
                             (32 - cache_bits)] = px;
            }
        } else {
            u32 px;
            if (!cache_size)
                return -1;
            px = wl_cache[s - 280];
            out[i++] = px;
            wl_cache[(0x1e35a7bdu * px) >>
                     (32 - cache_bits)] = px;
        }
    }
    return 0;
}

#define WL_TILE_MAX (WEBPDEC_MAX_W * WEBPDEC_MAX_H / 16)
static u32 wl_ent_scratch[WL_TILE_MAX];
static u16 wl_meta[WL_TILE_MAX];

/* Decode one entropy-coded image (w*h ARGB pixels)
   into out. top != 0 only for the main ARGB image of
   a VP8L stream (meta prefix codes allowed there). */
static int wl_decode_stream(wl_br *br, int w, int h,
                            int top, u32 *out)
{
    int cache_bits = 0, ngroups = 1, prefix_bits = 0;
    int meta_w = 0, gi, ci;
    const u16 *meta = 0;
    if (wl_read(br, 1)) {
        cache_bits = wl_read(br, 4);
        if (cache_bits < 1 || cache_bits > 11)
            return -1;
    }
    if (top && wl_read(br, 1)) {
        int mw, mh, k, mx = 0;
        prefix_bits = wl_read(br, 3) + 2;
        mw = (w + (1 << prefix_bits) - 1) >> prefix_bits;
        mh = (h + (1 << prefix_bits) - 1) >> prefix_bits;
        if (wl_decode_stream(br, mw, mh, 0, wl_ent_scratch))
            return -1;
        for (k = 0; k < mw * mh; k++) {
            int g = (int)((wl_ent_scratch[k] >> 8) & 0xffff);
            wl_meta[k] = (u16)g;
            if (g > mx)
                mx = g;
        }
        ngroups = mx + 1;
        if (ngroups > WL_GROUPS_MAX)
            return -1;
        meta = wl_meta;
        meta_w = mw;
    }
    wl_pool_used = 0;
    for (gi = 0; gi < ngroups; gi++) {
        for (ci = 0; ci < 5; ci++) {
            int alphabet = (ci == 0)
                ? (256 + 24 + (cache_bits
                               ? (1 << cache_bits) : 0))
                : (ci == 4 ? 40 : 256);
            if (wl_read_code(br, alphabet,
                             &wl_groups[gi].c[ci]))
                return -1;
        }
    }
    return wl_decode_pixels(br, w, h, meta, prefix_bits,
                            meta_w, cache_bits, out);
}

/* ---- transforms ---- */
static u32 wl_argb[WEBPDEC_MAX_W * WEBPDEC_MAX_H];
static u32 wl_tile_a[WL_TILE_MAX]; /* predictor tile */
static u32 wl_tile_b[WL_TILE_MAX]; /* color tile */
static u32 wl_palette[256];
static u8 wl_alpha[WEBPDEC_MAX_W * WEBPDEC_MAX_H];
static u32 wl_rowbuf[WEBPDEC_MAX_W];
static int wl_hdr_alpha; /* alpha_is_used of last VP8L */

typedef struct {
    int type;        /* 0 pred, 1 color, 2 subgreen, 3 index */
    int size_bits;   /* predictor/color */
    int tile_w;      /* predictor/color tile width */
    u32 *tile;       /* predictor/color tile pixels */
    int pal_size;    /* color indexing */
    int width_bits;  /* color indexing */
    int width_before;/* coded width before this transform */
} wl_transform;

static int wl_s8(int v)
{
    return v >= 128 ? v - 256 : v;
}

static int wl_clamp8(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static u32 wl_predict(int mode, u32 L, u32 T, u32 TR,
                      u32 TL)
{
    int sh;
    if (mode == 0)
        return 0xff000000u;
    if (mode == 1)
        return L;
    if (mode == 2)
        return T;
    if (mode == 3)
        return TR;
    if (mode == 4)
        return TL;
    if (mode == 11) {
        int pl = 0, pt = 0;
        for (sh = 0; sh < 32; sh += 8) {
            int est = (int)((L >> sh) & 0xff) +
                      (int)((T >> sh) & 0xff) -
                      (int)((TL >> sh) & 0xff);
            int dl = est - (int)((L >> sh) & 0xff);
            int dt = est - (int)((T >> sh) & 0xff);
            pl += dl < 0 ? -dl : dl;
            pt += dt < 0 ? -dt : dt;
        }
        return pl < pt ? L : T;
    }
    {
        u32 out = 0;
        for (sh = 0; sh < 32; sh += 8) {
            int l = (int)((L >> sh) & 0xff);
            int t = (int)((T >> sh) & 0xff);
            int tr = (int)((TR >> sh) & 0xff);
            int tl = (int)((TL >> sh) & 0xff);
            int v;
            switch (mode) {
            case 5:  v = ((((l + tr) >> 1) + t) >> 1); break;
            case 6:  v = ((l + tl) >> 1); break;
            case 7:  v = ((l + t) >> 1); break;
            case 8:  v = ((tl + t) >> 1); break;
            case 9:  v = ((t + tr) >> 1); break;
            case 10: v = ((((l + tl) >> 1) +
                           ((t + tr) >> 1)) >> 1); break;
            case 12: v = wl_clamp8(l + t - tl); break;
            case 13: {
                int a = (l + t) >> 1;
                v = wl_clamp8(a + (a - tl) / 2);
                break;
            }
            default: v = 0; break;
            }
            out |= (u32)v << sh;
        }
        return out;
    }
}

static void wl_inv_predictor(u32 *px, int w, int h,
                             const wl_transform *tr)
{
    int x, y;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int i = y * w + x, sh;
            u32 pred, res;
            if (x == 0 && y == 0) {
                pred = 0xff000000u;
            } else if (y == 0) {
                pred = px[i - 1];
            } else if (x == 0) {
                pred = px[i - w];
            } else {
                int mode = (int)((tr->tile[(y >> tr->size_bits) *
                                           tr->tile_w +
                                           (x >> tr->size_bits)] >> 8) & 0xff);
                /* TR wraps to this row's first pixel at
                   the right edge (flat i-w+1) */
                pred = wl_predict(mode, px[i - 1],
                                  px[i - w], px[i - w + 1],
                                  px[i - w - 1]);
            }
            res = px[i];
            {
                u32 v = 0;
                for (sh = 0; sh < 32; sh += 8)
                    v |= (u32)((((res >> sh) & 0xff) +
                                ((pred >> sh) & 0xff)) &
                               0xff) << sh;
                px[i] = v;
            }
        }
    }
}

static void wl_inv_color(u32 *px, int w, int h,
                         const wl_transform *tr)
{
    int x, y;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int i = y * w + x;
            u32 cte = tr->tile[(y >> tr->size_bits) *
                               tr->tile_w +
                               (x >> tr->size_bits)];
            int g2r = wl_s8((int)(cte & 0xff));
            int g2b = wl_s8((int)((cte >> 8) & 0xff));
            int r2b = wl_s8((int)((cte >> 16) & 0xff));
            u32 p = px[i];
            int g = (int)((p >> 8) & 0xff);
            int r = ((int)((p >> 16) & 0xff) +
                     ((g2r * wl_s8(g)) >> 5)) & 0xff;
            int b = ((int)(p & 0xff) +
                     ((g2b * wl_s8(g)) >> 5) +
                     ((r2b * wl_s8(r)) >> 5)) & 0xff;
            px[i] = (p & 0xff00ff00u) | ((u32)r << 16) |
                    (u32)b;
        }
    }
}

static void wl_inv_subgreen(u32 *px, int w, int h)
{
    int i, n = w * h;
    for (i = 0; i < n; i++) {
        u32 p = px[i];
        int g = (int)((p >> 8) & 0xff);
        int r = ((int)((p >> 16) & 0xff) + g) & 0xff;
        int b = ((int)(p & 0xff) + g) & 0xff;
        px[i] = (p & 0xff00ff00u) | ((u32)r << 16) |
                (u32)b;
    }
}

static void wl_inv_index(u32 *px, int coded_w, int h,
                         const wl_transform *tr)
{
    const int full_w = tr->width_before;
    const int per = 1 << tr->width_bits;
    const int bits = 8 >> tr->width_bits;
    const int mask = (1 << bits) - 1;
    int x, y, k;
    /* bottom-up with a row buffer: expansion overwrites
       rows whose coded form is no longer needed */
    for (y = h - 1; y >= 0; y--) {
        u32 *src = px + y * coded_w;
        u32 *dst = px + y * full_w;
        for (x = 0; x < coded_w; x++)
            wl_rowbuf[x] = src[x];
        for (x = 0; x < coded_w; x++) {
            int packed = (int)((wl_rowbuf[x] >> 8) & 0xff);
            for (k = 0; k < per; k++) {
                int xx = x * per + k, idx;
                if (xx >= full_w)
                    break;
                idx = (packed >> (k * bits)) & mask;
                dst[xx] = (idx < tr->pal_size)
                              ? wl_palette[idx]
                              : 0;
            }
        }
    }
}

/* Decode a full VP8L image (transforms + main stream +
   inverse transforms) into out as ARGB. With
   with_header, the 33-bit header is read first and
   the dims are stored through pw/ph; otherwise the
   dims come in through pw/ph. */
static int wl_decode_image(wl_br *br, int *pw, int *ph,
                           int with_header, u32 *out)
{
    wl_transform trs[4];
    int ntr = 0, seen = 0, cur_w, k;
    int w = *pw, h = *ph;
    if (with_header) {
        if (wl_read(br, 8) != 0x2f)
            return WEBPDEC_E_FORMAT;
        w = wl_read(br, 14) + 1;
        h = wl_read(br, 14) + 1;
        wl_hdr_alpha = wl_read(br, 1);
        if (wl_read(br, 3) != 0)
            return WEBPDEC_E_FORMAT;
        if (w > WEBPDEC_MAX_W || h > WEBPDEC_MAX_H)
            return WEBPDEC_E_TOOBIG;
        *pw = w;
        *ph = h;
    }
    cur_w = w;
    while (wl_read(br, 1)) {
        int t = wl_read(br, 2);
        wl_transform *tr;
        if (ntr >= 4 || (seen & (1 << t)))
            return WEBPDEC_E_FORMAT;
        seen |= 1 << t;
        tr = &trs[ntr];
        tr->type = t;
        tr->width_before = cur_w;
        tr->tile = 0;
        tr->size_bits = 0;
        tr->tile_w = 0;
        tr->pal_size = 0;
        tr->width_bits = 0;
        if (t == 0 || t == 1) {
            int sb = wl_read(br, 3) + 2;
            int tw = (cur_w + (1 << sb) - 1) >> sb;
            int th = (h + (1 << sb) - 1) >> sb;
            tr->size_bits = sb;
            tr->tile_w = tw;
            tr->tile = (t == 0) ? wl_tile_a : wl_tile_b;
            if (wl_decode_stream(br, tw, th, 0, tr->tile))
                return WEBPDEC_E_ENTROPY;
        } else if (t == 3) {
            int size = wl_read(br, 8) + 1, j, sh;
            u32 prev = 0;
            if (wl_decode_stream(br, size, 1, 0,
                                 wl_palette))
                return WEBPDEC_E_ENTROPY;
            for (j = 0; j < size; j++) {
                u32 p = wl_palette[j], v = 0;
                for (sh = 0; sh < 32; sh += 8)
                    v |= (u32)((((p >> sh) & 0xff) +
                                ((prev >> sh) & 0xff)) &
                               0xff) << sh;
                wl_palette[j] = v;
                prev = v;
            }
            tr->pal_size = size;
            tr->width_bits = (size <= 2) ? 3
                             : (size <= 4) ? 2
                             : (size <= 16) ? 1 : 0;
            cur_w = (cur_w + (1 << tr->width_bits) - 1) >>
                    tr->width_bits;
        }
        ntr++;
    }
    if (wl_decode_stream(br, cur_w, h, 1, out))
        return WEBPDEC_E_ENTROPY;
    for (k = ntr - 1; k >= 0; k--) {
        wl_transform *tr = &trs[k];
        if (tr->type == 0)
            wl_inv_predictor(out, cur_w, h, tr);
        else if (tr->type == 1)
            wl_inv_color(out, cur_w, h, tr);
        else if (tr->type == 2)
            wl_inv_subgreen(out, cur_w, h);
        else {
            wl_inv_index(out, cur_w, h, tr);
            cur_w = tr->width_before;
        }
    }
    if (br->eof)
        return WEBPDEC_E_TRUNC;
    return WEBPDEC_OK;
}

/* Decode an ALPH chunk into alpha_out (w*h bytes),
   unfiltering in place. */
static int wl_decode_alpha(const u8 *data, int len,
                           int w, int h, u8 *alpha_out)
{
    int comp, filt, i, x, y;
    if (len < 1)
        return WEBPDEC_E_TRUNC;
    comp = data[0] & 3;
    filt = (data[0] >> 2) & 3;
    if (comp == 0) {
        if (len < 1 + w * h)
            return WEBPDEC_E_TRUNC;
        for (i = 0; i < w * h; i++)
            alpha_out[i] = data[1 + i];
    } else if (comp == 1) {
        wl_br br;
        int rc, ww = w, hh = h;
        wl_br_init(&br, data + 1, len - 1);
        rc = wl_decode_image(&br, &ww, &hh, 0, wl_argb);
        if (rc)
            return rc;
        for (i = 0; i < w * h; i++)
            alpha_out[i] = (u8)(wl_argb[i] >> 8);
    } else {
        return WEBPDEC_E_FORMAT; /* reserved compression */
    }
    if (filt == 0)
        return WEBPDEC_OK;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            u8 *p = &alpha_out[y * w + x];
            int pred = 0;
            if (filt == 1) {
                pred = (x > 0) ? p[-1]
                       : (y > 0) ? alpha_out[(y - 1) * w]
                                 : 0;
            } else if (filt == 2) {
                pred = (y > 0) ? p[-w]
                       : (x > 0) ? alpha_out[y * w + x - 1]
                                 : 0;
            } else {
                if (x == 0 && y == 0)
                    pred = 0;
                else if (x == 0)
                    pred = alpha_out[(y - 1) * w + x];
                else if (y == 0)
                    pred = p[-1];
                else
                    pred = wl_clamp8((int)p[-1] +
                                     (int)p[-w] -
                                     (int)p[-w - 1]);
            }
            *p = (u8)(pred + *p);
        }
    }
    return WEBPDEC_OK;
}

/* composite one pixel over a background, RGB565 out
   (same truncation packing as webp_put_px mode 0) */
static u16 wl_blend565(int r, int g, int b, int a,
                       int br_, int bg_, int bb_)
{
    r = (r * a + br_ * (255 - a) + 127) / 255;
    g = (g * a + bg_ * (255 - a) + 127) / 255;
    b = (b * a + bb_ * (255 - a) + 127) / 255;
    return (u16)(((r >> 3) << 11) | ((g >> 2) << 5) |
                 (b >> 3));
}

static void wl_composite565(const u32 *px, int n,
                            u16 *out, int br_, int bg_,
                            int bb_)
{
    int i;
    for (i = 0; i < n; i++) {
        u32 p = px[i];
        out[i] = wl_blend565((int)((p >> 16) & 0xff),
                             (int)((p >> 8) & 0xff),
                             (int)(p & 0xff),
                             (int)(p >> 24), br_, bg_, bb_);
    }
}

/* ---------------- RIFF container + entries -------- */
static u32 webp_rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

/* ---------------- animated WebP (ANIM-S1) --------
   VP8X + ANIM + ANMF frames composited onto a
   full-canvas RGBA buffer, pre-composited into the
   caller's pool like gifdec's frames path (<=
   WEBPDEC_MAX_FRAMES frames, frames*w*h <= cap_px,
   over-budget returns WEBPDEC_E_TOOMANY with
   *nframes at the true count).

   Semantics, as libwebp's AnimDecoder implements
   them (host-verified against Pillow, state/anim-s1):
   - the canvas starts transparent black and the ANIM
     background colour is NOT painted (neither at
     init nor on disposal); disposal fills the frame
     rectangle with transparent black.
   - ANMF flags: bit 0 = disposal (1 = dispose to
     background after display), bit 1 = blending
     (1 = overwrite the rectangle, 0 = alpha-blend).
   - alpha blending is source-over with libwebp's
     integer rounding: out_a = src_a +
     ((256 - src_a) * dst_a >> 8), colour channels
     the exact rational truncated. Against Pillow
     this is exact except semi-over-semi blends,
     which land within 1 per channel (the lossy
     tolerance yardstick; measured in the battery).
   - frame X/Y are stored halved (even offsets only);
     duration is milliseconds, with the shared GIF
     clamp: <= 10 ms plays as 100 ms.
   - ANIM loop_count 0 = forever, n = n plays;
     *loop reports the gifdec convention (0 forever,
     -1 once, n-1 extra repeats).
   - each ANMF sub-picture is a plain VP8 or VP8L
     chunk, optionally preceded by ALPH next to VP8;
     it decodes through the same paths as a still.
   The still entries decode an animated file's first
   frame composited on the canvas (the poster every
   browser shows with animation off), which is also
   the caller's over-budget fallback. */

#define WEBPDEC_E_TOOMANY 10 /* frame/pixel budget exceeded */
#define WEBPDEC_MAX_FRAMES 32

typedef struct {
    int delay_ms;  /* display time, after the clamp */
    int disposal;  /* ANMF disposal bit 0/1 */
    int blend;     /* 1 = alpha-blend, 0 = overwrite */
    int fx, fy, fw, fh; /* frame rectangle */
} webpdec_frame;

static u32 webp_canvas[WEBPDEC_MAX_W * WEBPDEC_MAX_H];
static u32 webp_framepx[WEBPDEC_MAX_W * WEBPDEC_MAX_H];

static u32 webp_blend_over(u32 src, u32 dst)
{
    int sa = (int)(src >> 24);
    int da = (int)(dst >> 24);
    int oa, oa_num, i;
    u32 out;
    if (sa == 0)
        return dst;
    if (sa == 255)
        return src;
    oa = sa + (((256 - sa) * da) >> 8);
    oa_num = sa * 255 + da * (255 - sa);
    out = (u32)oa << 24;
    for (i = 0; i < 3; i++) {
        int sh = 16 - 8 * i;
        int s = (int)((src >> sh) & 0xFF);
        int d = (int)((dst >> sh) & 0xFF);
        int c = (s * sa * 255 + d * da * (255 - sa)) /
                oa_num;
        out |= (u32)c << sh;
    }
    return out;
}

static int webp_le24(const u8 *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16);
}

struct webp_anim_scan {
    int animated;
    int canvas_w, canvas_h;
    int loop;      /* gifdec convention */
    int count;     /* ANMF count */
    int alpha_flag;
};

/* Walk the RIFF chunks collecting the animation
   structure (frame metadata for the first max_frames
   when meta is non-NULL) and, on request, the first
   ANMF payload. A still file reports animated == 0
   and no error; a broken animation structure is an
   error. The caller has already checked the RIFF
   signature when it matters. */
static int webp_anim_scan(const u8 *data, int len,
                          webpdec_frame *meta,
                          int max_frames,
                          struct webp_anim_scan *ai,
                          const u8 **first_anmf,
                          int *first_len)
{
    int pos, plays = 1, have_canvas = 0;
    ai->animated = 0;
    ai->canvas_w = ai->canvas_h = 0;
    ai->loop = -1;
    ai->count = 0;
    ai->alpha_flag = 0;
    if (first_anmf) {
        *first_anmf = 0;
        *first_len = 0;
    }
    if (len < 12)
        return WEBPDEC_OK;
    pos = 12;
    while (pos + 8 <= len) {
        const u8 *tag = data + pos;
        const u32 csize = webp_rd32(tag + 4);
        const int payload = pos + 8;
        if (csize > (u32)(len - payload)) {
            if ((tag[0] == 'V' && tag[3] == 'X') ||
                (tag[0] == 'A' && tag[1] == 'N'))
                return WEBPDEC_E_TRUNC;
            break; /* trailing garbage, still path's call */
        }
        if (tag[0] == 'V' && tag[1] == 'P' &&
            tag[2] == '8' && tag[3] == 'X') {
            if (csize < 10)
                return WEBPDEC_E_TRUNC;
            ai->alpha_flag = (data[payload] & 0x10) != 0;
            if (data[payload] & 0x02)
                ai->animated = 1;
            ai->canvas_w = webp_le24(data + payload + 4) + 1;
            ai->canvas_h = webp_le24(data + payload + 7) + 1;
            have_canvas = 1;
        } else if (tag[0] == 'A' && tag[1] == 'N' &&
                   tag[2] == 'I' && tag[3] == 'M') {
            if (csize < 6)
                return WEBPDEC_E_TRUNC;
            /* background colour at payload[0..3] is not
               painted (see the section header) */
            plays = data[payload + 4] |
                    (data[payload + 5] << 8);
            ai->animated = 1;
        } else if (tag[0] == 'A' && tag[1] == 'N' &&
                   tag[2] == 'M' && tag[3] == 'F') {
            const u8 *f = data + payload;
            ai->animated = 1;
            if (csize < 16)
                return WEBPDEC_E_TRUNC;
            if (first_anmf && ai->count == 0) {
                *first_anmf = f;
                *first_len = (int)csize;
            }
            if (meta && ai->count < max_frames) {
                webpdec_frame *m = &meta[ai->count];
                int dur = webp_le24(f + 12);
                m->fx = 2 * webp_le24(f);
                m->fy = 2 * webp_le24(f + 3);
                m->fw = webp_le24(f + 6) + 1;
                m->fh = webp_le24(f + 9) + 1;
                m->delay_ms = dur <= 10 ? 100 : dur;
                m->disposal = f[15] & 1;
                m->blend = (f[15] & 2) ? 0 : 1;
            }
            ai->count++;
        }
        pos = payload + (int)csize + (int)(csize & 1);
    }
    if (!ai->animated)
        return WEBPDEC_OK;
    if (!have_canvas)
        return WEBPDEC_E_FORMAT;
    if (ai->canvas_w > WEBPDEC_MAX_W ||
        ai->canvas_h > WEBPDEC_MAX_H)
        return WEBPDEC_E_TOOBIG;
    ai->loop = plays == 0 ? 0 : plays == 1 ? -1 : plays - 1;
    return WEBPDEC_OK;
}

/* decode one ANMF sub-picture (the chunk stream after
   the 16-byte frame header) to ARGB8888 in out[],
   expecting fw x fh */
static int webp_decode_subframe(const u8 *data, int len,
                                int fw, int fh, u32 *out,
                                webpdec_info *info)
{
    const u8 *vp8 = 0, *vp8l = 0, *alph = 0;
    int vp8_len = 0, vp8l_len = 0, alph_len = 0;
    int pos = 0, i, rc;
    while (pos + 8 <= len) {
        const u8 *tag = data + pos;
        const u32 csize = webp_rd32(tag + 4);
        const int payload = pos + 8;
        if (csize > (u32)(len - payload))
            return WEBPDEC_E_TRUNC;
        if (tag[0] == 'V' && tag[1] == 'P' &&
            tag[2] == '8' && tag[3] == ' ') {
            vp8 = data + payload;
            vp8_len = (int)csize;
        } else if (tag[0] == 'V' && tag[1] == 'P' &&
                   tag[2] == '8' && tag[3] == 'L') {
            vp8l = data + payload;
            vp8l_len = (int)csize;
        } else if (tag[0] == 'A' && tag[1] == 'L' &&
                   tag[2] == 'P' && tag[3] == 'H') {
            alph = data + payload;
            alph_len = (int)csize;
        }
        pos = payload + (int)csize + (int)(csize & 1);
    }
    if (vp8l) {
        wl_br br;
        int w = 0, h = 0;
        wl_br_init(&br, vp8l, vp8l_len);
        rc = wl_decode_image(&br, &w, &h, 1, wl_argb);
        if (rc)
            return rc;
        if (w != fw || h != fh)
            return WEBPDEC_E_FORMAT;
        info->lossless = 1;
        info->alpha_present = wl_hdr_alpha;
        for (i = 0; i < fw * fh; i++)
            out[i] = wl_argb[i];
        return WEBPDEC_OK;
    }
    if (vp8) {
        webpdec_info fi;
        fi.w = fi.h = fi.alpha = fi.filter_type = 0;
        fi.partitions = fi.lossless = fi.alpha_present = 0;
        fi.frames = 1;
        fi.animated = 0;
        fi.loop = -1;
        rc = webp_decode_frame(vp8, vp8_len, &fi);
        if (rc)
            return rc;
        if (fi.w != fw || fi.h != fh)
            return WEBPDEC_E_FORMAT;
        info->filter_type = fi.filter_type;
        info->partitions = fi.partitions;
        if (alph) {
            rc = wl_decode_alpha(alph, alph_len, fw, fh,
                                 wl_alpha);
            if (rc)
                return rc;
            info->alpha_present = 1;
        }
        webp_convert(1, (u8 *)wl_argb);
        {
            const u8 *rgb = (const u8 *)wl_argb;
            for (i = 0; i < fw * fh; i++)
                out[i] = ((u32)(alph ? wl_alpha[i] : 255)
                              << 24) |
                         ((u32)rgb[i * 3 + 0] << 16) |
                         ((u32)rgb[i * 3 + 1] << 8) |
                         (u32)rgb[i * 3 + 2];
        }
        return WEBPDEC_OK;
    }
    return WEBPDEC_E_NOIMG;
}

/* composite webp_framepx (meta rectangle) onto the
   canvas, honouring the frame's blend bit */
static void webp_anim_composite(int canvas_w,
                                const webpdec_frame *m)
{
    int x, y;
    for (y = 0; y < m->fh; y++)
        for (x = 0; x < m->fw; x++) {
            u32 s = webp_framepx[y * m->fw + x];
            u32 *d = &webp_canvas[(m->fy + y) * canvas_w +
                                  m->fx + x];
            *d = m->blend ? webp_blend_over(s, *d) : s;
        }
}


/* Result state of the last webp_decode_common call:
   wl_decoded != 0 when the picture is VP8L and its
   ARGB pixels sit in wl_argb; wl_have_alpha != 0 when
   a VP8 picture's ALPH chunk was decoded into
   wl_alpha. */
static int wl_decoded;
static int wl_have_alpha;

/* Scan the RIFF chunks, then decode the picture (VP8,
   VP8L, plus ALPH next to a VP8). Shared by all output
   entries. Animation is still rejected (residual);
   EXIF/XMP/ICCP chunks carry no pixels and are
   skipped. */
static int webp_decode_common(const u8 *data, int len,
                              webpdec_info *info)
{
    int pos, alpha_flag = 0, anim = 0;
    const u8 *vp8 = 0, *vp8l = 0, *alph = 0;
    int vp8_len = 0, vp8l_len = 0, alph_len = 0;
    info->w = 0;
    info->h = 0;
    info->alpha = 0;
    info->filter_type = 0;
    info->partitions = 0;
    info->lossless = 0;
    info->alpha_present = 0;
    info->frames = 1;
    info->animated = 0;
    info->loop = -1;
    wl_decoded = 0;
    wl_have_alpha = 0;
    if (len < 12)
        return WEBPDEC_E_TRUNC;
    if (data[0] != 'R' || data[1] != 'I' || data[2] != 'F' ||
        data[3] != 'F' || data[8] != 'W' || data[9] != 'E' ||
        data[10] != 'B' || data[11] != 'P')
        return WEBPDEC_E_SIGNATURE;
    pos = 12;
    while (pos + 8 <= len) {
        const u8 *tag = data + pos;
        const u32 csize = webp_rd32(tag + 4);
        const int payload = pos + 8;
        if (csize > (u32)(len - payload) && tag[0] != 'V')
            break; /* trailing garbage on a non-image chunk */
        if (tag[0] == 'V' && tag[1] == 'P' && tag[2] == '8' &&
            tag[3] == ' ') {
            if (csize > (u32)(len - payload))
                return WEBPDEC_E_TRUNC;
            vp8 = data + payload;
            vp8_len = (int)csize;
        } else if (tag[0] == 'V' && tag[1] == 'P' &&
                   tag[2] == '8' && tag[3] == 'L') {
            if (csize > (u32)(len - payload))
                return WEBPDEC_E_TRUNC;
            vp8l = data + payload;
            vp8l_len = (int)csize;
        } else if (tag[0] == 'V' && tag[1] == 'P' &&
                   tag[2] == '8' && tag[3] == 'X') {
            if (csize < 10 || csize > (u32)(len - payload))
                return WEBPDEC_E_TRUNC;
            alpha_flag = (data[payload] & 0x10) != 0;
            anim = (data[payload] & 0x02) != 0;
        } else if (tag[0] == 'A' && tag[1] == 'L' &&
                   tag[2] == 'P' && tag[3] == 'H') {
            if (csize <= (u32)(len - payload)) {
                alph = data + payload;
                alph_len = (int)csize;
            }
        } else if (tag[0] == 'A' && tag[1] == 'N' &&
                   tag[2] == 'M' && tag[3] == 'F') {
            anim = 1;
        }
        pos = payload + (int)csize + (int)(csize & 1);
    }
    if (anim) {
        /* ANIM-S1: the still entries show the first
           frame composited on the canvas (the poster
           shape, and the caller's over-budget
           fallback); webpdec_decode_frames plays the
           whole sequence */
        struct webp_anim_scan ai;
        webpdec_frame m;
        const u8 *anmf = 0;
        int anmf_len = 0, rc, i;
        rc = webp_anim_scan(data, len, &m, 1, &ai,
                            &anmf, &anmf_len);
        if (rc)
            return rc;
        if (ai.count == 0 || !anmf)
            return WEBPDEC_E_NOIMG;
        if (m.fx + m.fw > ai.canvas_w ||
            m.fy + m.fh > ai.canvas_h)
            return WEBPDEC_E_FORMAT;
        for (i = 0; i < ai.canvas_w * ai.canvas_h; i++)
            webp_canvas[i] = 0;
        rc = webp_decode_subframe(anmf + 16,
                                  anmf_len - 16,
                                  m.fw, m.fh,
                                  webp_framepx, info);
        if (rc)
            return rc;
        webp_anim_composite(ai.canvas_w, &m);
        for (i = 0; i < ai.canvas_w * ai.canvas_h; i++)
            wl_argb[i] = webp_canvas[i];
        info->w = ai.canvas_w;
        info->h = ai.canvas_h;
        info->alpha = alpha_flag;
        info->frames = ai.count;
        info->animated = 1;
        info->loop = ai.loop;
        wl_decoded = 1;
        return WEBPDEC_OK;
    }
    if (vp8l) {
        wl_br br;
        int rc, w = 0, h = 0;
        wl_br_init(&br, vp8l, vp8l_len);
        rc = wl_decode_image(&br, &w, &h, 1, wl_argb);
        if (rc)
            return rc;
        info->w = w;
        info->h = h;
        info->lossless = 1;
        info->alpha = alpha_flag || wl_hdr_alpha;
        info->alpha_present = info->alpha;
        wl_decoded = 1;
        return WEBPDEC_OK;
    }
    if (vp8) {
        int rc = webp_decode_frame(vp8, vp8_len, info);
        info->alpha = alpha_flag;
        if (rc)
            return rc;
        if (alph) {
            rc = wl_decode_alpha(alph, alph_len, info->w,
                                 info->h, wl_alpha);
            if (rc)
                return rc;
            wl_have_alpha = 1;
            info->alpha_present = 1;
        }
        return WEBPDEC_OK;
    }
    return WEBPDEC_E_NOIMG;
}

/* RGB565 out. Alpha-bearing pictures are composited
   over white (the format's historical opaque entries
   keep their behaviour for plain VP8). */
static int webpdec_decode(const u8 *data, int len, u16 *out,
                          int cap_px, webpdec_info *info)
{
    int rc = webp_decode_common(data, len, info);
    if (rc != WEBPDEC_OK)
        return rc;
    if (info->w * info->h > cap_px)
        return WEBPDEC_E_CAP;
    if (wl_decoded) {
        wl_composite565(wl_argb, info->w * info->h, out,
                        255, 255, 255);
        return WEBPDEC_OK;
    }
    webp_convert(0, (u8 *)out);
    return WEBPDEC_OK;
}

/* RGB888 twin for the host-side reference comparison.
   For VP8L the RGB channels are verbatim (alpha is a
   separate plane; see webpdec_decode_rgba8888). */
static int webpdec_decode_rgb888(const u8 *data, int len,
                                 u8 *out, int cap_px,
                                 webpdec_info *info)
{
    int rc = webp_decode_common(data, len, info);
    if (rc != WEBPDEC_OK)
        return rc;
    if (info->w * info->h > cap_px)
        return WEBPDEC_E_CAP;
    if (wl_decoded) {
        int i, n = info->w * info->h;
        for (i = 0; i < n; i++) {
            out[i * 3 + 0] = (u8)(wl_argb[i] >> 16);
            out[i * 3 + 1] = (u8)(wl_argb[i] >> 8);
            out[i * 3 + 2] = (u8)(wl_argb[i]);
        }
        return WEBPDEC_OK;
    }
    webp_convert(1, out);
    return WEBPDEC_OK;
}

/* RGBA8888 out: verbatim channels for VP8L; for VP8 the
   converted RGB plus the ALPH plane (255 when the file
   has no ALPH chunk). */
static int webpdec_decode_rgba8888(const u8 *data, int len,
                                   u8 *out, int cap_px,
                                   webpdec_info *info)
{
    int rc = webp_decode_common(data, len, info);
    int i, n;
    if (rc != WEBPDEC_OK)
        return rc;
    if (info->w * info->h > cap_px)
        return WEBPDEC_E_CAP;
    n = info->w * info->h;
    if (wl_decoded) {
        for (i = 0; i < n; i++) {
            out[i * 4 + 0] = (u8)(wl_argb[i] >> 16);
            out[i * 4 + 1] = (u8)(wl_argb[i] >> 8);
            out[i * 4 + 2] = (u8)(wl_argb[i]);
            out[i * 4 + 3] = (u8)(wl_argb[i] >> 24);
        }
        return WEBPDEC_OK;
    }
    webp_convert(1, (u8 *)wl_argb);
    {
        const u8 *rgb = (const u8 *)wl_argb;
        for (i = 0; i < n; i++) {
            out[i * 4 + 0] = rgb[i * 3 + 0];
            out[i * 4 + 1] = rgb[i * 3 + 1];
            out[i * 4 + 2] = rgb[i * 3 + 2];
            out[i * 4 + 3] = wl_have_alpha ? wl_alpha[i]
                                           : (u8)255;
        }
    }
    return WEBPDEC_OK;
}

/* RGB565 out, alpha composited over the caller's
   background colour (the browser page / gallery
   backdrop), so transparent pixels show the surface
   they are displayed on. Plain opaque pictures decode
   exactly as webpdec_decode. */
static int webpdec_decode_bg(const u8 *data, int len,
                             u16 *out, int cap_px,
                             webpdec_info *info,
                             int bg_r, int bg_g, int bg_b)
{
    int rc = webp_decode_common(data, len, info);
    int i, n;
    if (rc != WEBPDEC_OK)
        return rc;
    if (info->w * info->h > cap_px)
        return WEBPDEC_E_CAP;
    n = info->w * info->h;
    if (wl_decoded) {
        wl_composite565(wl_argb, n, out, bg_r, bg_g, bg_b);
        return WEBPDEC_OK;
    }
    if (wl_have_alpha) {
        u8 *rgb = (u8 *)wl_argb;
        webp_convert(1, rgb);
        for (i = 0; i < n; i++)
            out[i] = wl_blend565(rgb[i * 3 + 0],
                                 rgb[i * 3 + 1],
                                 rgb[i * 3 + 2],
                                 wl_alpha[i],
                                 bg_r, bg_g, bg_b);
        return WEBPDEC_OK;
    }
    webp_convert(0, (u8 *)out);
    return WEBPDEC_OK;
}

/* shared core for the animated entries: rgba != 0
   writes ARGB8888 frames to out_rgba, else RGB565
   frames composited over (bg_r,bg_g,bg_b) to out565.
   A still file returns OK with *nframes == 1 and
   info->animated == 0 without decoding (the caller
   still-decodes); an animated file always has its
   frames decoded, even a single one. */
static int webpdec_decode_frames_core(
    const u8 *data, int len, u16 *out565, u32 *out_rgba,
    int cap_px, webpdec_frame *meta, int max_frames,
    webpdec_info *info, int *nframes, int *loop,
    int bg_r, int bg_g, int bg_b)
{
    struct webp_anim_scan ai;
    int rc, pos, i, done = 0;
    int prev_disp = 0, prev_fx = 0, prev_fy = 0;
    int prev_fw = 0, prev_fh = 0;
    *nframes = 0;
    *loop = -1;
    info->w = info->h = info->alpha = 0;
    info->filter_type = info->partitions = 0;
    info->lossless = info->alpha_present = 0;
    info->frames = 0;
    info->animated = 0;
    info->loop = -1;
    if (len < 12)
        return WEBPDEC_E_TRUNC;
    if (data[0] != 'R' || data[1] != 'I' ||
        data[2] != 'F' || data[3] != 'F' ||
        data[8] != 'W' || data[9] != 'E' ||
        data[10] != 'B' || data[11] != 'P')
        return WEBPDEC_E_SIGNATURE;
    rc = webp_anim_scan(data, len, meta, max_frames, &ai,
                        0, 0);
    info->alpha = ai.alpha_flag;
    info->animated = ai.animated;
    info->loop = ai.loop;
    info->frames = ai.animated ? ai.count : 1;
    if (ai.animated) {
        info->w = ai.canvas_w;
        info->h = ai.canvas_h;
    }
    if (rc)
        return rc;
    *loop = ai.loop;
    if (!ai.animated) {
        *nframes = 1;
        return WEBPDEC_OK;
    }
    if (ai.count == 0)
        return WEBPDEC_E_NOIMG;
    *nframes = ai.count;
    if (ai.count > max_frames ||
        (long)ai.count * ai.canvas_w * ai.canvas_h >
            (long)cap_px)
        return WEBPDEC_E_TOOMANY;
    for (i = 0; i < ai.canvas_w * ai.canvas_h; i++)
        webp_canvas[i] = 0;
    pos = 12;
    while (pos + 8 <= len && done < ai.count) {
        const u8 *tag = data + pos;
        const u32 csize = webp_rd32(tag + 4);
        const int payload = pos + 8;
        if (csize > (u32)(len - payload))
            break;
        if (tag[0] == 'A' && tag[1] == 'N' &&
            tag[2] == 'M' && tag[3] == 'F') {
            webpdec_frame *m = &meta[done];
            int x, y;
            if (m->fx + m->fw > ai.canvas_w ||
                m->fy + m->fh > ai.canvas_h) {
                if (done == 0)
                    return WEBPDEC_E_FORMAT;
                break;
            }
            if (done > 0 && prev_disp) {
                for (y = prev_fy; y < prev_fy + prev_fh; y++)
                    for (x = prev_fx; x < prev_fx + prev_fw;
                         x++)
                        webp_canvas[y * ai.canvas_w + x] = 0;
            }
            rc = webp_decode_subframe(
                data + payload + 16, (int)csize - 16,
                m->fw, m->fh, webp_framepx, info);
            if (rc) {
                if (done == 0)
                    return rc;
                break; /* truncated sequence */
            }
            webp_anim_composite(ai.canvas_w, m);
            if (out_rgba) {
                for (i = 0; i < ai.canvas_w * ai.canvas_h;
                     i++)
                    out_rgba[done * ai.canvas_w *
                                 ai.canvas_h + i] =
                        webp_canvas[i];
            } else {
                for (i = 0; i < ai.canvas_w * ai.canvas_h;
                     i++) {
                    u32 px = webp_canvas[i];
                    out565[done * ai.canvas_w *
                               ai.canvas_h + i] =
                        wl_blend565(
                            (int)((px >> 16) & 0xFF),
                            (int)((px >> 8) & 0xFF),
                            (int)(px & 0xFF),
                            (int)(px >> 24),
                            bg_r, bg_g, bg_b);
                }
            }
            prev_disp = m->disposal;
            prev_fx = m->fx;
            prev_fy = m->fy;
            prev_fw = m->fw;
            prev_fh = m->fh;
            done++;
        }
        pos = payload + (int)csize + (int)(csize & 1);
    }
    if (done == 0)
        return WEBPDEC_E_NOIMG;
    *nframes = done;
    info->frames = done;
    info->w = ai.canvas_w;
    info->h = ai.canvas_h;
    return WEBPDEC_OK;
}

static int webpdec_decode_frames_bg(
    const u8 *data, int len, u16 *out, int cap_px,
    webpdec_frame *meta, int max_frames,
    webpdec_info *info, int *nframes, int *loop,
    int bg_r, int bg_g, int bg_b)
{
    return webpdec_decode_frames_core(
        data, len, out, 0, cap_px, meta, max_frames,
        info, nframes, loop, bg_r, bg_g, bg_b);
}

/* ARGB8888 twin for the host-side reference comparison */
static int webpdec_decode_frames_rgba(
    const u8 *data, int len, u32 *out, int cap_px,
    webpdec_frame *meta, int max_frames,
    webpdec_info *info, int *nframes, int *loop)
{
    return webpdec_decode_frames_core(
        data, len, 0, out, cap_px, meta, max_frames,
        info, nframes, loop, 0, 0, 0);
}
