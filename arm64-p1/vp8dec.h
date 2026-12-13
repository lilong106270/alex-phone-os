/* vp8dec.h - VP8 video decoder (RFC 6386), VIDEO-S1.
 *
 * Full interframe decoding on top of the key-frame
 * machinery proven in webpdec.h (WEBP-S1): the boolean
 * arithmetic decoder, coefficient tables, intra
 * predictors, inverse transforms, loop filter and fancy
 * chroma upsampling are adapted from that file (same
 * arithmetic, renamed with a v8_ prefix so both headers
 * can be included in one translation unit).  Everything
 * interframe-specific is new here: LAST/GOLDEN/ALTREF
 * reference buffers with refresh/copy flags and sign
 * bias, NEARESTMV/NEARMV/ZEROMV/NEWMV/SPLITMV mode and
 * motion-vector decoding (nearest/near census, mode
 * contexts, split partitions, sub-MV reference tree),
 * coefficient/mode/MV probability updates with
 * refresh_entropy_probs persistence, segmentation
 * (feature data + map persistence), loop-filter ref/mode
 * deltas, 1/2/4/8 token partitions, invisible
 * (show_frame=0, e.g. altref) frames, and sub-pixel
 * motion compensation (version 0 six-tap bicubic,
 * versions 1/2 bilinear, version 3 full-pel; chroma MV
 * by the RFC averaging rule).  Syntax follows RFC 6386
 * sections 9/11/13/15/16/17/18 and its reference-code
 * attachment where the narrative is ambiguous.
 *
 * Integer-only, no malloc, no libc: all state lives in
 * struct vp8dec (reference frames included), which the
 * caller allocates statically.  Include exactly once;
 * no typedefs are required from the includer.
 *
 * Error discipline: any negative return leaves the
 * decoder needing a key frame (have_ref cleared), so a
 * corrupt frame can never poison later interframes
 * silently; vp8dec_reset does the same on demand.
 * Dimensions over VP8DEC_MAXW x VP8DEC_MAXH are -4.
 * The display scale bits in a key frame are ignored
 * (output is the coded size), as in webpdec.h. */

#ifndef VP8DEC_H
#define VP8DEC_H

#define VP8DEC_MAXW 640
#define VP8DEC_MAXH 480

typedef unsigned char v8_u8;
typedef unsigned short v8_u16;
typedef unsigned int v8_u32;
typedef unsigned long long v8_u64;
typedef short v8_i16;

#define V8_MAX_MBW (VP8DEC_MAXW / 16)
#define V8_MAX_MBH (VP8DEC_MAXH / 16)
#define V8_BPS 32 /* reconstruction scratch stride */

/* macroblock modes: 0..4 intra (DC,V,H,TM,B_PRED),
   5..9 inter (NEAREST,NEAR,ZERO,NEW,SPLIT) */
#define V8M_B_PRED 4
#define V8M_NEAREST 5
#define V8M_NEAR 6
#define V8M_ZERO 7
#define V8M_NEW 8
#define V8M_SPLIT 9
/* reference frames */
#define V8R_INTRA 0
#define V8R_LAST 1
#define V8R_GOLD 2
#define V8R_ALT 3

/* ---------------- boolean decoder ----------------
   Same coder as webpdec.h: 64-bit value window, range
   in [128,255] after normalization,
   split = 1 + ((range-1) * prob >> 8); prob is the
   probability (x/256) that the decoded bit is 0. */
typedef struct {
    const v8_u8 *next;
    const v8_u8 *end;
    v8_u64 value;
    int count;
    v8_u32 range;
    int eof;
} v8_bd;

static void v8_bd_fill(v8_bd *b)
{
    if (b->next >= b->end) {
        b->eof = 1;
        b->count += 0x40000000;
        return;
    }
    while (b->count <= 48 && b->next < b->end) {
        int shift = 48 - b->count;
        b->value |= (v8_u64)(*b->next++) << shift;
        b->count += 8;
    }
    /* no sentinel count here: if the window is drained
       (count < 0) and no bytes remain, the next fill
       call sets eof -- that is how truncated frames
       are caught.  A well-formed partition is flushed
       by the encoder, so its last symbols decode from
       bytes still in the window. */
}

static void v8_bd_init(v8_bd *b, const v8_u8 *p, int len)
{
    b->next = p;
    b->end = p + len;
    b->value = 0;
    b->count = -8;
    b->range = 255;
    b->eof = 0;
    v8_bd_fill(b);
}

static int v8_bd_bit(v8_bd *b, int prob)
{
    v8_u32 split, range;
    int bit = 0, shift = 0;
    if (b->count < 0)
        v8_bd_fill(b);
    split = 1 + (((b->range - 1) * (v8_u32)prob) >> 8);
    range = split;
    if (b->value >= ((v8_u64)split << 56)) {
        range = b->range - split;
        b->value -= (v8_u64)split << 56;
        bit = 1;
    }
    while ((range << shift) < 128)
        shift++;
    b->range = range << shift;
    b->value <<= shift;
    b->count -= shift;
    return bit;
}

static int v8_bd_value(v8_bd *b, int bits)
{
    int v = 0;
    while (bits-- > 0)
        v = (v << 1) | v8_bd_bit(b, 128);
    return v;
}

static int v8_bd_signed(v8_bd *b, int bits)
{
    int v = v8_bd_value(b, bits);
    return v8_bd_bit(b, 128) ? -v : v;
}

/* ---------------- small helpers ---------------- */
static int v8_clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}
static int v8_sclip1(int v)
{
    return v < -128 ? -128 : v > 127 ? 127 : v;
}
static int v8_sclip2(int v)
{
    return v < -16 ? -16 : v > 15 ? 15 : v;
}
static int v8_abs(int v)
{
    return v < 0 ? -v : v;
}
static void v8_memset(v8_u8 *p, int v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        p[i] = (v8_u8)v;
}
static void v8_memcpy(v8_u8 *d, const v8_u8 *s, int n)
{
    int i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* ---------------- constant tables ----------------
   Coefficient/kf-bmode/quant tables mechanically copied
   from webpdec.h (which extracted them from libwebp
   1.4.0 and cross-checked against libvpx); the rest are
   the RFC 6386 section 16/17/18 tables. */
static const v8_u8 v8_coef_probs0[1056] = {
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
static const v8_u8 v8_coef_update_probs[1056] = {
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
static const v8_u8 v8_kf_bmode_prob[900] = {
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
static const v8_u8 v8_dc_table[128] = {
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
static const v8_u16 v8_ac_table[128] = {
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

/* interframe intra-mode defaults (RFC 16.1) */
static const v8_u8 v8_ymode_prob0[4] = { 112, 86, 140, 37 };
static const v8_u8 v8_uv_prob0[3] = { 162, 101, 204 };
static const v8_u8 v8_bmode_prob[9] = {
    120, 90, 79, 133, 87, 85, 80, 111, 151
};
/* mv_ref mode contexts (RFC 16.3): indexed [cnt][node] */
static const v8_u8 v8_mode_contexts[6][4] = {
    { 7, 1, 1, 143 },
    { 14, 18, 14, 107 },
    { 135, 64, 57, 68 },
    { 60, 56, 128, 65 },
    { 159, 134, 128, 34 },
    { 234, 188, 128, 28 }
};
/* split partition tree probs (RFC 16.4) */
static const v8_u8 v8_split_probs[3] = { 110, 111, 150 };
/* sub-MV reference tree probs by context (RFC 16.4):
   NORMAL, LEFT_ZED, ABOVE_ZED, LEFT_ABOVE_SAME,
   LEFT_ABOVE_ZED */
static const v8_u8 v8_sub_mv_ref_prob[5][3] = {
    { 147, 136, 18 },
    { 106, 145, 1 },
    { 179, 121, 1 },
    { 223, 1, 34 },
    { 208, 1, 1 }
};
/* MV component contexts (RFC 17.2): row, then column;
   [is_short, sign, short tree x7, long bits x10] */
static const v8_u8 v8_mv_prob0[2][19] = {
    { 162, 128, 225, 146, 172, 147, 214, 39, 156,
      128, 129, 132, 75, 145, 178, 206, 239, 254, 254 },
    { 164, 128, 204, 170, 119, 235, 140, 230, 228,
      128, 130, 130, 74, 148, 180, 203, 236, 254, 254 }
};
static const v8_u8 v8_mv_update_probs[2][19] = {
    { 237, 246, 253, 253, 254, 254, 254, 254, 254,
      254, 254, 254, 254, 254, 250, 250, 252, 254, 254 },
    { 231, 243, 245, 253, 254, 254, 254, 254, 254,
      254, 254, 254, 254, 254, 251, 251, 254, 254, 254 }
};
/* sub-pixel interpolation filters (RFC 18.3), indexed
   by eighth-pel displacement; taps sum to 128 */
static const v8_i16 v8_filters[8][6] = {
    { 0, 0, 128, 0, 0, 0 },
    { 0, -6, 123, 12, -1, 0 },
    { 2, -11, 108, 36, -8, 1 },
    { 0, -9, 93, 50, -6, 0 },
    { 3, -16, 77, 77, -16, 3 },
    { 0, -6, 50, 93, -9, 0 },
    { 1, -8, 36, 108, -11, 2 },
    { 0, -1, 12, 123, -6, 0 }
};
static const v8_i16 v8_bilinear[8][6] = {
    { 0, 0, 128, 0, 0, 0 },
    { 0, 0, 112, 16, 0, 0 },
    { 0, 0, 96, 32, 0, 0 },
    { 0, 0, 80, 48, 0, 0 },
    { 0, 0, 64, 64, 0, 0 },
    { 0, 0, 48, 80, 0, 0 },
    { 0, 0, 32, 96, 0, 0 },
    { 0, 0, 16, 112, 0, 0 }
};

/* ---------------- decoder state ---------------- */
struct v8_frame {
    v8_u8 y[VP8DEC_MAXW * VP8DEC_MAXH];
    v8_u8 u[(VP8DEC_MAXW / 2) * (VP8DEC_MAXH / 2)];
    v8_u8 v[(VP8DEC_MAXW / 2) * (VP8DEC_MAXH / 2)];
};

/* per-macroblock record for the frame being decoded.
   mv_row/mv_col are per-4x4-subblock motion vectors in
   eighth-pel units (the coded quarter-pel value doubled,
   as in the reference); for non-split inter MBs all 16
   are equal, for intra MBs all zero, and mv[15] is the
   MB-level vector neighbours see (SPLITMV included). */
struct v8_mb {
    v8_i16 mv_row[16];
    v8_i16 mv_col[16];
    v8_u8 bmodes[16];
    v8_u8 segment, ref, mode, skip, is4, uvmode, eob, pad;
};

struct vp8dec {
    struct v8_frame cur, last, gold, alt;
    struct v8_mb mb[V8_MAX_MBW * V8_MAX_MBH];
    v8_u8 segmap[V8_MAX_MBW * V8_MAX_MBH];
    /* reconstruction scratch (origin at (0,0), rows
       -1..15 luma / -1..7 chroma, cols -4..19) */
    v8_u8 scr_y[17 * V8_BPS];
    v8_u8 scr_u[9 * V8_BPS];
    v8_u8 scr_v[9 * V8_BPS];
    v8_u8 top_y[V8_MAX_MBW][16];
    v8_u8 top_u[V8_MAX_MBW][8];
    v8_u8 top_v[V8_MAX_MBW][8];
    /* non-zero coefficient contexts */
    v8_u8 tnz_y[V8_MAX_MBW][4];
    v8_u8 tnz_u[V8_MAX_MBW][2];
    v8_u8 tnz_v[V8_MAX_MBW][2];
    v8_u8 tnz_dc[V8_MAX_MBW];
    v8_u8 lnz_y[4], lnz_u[2], lnz_v[2], lnz_dc;
    /* intra subblock-mode contexts (key frames) */
    v8_u8 top_modes[V8_MAX_MBW][4];
    v8_u8 left_modes[4];
    v8_i16 coeffs[384];
    /* persistent entropy probabilities + snapshot for
       refresh_entropy_probs=0 rollback */
    v8_u8 coef_prob[1056];
    v8_u8 coef_prob_saved[1056];
    v8_u8 ymode_prob[4], uv_prob[3], mv_prob[2][19];
    v8_u8 ymode_prob_saved[4], uv_prob_saved[3];
    v8_u8 mv_prob_saved[2][19];
    int prob_intra, prob_last, prob_gf;
    int prob_intra_saved, prob_last_saved, prob_gf_saved;
    /* persistent segmentation / loop-filter deltas */
    int seg_q[4], seg_f[4], seg_abs;
    int ref_lf[4], mode_lf[4];
    /* stream state */
    int w, h, mbw, mbh, yw, uw, have_ref;
    /* per-frame header state */
    int key, show, version;
    int use_segment, update_map;
    v8_u8 seg_probs[3];
    int f_simple, f_level, f_sharp, use_lf_delta;
    int use_skip, skip_p;
    int q_y1[4][2], q_y2[4][2], q_uv[4][2];
    int sign_bias[4]; /* by ref frame; [0]=[1]=0 */
    v8_u32 cur_nz_y, cur_nz_uv;
    /* coverage statistics (host test / diagnostics;
       the guest may ignore them) */
    int st_frames, st_key, st_inter, st_invisible;
    int st_mb_intra, st_mb_inter, st_mb_split;
    int st_mb_bpred, st_mb_skip;
    int st_ref[4];
    int st_seg_frames, st_lf_delta_frames, st_max_parts;
};

static void v8_reset_probs(struct vp8dec *d)
{
    int i, j;
    for (i = 0; i < 1056; i++)
        d->coef_prob[i] = v8_coef_probs0[i];
    for (i = 0; i < 4; i++)
        d->ymode_prob[i] = v8_ymode_prob0[i];
    for (i = 0; i < 3; i++)
        d->uv_prob[i] = v8_uv_prob0[i];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 19; j++)
            d->mv_prob[i][j] = v8_mv_prob0[i][j];
    d->prob_intra = 63;
    d->prob_last = 128;
    d->prob_gf = 128;
}

static void v8_save_probs(struct vp8dec *d)
{
    int i, j;
    for (i = 0; i < 1056; i++)
        d->coef_prob_saved[i] = d->coef_prob[i];
    for (i = 0; i < 4; i++)
        d->ymode_prob_saved[i] = d->ymode_prob[i];
    for (i = 0; i < 3; i++)
        d->uv_prob_saved[i] = d->uv_prob[i];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 19; j++)
            d->mv_prob_saved[i][j] = d->mv_prob[i][j];
    d->prob_intra_saved = d->prob_intra;
    d->prob_last_saved = d->prob_last;
    d->prob_gf_saved = d->prob_gf;
}

static void v8_restore_probs(struct vp8dec *d)
{
    int i, j;
    for (i = 0; i < 1056; i++)
        d->coef_prob[i] = d->coef_prob_saved[i];
    for (i = 0; i < 4; i++)
        d->ymode_prob[i] = d->ymode_prob_saved[i];
    for (i = 0; i < 3; i++)
        d->uv_prob[i] = d->uv_prob_saved[i];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 19; j++)
            d->mv_prob[i][j] = d->mv_prob_saved[i][j];
    d->prob_intra = d->prob_intra_saved;
    d->prob_last = d->prob_last_saved;
    d->prob_gf = d->prob_gf_saved;
}

void vp8dec_reset(struct vp8dec *d)
{
    int i;
    d->have_ref = 0;
    d->w = d->h = d->mbw = d->mbh = d->yw = d->uw = 0;
    for (i = 0; i < 4; i++) {
        d->seg_q[i] = 0;
        d->seg_f[i] = 0;
        d->ref_lf[i] = 0;
        d->mode_lf[i] = 0;
        d->sign_bias[i] = 0;
    }
    d->seg_abs = 0;
    for (i = 0; i < V8_MAX_MBW * V8_MAX_MBH; i++)
        d->segmap[i] = 0;
    v8_reset_probs(d);
}

void vp8dec_init(struct vp8dec *d)
{
    int i;
    d->st_frames = d->st_key = d->st_inter = 0;
    d->st_invisible = 0;
    d->st_mb_intra = d->st_mb_inter = d->st_mb_split = 0;
    d->st_mb_bpred = d->st_mb_skip = 0;
    for (i = 0; i < 4; i++)
        d->st_ref[i] = 0;
    d->st_seg_frames = d->st_lf_delta_frames = 0;
    d->st_max_parts = 0;
    vp8dec_reset(d);
}

/* ---------------- frame header pieces ---------------- */
static int v8_clip_q(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

/* segmentation header (RFC 9.3); feature data persists
   across frames unless updated here */
static void v8_parse_segment_header(struct vp8dec *d, v8_bd *br)
{
    int s;
    d->use_segment = v8_bd_bit(br, 128);
    d->update_map = 0;
    if (d->use_segment) {
        d->update_map = v8_bd_bit(br, 128);
        if (v8_bd_bit(br, 128)) { /* update feature data */
            d->seg_abs = v8_bd_bit(br, 128);
            for (s = 0; s < 4; s++)
                d->seg_q[s] = v8_bd_bit(br, 128) ?
                    v8_bd_signed(br, 7) : 0;
            for (s = 0; s < 4; s++)
                d->seg_f[s] = v8_bd_bit(br, 128) ?
                    v8_bd_signed(br, 6) : 0;
        }
        if (d->update_map) {
            for (s = 0; s < 3; s++)
                d->seg_probs[s] = v8_bd_bit(br, 128) ?
                    (v8_u8)v8_bd_value(br, 8) : 255;
        }
    }
}

/* filter header (RFC 9.4); deltas persist unless
   updated here */
static void v8_parse_filter_header(struct vp8dec *d, v8_bd *br)
{
    int i;
    d->f_simple = v8_bd_bit(br, 128);
    d->f_level = v8_bd_value(br, 6);
    d->f_sharp = v8_bd_value(br, 3);
    d->use_lf_delta = v8_bd_bit(br, 128);
    if (d->use_lf_delta && v8_bd_bit(br, 128)) {
        for (i = 0; i < 4; i++)
            if (v8_bd_bit(br, 128))
                d->ref_lf[i] = v8_bd_signed(br, 6);
        for (i = 0; i < 4; i++)
            if (v8_bd_bit(br, 128))
                d->mode_lf[i] = v8_bd_signed(br, 6);
    }
}

/* quantizers (RFC 9.6), per segment */
static void v8_parse_quant(struct vp8dec *d, v8_bd *br)
{
    const int base_q0 = v8_bd_value(br, 7);
    const int dq_y1_dc = v8_bd_bit(br, 128) ?
        v8_bd_signed(br, 4) : 0;
    const int dq_y2_dc = v8_bd_bit(br, 128) ?
        v8_bd_signed(br, 4) : 0;
    const int dq_y2_ac = v8_bd_bit(br, 128) ?
        v8_bd_signed(br, 4) : 0;
    const int dq_uv_dc = v8_bd_bit(br, 128) ?
        v8_bd_signed(br, 4) : 0;
    const int dq_uv_ac = v8_bd_bit(br, 128) ?
        v8_bd_signed(br, 4) : 0;
    int i;
    for (i = 0; i < 4; i++) {
        int q;
        if (d->use_segment) {
            q = d->seg_q[i];
            if (!d->seg_abs)
                q += base_q0;
        } else {
            if (i > 0) {
                d->q_y1[i][0] = d->q_y1[0][0];
                d->q_y1[i][1] = d->q_y1[0][1];
                d->q_y2[i][0] = d->q_y2[0][0];
                d->q_y2[i][1] = d->q_y2[0][1];
                d->q_uv[i][0] = d->q_uv[0][0];
                d->q_uv[i][1] = d->q_uv[0][1];
                continue;
            }
            q = base_q0;
        }
        d->q_y1[i][0] = v8_dc_table[v8_clip_q(q + dq_y1_dc, 127)];
        d->q_y1[i][1] = v8_ac_table[v8_clip_q(q, 127)];
        d->q_y2[i][0] = v8_dc_table[v8_clip_q(q + dq_y2_dc, 127)] * 2;
        d->q_y2[i][1] = (v8_ac_table[v8_clip_q(q + dq_y2_ac, 127)]
                         * 101581) >> 16;
        if (d->q_y2[i][1] < 8)
            d->q_y2[i][1] = 8;
        d->q_uv[i][0] = v8_dc_table[v8_clip_q(q + dq_uv_dc, 117)];
        d->q_uv[i][1] = v8_ac_table[v8_clip_q(q + dq_uv_ac, 127)];
    }
}

/* coefficient probability updates (RFC 9.9/13.4):
   entries not updated keep their previous value (the
   defaults were restored at the key frame) */
static void v8_parse_coef_probs(struct vp8dec *d, v8_bd *br)
{
    int i;
    for (i = 0; i < 1056; i++) {
        if (v8_bd_bit(br, v8_coef_update_probs[i]))
            d->coef_prob[i] = (v8_u8)v8_bd_value(br, 8);
    }
}

/* ---------------- coefficient decoding ----------------
   Adapted from webpdec.h (RFC 13). */
static const v8_u8 v8_kbands[17] = {
    0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0
};
static const v8_u8 v8_zigzag[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const v8_u8 v8_cat3[4] = { 173, 148, 140, 0 };
static const v8_u8 v8_cat4[5] = { 176, 155, 140, 135, 0 };
static const v8_u8 v8_cat5[6] = { 180, 157, 141, 134, 130, 0 };
static const v8_u8 v8_cat6[12] = {
    254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0
};

static int v8_get_large_value(v8_bd *br, const v8_u8 *p)
{
    int v;
    if (!v8_bd_bit(br, p[3])) {
        if (!v8_bd_bit(br, p[4])) {
            v = 2;
        } else {
            v = 3 + v8_bd_bit(br, p[5]);
        }
    } else {
        if (!v8_bd_bit(br, p[6])) {
            if (!v8_bd_bit(br, p[7])) {
                v = 5 + v8_bd_bit(br, 159);
            } else {
                v = 7 + 2 * v8_bd_bit(br, 165);
                v += v8_bd_bit(br, 145);
            }
        } else {
            const v8_u8 *tab;
            const int bit1 = v8_bd_bit(br, p[8]);
            const int bit0 = v8_bd_bit(br, p[9 + bit1]);
            const int cat = 2 * bit1 + bit0;
            v = 0;
            for (tab = cat == 0 ? v8_cat3 : cat == 1 ?
                        v8_cat4 : cat == 2 ? v8_cat5 :
                        v8_cat6; *tab; ++tab)
                v += v + v8_bd_bit(br, *tab);
            v += 3 + (8 << cat);
        }
    }
    return v;
}

/* one 4x4 block; type 0 luma AC, 1 Y2 DC, 2 chroma,
   3 luma 4x4/split.  Returns last-nonzero position+1. */
static int v8_get_coeffs(struct vp8dec *d, v8_bd *br, int type,
                         int ctx, const int dq[2], int n,
                         v8_i16 *out)
{
    const v8_u8 *p =
        &d->coef_prob[((type * 8 + v8_kbands[n]) * 3 + ctx) * 11];
    for (; n < 16; ++n) {
        if (!v8_bd_bit(br, p[0]))
            return n;
        while (!v8_bd_bit(br, p[1])) {
            p = &d->coef_prob[((type * 8 + v8_kbands[++n])
                               * 3 + 0) * 11];
            if (n == 16)
                return 16;
        }
        {
            int v, nextctx;
            if (!v8_bd_bit(br, p[2])) {
                v = 1;
                nextctx = 1;
            } else {
                v = v8_get_large_value(br, p);
                nextctx = 2;
            }
            if (v8_bd_bit(br, 128))
                v = -v;
            out[v8_zigzag[n]] = (v8_i16)(v * dq[n > 0]);
            p = &d->coef_prob[((type * 8 + v8_kbands[n + 1])
                               * 3 + nextctx) * 11];
        }
    }
    return 16;
}

static void v8_transform_wht(const v8_i16 *in, v8_i16 *out)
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
        out[0] = (v8_i16)((a0 + a1) >> 3);
        out[16] = (v8_i16)((a3 + a2) >> 3);
        out[32] = (v8_i16)((a0 - a1) >> 3);
        out[48] = (v8_i16)((a3 - a2) >> 3);
        out += 64;
    }
}

static int v8_nz_code(int nz, int dc_nz)
{
    return nz > 3 ? 3 : nz > 1 ? 2 : dc_nz;
}

/* Parse one MB's residuals into d->coeffs (16 luma,
   4 U, 4 V blocks).  Returns 1 if all zero. */
static int v8_parse_residuals(struct vp8dec *d, v8_bd *br,
                              int mb_x, const struct v8_mb *mb)
{
    const int seg = mb->segment;
    const int is4 = mb->is4;
    const int *y1 = d->q_y1[seg], *y2 = d->q_y2[seg],
              *uv = d->q_uv[seg];
    v8_i16 *coeffs = d->coeffs;
    v8_i16 *dst = coeffs;
    v8_u32 non_zero_y = 0, non_zero_uv = 0;
    int first, x, y, i;
    for (i = 0; i < 384; i++)
        coeffs[i] = 0;
    if (!is4) {
        v8_i16 dc[16];
        int ctx, nz;
        for (i = 0; i < 16; i++)
            dc[i] = 0;
        ctx = d->tnz_dc[mb_x] + d->lnz_dc;
        nz = v8_get_coeffs(d, br, 1, ctx, y2, 0, dc);
        d->tnz_dc[mb_x] = d->lnz_dc = (v8_u8)(nz > 0);
        if (nz > 1) {
            v8_transform_wht(dc, coeffs);
        } else {
            const int dc0 = (dc[0] + 3) >> 3;
            for (i = 0; i < 16 * 16; i += 16)
                coeffs[i] = (v8_i16)dc0;
        }
        first = 1;
    } else {
        first = 0;
    }
    {
        v8_u8 topf[4], botf[4];
        const int type = is4 ? 3 : 0;
        for (x = 0; x < 4; x++)
            topf[x] = d->tnz_y[mb_x][x];
        for (y = 0; y < 4; y++) {
            v8_u32 code = 0;
            int l = d->lnz_y[y];
            for (x = 0; x < 4; x++) {
                const int ctx = l + topf[x];
                const int nz = v8_get_coeffs(d, br, type, ctx,
                                             y1, first, dst);
                l = nz > first;
                topf[x] = (v8_u8)l;
                botf[x] = (v8_u8)l;
                code = (code << 2) |
                       (v8_u32)v8_nz_code(nz, dst[0] != 0);
                dst += 16;
            }
            d->lnz_y[y] = (v8_u8)l;
            non_zero_y = (non_zero_y << 8) | code;
        }
        for (x = 0; x < 4; x++)
            d->tnz_y[mb_x][x] = botf[x];
    }
    {
        int ch;
        for (ch = 0; ch < 2; ch++) {
            v8_u8 topf[2], botf[2];
            v8_u32 code = 0;
            v8_u8 *tnz = ch ? d->tnz_v[mb_x] : d->tnz_u[mb_x];
            v8_u8 *lnz = ch ? d->lnz_v : d->lnz_u;
            for (x = 0; x < 2; x++)
                topf[x] = tnz[x];
            for (y = 0; y < 2; y++) {
                int l = lnz[y];
                for (x = 0; x < 2; x++) {
                    const int ctx = l + topf[x];
                    const int nz = v8_get_coeffs(d, br, 2, ctx,
                                                 uv, 0, dst);
                    l = nz > 0;
                    topf[x] = (v8_u8)l;
                    botf[x] = (v8_u8)l;
                    code = (code << 2) |
                           (v8_u32)v8_nz_code(nz, dst[0] != 0);
                    dst += 16;
                }
                lnz[y] = (v8_u8)l;
            }
            for (x = 0; x < 2; x++)
                tnz[x] = botf[x];
            non_zero_uv |= code << (8 * ch);
        }
    }
    d->cur_nz_y = non_zero_y;
    d->cur_nz_uv = non_zero_uv;
    return !(non_zero_y | non_zero_uv);
}

/* coded-skip MB: zero the non-zero contexts */
static void v8_skip_contexts(struct vp8dec *d, int mb_x,
                             const struct v8_mb *mb)
{
    int k;
    for (k = 0; k < 4; k++) {
        d->tnz_y[mb_x][k] = 0;
        d->lnz_y[k] = 0;
    }
    for (k = 0; k < 2; k++) {
        d->tnz_u[mb_x][k] = 0;
        d->tnz_v[mb_x][k] = 0;
        d->lnz_u[k] = 0;
        d->lnz_v[k] = 0;
    }
    if (!mb->is4) {
        d->tnz_dc[mb_x] = 0;
        d->lnz_dc = 0;
    }
    d->cur_nz_y = 0;
    d->cur_nz_uv = 0;
    for (k = 0; k < 384; k++)
        d->coeffs[k] = 0;
}

/* ---------------- inverse transform ----------------
   Adapted from webpdec.h (RFC 14.4). */
#define V8_MUL1(x) ((((x) * 20091) >> 16) + (x))
#define V8_MUL2(x) (((x) * 35468) >> 16)
#define V8_STORE(dst, x, y, v) \
    (dst)[(x) + (y) * V8_BPS] = (v8_u8)v8_clip8( \
        (dst)[(x) + (y) * V8_BPS] + ((v) >> 3))

static void v8_transform_one(const v8_i16 *in, v8_u8 *dst)
{
    int C[16], i;
    for (i = 0; i < 4; i++) {
        const int a = in[0] + in[8];
        const int b = in[0] - in[8];
        const int c = V8_MUL2(in[4]) - V8_MUL1(in[12]);
        const int d = V8_MUL1(in[4]) + V8_MUL2(in[12]);
        C[i * 4 + 0] = a + d;
        C[i * 4 + 1] = b + c;
        C[i * 4 + 2] = b - c;
        C[i * 4 + 3] = a - d;
        in++;
    }
    in -= 4;
    (void)in;
    for (i = 0; i < 4; i++) {
        const int dc = C[i] + 4;
        const int a = dc + C[i + 8];
        const int b = dc - C[i + 8];
        const int c = V8_MUL2(C[i + 4]) - V8_MUL1(C[i + 12]);
        const int d = V8_MUL1(C[i + 4]) + V8_MUL2(C[i + 12]);
        V8_STORE(dst, 0, i, a + d);
        V8_STORE(dst, 1, i, b + c);
        V8_STORE(dst, 2, i, b - c);
        V8_STORE(dst, 3, i, a - d);
    }
}

static void v8_transform_ac3(const v8_i16 *in, v8_u8 *dst)
{
    const int a = in[0] + 4;
    const int c4 = V8_MUL2(in[4]);
    const int d4 = V8_MUL1(in[4]);
    const int c1 = V8_MUL2(in[1]);
    const int d1 = V8_MUL1(in[1]);
    int dc;
    dc = a + d4;
    V8_STORE(dst, 0, 0, dc + d1);
    V8_STORE(dst, 1, 0, dc + c1);
    V8_STORE(dst, 2, 0, dc - c1);
    V8_STORE(dst, 3, 0, dc - d1);
    dc = a + c4;
    V8_STORE(dst, 0, 1, dc + d1);
    V8_STORE(dst, 1, 1, dc + c1);
    V8_STORE(dst, 2, 1, dc - c1);
    V8_STORE(dst, 3, 1, dc - d1);
    dc = a - c4;
    V8_STORE(dst, 0, 2, dc + d1);
    V8_STORE(dst, 1, 2, dc + c1);
    V8_STORE(dst, 2, 2, dc - c1);
    V8_STORE(dst, 3, 2, dc - d1);
    dc = a - d4;
    V8_STORE(dst, 0, 3, dc + d1);
    V8_STORE(dst, 1, 3, dc + c1);
    V8_STORE(dst, 2, 3, dc - c1);
    V8_STORE(dst, 3, 3, dc - d1);
}

static void v8_transform_dc(const v8_i16 *in, v8_u8 *dst)
{
    const int dc = in[0] + 4;
    int i, j;
    for (j = 0; j < 4; j++)
        for (i = 0; i < 4; i++)
            V8_STORE(dst, i, j, dc);
}

static void v8_do_transform(v8_u32 bits, const v8_i16 *src,
                            v8_u8 *dst)
{
    switch (bits >> 30) {
    case 3:
        v8_transform_one(src, dst);
        break;
    case 2:
        v8_transform_ac3(src, dst);
        break;
    case 1:
        v8_transform_dc(src, dst);
        break;
    default:
        break;
    }
}

static void v8_do_uv_transform(v8_u32 bits, const v8_i16 *src,
                               v8_u8 *dst)
{
    if (bits & 0xff) {
        if (bits & 0xaa) {
            v8_transform_one(src + 0 * 16, dst);
            v8_transform_one(src + 1 * 16, dst + 4);
            v8_transform_one(src + 2 * 16, dst + 4 * V8_BPS);
            v8_transform_one(src + 3 * 16,
                             dst + 4 * V8_BPS + 4);
        } else {
            if (src[0 * 16])
                v8_transform_dc(src + 0 * 16, dst);
            if (src[1 * 16])
                v8_transform_dc(src + 1 * 16, dst + 4);
            if (src[2 * 16])
                v8_transform_dc(src + 2 * 16,
                                dst + 4 * V8_BPS);
            if (src[3 * 16])
                v8_transform_dc(src + 3 * 16,
                                dst + 4 * V8_BPS + 4);
        }
    }
}
#undef V8_STORE
#undef V8_MUL1
#undef V8_MUL2

/* ---------------- intra prediction ----------------
   Adapted from webpdec.h.  16x16/chroma modes here are
   0 DC, 1 V, 2 H, 3 TM (4/5/6 = DC without top/left/
   either, from v8_check_mode).  4x4 modes keep
   webpdec.h's numbering: 0 DC, 1 TM, 2 VE, 3 HE,
   4 RD, 5 VR, 6 LD, 7 VL, 8 HD, 9 HU. */
#define V8_DST(x, y) dst[(x) + (y) * V8_BPS]
#define V8_AVG3(a, b, c) ((v8_u8)(((a) + 2 * (b) + (c) + 2) >> 2))
#define V8_AVG2(a, b) ((v8_u8)(((a) + (b) + 1) >> 1))

static void v8_pred_tm(v8_u8 *dst, int size)
{
    const v8_u8 *top = dst - V8_BPS;
    const int corner = top[-1];
    int x, y;
    for (y = 0; y < size; y++) {
        const int left = dst[-1];
        for (x = 0; x < size; x++)
            dst[x] = (v8_u8)v8_clip8(left + top[x] - corner);
        dst += V8_BPS;
    }
}

static void v8_pred_luma16(v8_u8 *dst, int mode)
{
    int i, j;
    switch (mode) {
    case 3: /* TM */
        v8_pred_tm(dst, 16);
        return;
    case 1: /* V */
        for (j = 0; j < 16; j++)
            v8_memcpy(dst + j * V8_BPS, dst - V8_BPS, 16);
        return;
    case 2: /* H */
        for (j = 0; j < 16; j++)
            v8_memset(dst + j * V8_BPS, dst[-1 + j * V8_BPS], 16);
        return;
    case 4: { /* DC, no top */
        int dc = 8;
        for (j = 0; j < 16; j++)
            dc += dst[-1 + j * V8_BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            v8_memset(dst + j * V8_BPS, dc, 16);
        return;
    }
    case 5: { /* DC, no left */
        int dc = 8;
        for (i = 0; i < 16; i++)
            dc += dst[i - V8_BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            v8_memset(dst + j * V8_BPS, dc, 16);
        return;
    }
    case 6: /* DC, neither */
        for (j = 0; j < 16; j++)
            v8_memset(dst + j * V8_BPS, 0x80, 16);
        return;
    default: { /* 0: DC */
        int dc = 16;
        for (j = 0; j < 16; j++)
            dc += dst[-1 + j * V8_BPS] + dst[j - V8_BPS];
        dc >>= 5;
        for (j = 0; j < 16; j++)
            v8_memset(dst + j * V8_BPS, dc, 16);
        return;
    }
    }
}

static void v8_pred_luma4(v8_u8 *dst, int mode)
{
    int i;
    switch (mode) {
    case 0: { /* DC */
        v8_u32 dc = 4;
        for (i = 0; i < 4; i++)
            dc += dst[i - V8_BPS] + dst[-1 + i * V8_BPS];
        dc >>= 3;
        for (i = 0; i < 4; i++)
            v8_memset(dst + i * V8_BPS, (int)dc, 4);
        return;
    }
    case 1: /* TM */
        v8_pred_tm(dst, 4);
        return;
    case 2: { /* VE */
        const v8_u8 *top = dst - V8_BPS;
        const v8_u8 vals[4] = {
            V8_AVG3(top[-1], top[0], top[1]),
            V8_AVG3(top[0], top[1], top[2]),
            V8_AVG3(top[1], top[2], top[3]),
            V8_AVG3(top[2], top[3], top[4])
        };
        for (i = 0; i < 4; i++)
            v8_memcpy(dst + i * V8_BPS, vals, 4);
        return;
    }
    case 3: { /* HE */
        const int A = dst[-1 - V8_BPS], B = dst[-1];
        const int C = dst[-1 + V8_BPS], D = dst[-1 + 2 * V8_BPS];
        const int E = dst[-1 + 3 * V8_BPS];
        const v8_u8 v0 = V8_AVG3(A, B, C),
                    v1 = V8_AVG3(B, C, D);
        const v8_u8 v2 = V8_AVG3(C, D, E),
                    v3 = V8_AVG3(D, E, E);
        v8_memset(dst + 0 * V8_BPS, v0, 4);
        v8_memset(dst + 1 * V8_BPS, v1, 4);
        v8_memset(dst + 2 * V8_BPS, v2, 4);
        v8_memset(dst + 3 * V8_BPS, v3, 4);
        return;
    }
    case 4: { /* RD */
        const int I = dst[-1], J = dst[-1 + V8_BPS];
        const int K = dst[-1 + 2 * V8_BPS],
                  L = dst[-1 + 3 * V8_BPS];
        const int X = dst[-1 - V8_BPS];
        const int A = dst[0 - V8_BPS], B = dst[1 - V8_BPS];
        const int C = dst[2 - V8_BPS], D = dst[3 - V8_BPS];
        V8_DST(0, 3) = V8_AVG3(J, K, L);
        V8_DST(1, 3) = V8_DST(0, 2) = V8_AVG3(I, J, K);
        V8_DST(2, 3) = V8_DST(1, 2) = V8_DST(0, 1) =
            V8_AVG3(X, I, J);
        V8_DST(3, 3) = V8_DST(2, 2) = V8_DST(1, 1) =
            V8_DST(0, 0) = V8_AVG3(A, X, I);
        V8_DST(3, 2) = V8_DST(2, 1) = V8_DST(1, 0) =
            V8_AVG3(B, A, X);
        V8_DST(3, 1) = V8_DST(2, 0) = V8_AVG3(C, B, A);
        V8_DST(3, 0) = V8_AVG3(D, C, B);
        return;
    }
    case 5: { /* VR */
        const int I = dst[-1], J = dst[-1 + V8_BPS];
        const int K = dst[-1 + 2 * V8_BPS];
        const int X = dst[-1 - V8_BPS];
        const int A = dst[0 - V8_BPS], B = dst[1 - V8_BPS];
        const int C = dst[2 - V8_BPS], D = dst[3 - V8_BPS];
        V8_DST(0, 0) = V8_DST(1, 2) = V8_AVG2(X, A);
        V8_DST(1, 0) = V8_DST(2, 2) = V8_AVG2(A, B);
        V8_DST(2, 0) = V8_DST(3, 2) = V8_AVG2(B, C);
        V8_DST(3, 0) = V8_AVG2(C, D);
        V8_DST(0, 3) = V8_AVG3(K, J, I);
        V8_DST(0, 2) = V8_AVG3(J, I, X);
        V8_DST(0, 1) = V8_DST(1, 3) = V8_AVG3(I, X, A);
        V8_DST(1, 1) = V8_DST(2, 3) = V8_AVG3(X, A, B);
        V8_DST(2, 1) = V8_DST(3, 3) = V8_AVG3(A, B, C);
        V8_DST(3, 1) = V8_AVG3(B, C, D);
        return;
    }
    case 6: { /* LD */
        const int A = dst[0 - V8_BPS], B = dst[1 - V8_BPS];
        const int C = dst[2 - V8_BPS], D = dst[3 - V8_BPS];
        const int E = dst[4 - V8_BPS], F = dst[5 - V8_BPS];
        const int G = dst[6 - V8_BPS], H = dst[7 - V8_BPS];
        V8_DST(0, 0) = V8_AVG3(A, B, C);
        V8_DST(1, 0) = V8_DST(0, 1) = V8_AVG3(B, C, D);
        V8_DST(2, 0) = V8_DST(1, 1) = V8_DST(0, 2) =
            V8_AVG3(C, D, E);
        V8_DST(3, 0) = V8_DST(2, 1) = V8_DST(1, 2) =
            V8_DST(0, 3) = V8_AVG3(D, E, F);
        V8_DST(3, 1) = V8_DST(2, 2) = V8_DST(1, 3) =
            V8_AVG3(E, F, G);
        V8_DST(3, 2) = V8_DST(2, 3) = V8_AVG3(F, G, H);
        V8_DST(3, 3) = V8_AVG3(G, H, H);
        return;
    }
    case 7: { /* VL */
        const int A = dst[0 - V8_BPS], B = dst[1 - V8_BPS];
        const int C = dst[2 - V8_BPS], D = dst[3 - V8_BPS];
        const int E = dst[4 - V8_BPS], F = dst[5 - V8_BPS];
        const int G = dst[6 - V8_BPS], H = dst[7 - V8_BPS];
        V8_DST(0, 0) = V8_AVG2(A, B);
        V8_DST(1, 0) = V8_DST(0, 2) = V8_AVG2(B, C);
        V8_DST(2, 0) = V8_DST(1, 2) = V8_AVG2(C, D);
        V8_DST(3, 0) = V8_DST(2, 2) = V8_AVG2(D, E);
        V8_DST(0, 1) = V8_AVG3(A, B, C);
        V8_DST(1, 1) = V8_DST(0, 3) = V8_AVG3(B, C, D);
        V8_DST(2, 1) = V8_DST(1, 3) = V8_AVG3(C, D, E);
        V8_DST(3, 1) = V8_DST(2, 3) = V8_AVG3(D, E, F);
        V8_DST(3, 2) = V8_AVG3(E, F, G);
        V8_DST(3, 3) = V8_AVG3(F, G, H);
        return;
    }
    case 8: { /* HD */
        const int I = dst[-1], J = dst[-1 + V8_BPS];
        const int K = dst[-1 + 2 * V8_BPS],
                  L = dst[-1 + 3 * V8_BPS];
        const int X = dst[-1 - V8_BPS];
        const int A = dst[0 - V8_BPS], B = dst[1 - V8_BPS];
        const int C = dst[2 - V8_BPS];
        V8_DST(0, 0) = V8_DST(2, 1) = V8_AVG2(I, X);
        V8_DST(0, 1) = V8_DST(2, 2) = V8_AVG2(J, I);
        V8_DST(0, 2) = V8_DST(2, 3) = V8_AVG2(K, J);
        V8_DST(0, 3) = V8_AVG2(L, K);
        V8_DST(3, 0) = V8_AVG3(A, B, C);
        V8_DST(2, 0) = V8_AVG3(X, A, B);
        V8_DST(1, 0) = V8_DST(3, 1) = V8_AVG3(I, X, A);
        V8_DST(1, 1) = V8_DST(3, 2) = V8_AVG3(J, I, X);
        V8_DST(1, 2) = V8_DST(3, 3) = V8_AVG3(K, J, I);
        V8_DST(1, 3) = V8_AVG3(L, K, J);
        return;
    }
    default: { /* 9: HU */
        const int I = dst[-1], J = dst[-1 + V8_BPS];
        const int K = dst[-1 + 2 * V8_BPS],
                  L = dst[-1 + 3 * V8_BPS];
        V8_DST(0, 0) = V8_AVG2(I, J);
        V8_DST(2, 0) = V8_DST(0, 1) = V8_AVG2(J, K);
        V8_DST(2, 1) = V8_DST(0, 2) = V8_AVG2(K, L);
        V8_DST(1, 0) = V8_AVG3(I, J, K);
        V8_DST(3, 0) = V8_DST(1, 1) = V8_AVG3(J, K, L);
        V8_DST(3, 1) = V8_DST(1, 2) = V8_AVG3(K, L, L);
        V8_DST(3, 2) = V8_DST(2, 2) = V8_DST(0, 3) =
            V8_DST(1, 3) = V8_DST(2, 3) = V8_DST(3, 3) =
            (v8_u8)L;
        return;
    }
    }
}

static void v8_pred_chroma8(v8_u8 *dst, int mode)
{
    int i, j;
    switch (mode) {
    case 3: /* TM */
        v8_pred_tm(dst, 8);
        return;
    case 1: /* V */
        for (j = 0; j < 8; j++)
            v8_memcpy(dst + j * V8_BPS, dst - V8_BPS, 8);
        return;
    case 2: /* H */
        for (j = 0; j < 8; j++)
            v8_memset(dst + j * V8_BPS, dst[-1 + j * V8_BPS], 8);
        return;
    case 4: { /* DC, no top */
        int dc = 4;
        for (i = 0; i < 8; i++)
            dc += dst[-1 + i * V8_BPS];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            v8_memset(dst + j * V8_BPS, dc, 8);
        return;
    }
    case 5: { /* DC, no left */
        int dc = 4;
        for (i = 0; i < 8; i++)
            dc += dst[i - V8_BPS];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            v8_memset(dst + j * V8_BPS, dc, 8);
        return;
    }
    case 6: /* DC, neither */
        for (j = 0; j < 8; j++)
            v8_memset(dst + j * V8_BPS, 0x80, 8);
        return;
    default: { /* 0: DC */
        int dc = 8;
        for (i = 0; i < 8; i++)
            dc += dst[i - V8_BPS] + dst[-1 + i * V8_BPS];
        dc >>= 4;
        for (j = 0; j < 8; j++)
            v8_memset(dst + j * V8_BPS, dc, 8);
        return;
    }
    }
}

static int v8_check_mode(int mb_x, int mb_y, int mode)
{
    if (mode == 0) {
        if (mb_x == 0)
            return mb_y == 0 ? 6 : 5;
        return mb_y == 0 ? 4 : 0;
    }
    return mode;
}
#undef V8_DST
#undef V8_AVG3
#undef V8_AVG2

/* ---------------- motion compensation ----------------
   One 4x4 block from a reference plane.  mv_row/mv_col
   are eighth-pel; the block origin in the current plane
   is (bx,by); the reference plane is pw x ph (padded
   dimensions) with stride ps.  Samples outside the
   padded plane replicate the edge sample, which is the
   reference decoder's border extension.  Horizontal
   interpolation first (9 rows), then vertical, each
   (sum+64)>>7 clamped, per RFC 18.3. */
static int v8_ref_px(const v8_u8 *plane, int ps, int pw, int ph,
                     int x, int y)
{
    if (x < 0)
        x = 0;
    else if (x >= pw)
        x = pw - 1;
    if (y < 0)
        y = 0;
    else if (y >= ph)
        y = ph - 1;
    return plane[y * ps + x];
}

static void v8_mc_block(struct vp8dec *d, const v8_u8 *plane,
                        int ps, int pw, int ph,
                        int bx, int by, int mv_row, int mv_col,
                        v8_u8 *dst)
{
    int ox, oy, fx, fy, x, y, i;
    const v8_i16 *hf, *vf;
    v8_u8 tmp[9][4];
    if (d->version == 3) { /* full-pel only */
        mv_row &= ~7;
        mv_col &= ~7;
    }
    ox = bx + (mv_col >> 3);
    oy = by + (mv_row >> 3);
    fx = mv_col & 7;
    fy = mv_row & 7;
    if (!fx && !fy) {
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++)
                dst[y * V8_BPS + x] = (v8_u8)v8_ref_px(
                    plane, ps, pw, ph, ox + x, oy + y);
        return;
    }
    hf = (d->version == 0 ? v8_filters : v8_bilinear)[fx];
    vf = (d->version == 0 ? v8_filters : v8_bilinear)[fy];
    for (y = 0; y < 9; y++) {
        for (x = 0; x < 4; x++) {
            int a = 0;
            for (i = 0; i < 6; i++)
                a += hf[i] * v8_ref_px(plane, ps, pw, ph,
                                       ox + x - 2 + i,
                                       oy - 2 + y);
            tmp[y][x] = (v8_u8)v8_clip8((a + 64) >> 7);
        }
    }
    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            int a = 0;
            for (i = 0; i < 6; i++)
                a += vf[i] * tmp[y + i][x];
            dst[y * V8_BPS + x] =
                (v8_u8)v8_clip8((a + 64) >> 7);
        }
    }
}

/* chroma MV from the four covering luma MVs (RFC 18.1) */
static int v8_avg_mv(int c1, int c2, int c3, int c4)
{
    int s = c1 + c2 + c3 + c4;
    return s >= 0 ? (s + 4) >> 3 : -((-s + 4) >> 3);
}

static const struct v8_frame *v8_ref_frame(struct vp8dec *d,
                                           int ref)
{
    return ref == V8R_LAST ? &d->last :
           ref == V8R_GOLD ? &d->gold : &d->alt;
}

/* ---------------- reconstruction ---------------- */
static const v8_u16 v8_scan[16] = {
    0, 4, 8, 12,
    0 + 4 * V8_BPS, 4 + 4 * V8_BPS,
    8 + 4 * V8_BPS, 12 + 4 * V8_BPS,
    0 + 8 * V8_BPS, 4 + 8 * V8_BPS,
    8 + 8 * V8_BPS, 12 + 8 * V8_BPS,
    0 + 12 * V8_BPS, 4 + 12 * V8_BPS,
    8 + 12 * V8_BPS, 12 + 12 * V8_BPS
};

static void v8_reconstruct_mb(struct vp8dec *d, int mb_x, int mb_y,
                              const struct v8_mb *mb)
{
    v8_u8 *yd = d->scr_y + V8_BPS + 8;
    v8_u8 *ud = d->scr_u + V8_BPS + 8;
    v8_u8 *vd = d->scr_v + V8_BPS + 8;
    const v8_i16 *coeffs = d->coeffs;
    int j, n;
    if (mb_x > 0) { /* rotate in the left samples */
        for (j = -1; j < 16; j++) {
            v8_u8 *dd = yd + j * V8_BPS - 4;
            const v8_u8 *s = yd + j * V8_BPS + 12;
            dd[0] = s[0]; dd[1] = s[1];
            dd[2] = s[2]; dd[3] = s[3];
        }
        for (j = -1; j < 8; j++) {
            v8_u8 *dd = ud + j * V8_BPS - 4;
            const v8_u8 *s = ud + j * V8_BPS + 4;
            v8_u8 *dv = vd + j * V8_BPS - 4;
            const v8_u8 *sv = vd + j * V8_BPS + 4;
            dd[0] = s[0]; dd[1] = s[1];
            dd[2] = s[2]; dd[3] = s[3];
            dv[0] = sv[0]; dv[1] = sv[1];
            dv[2] = sv[2]; dv[3] = sv[3];
        }
    }
    if (mb_y > 0) {
        v8_memcpy(yd - V8_BPS, d->top_y[mb_x], 16);
        v8_memcpy(ud - V8_BPS, d->top_u[mb_x], 8);
        v8_memcpy(vd - V8_BPS, d->top_v[mb_x], 8);
    }
    if (mb->ref == V8R_INTRA) {
        if (mb->mode == V8M_B_PRED) {
            v8_u8 *tr = yd - V8_BPS + 16;
            v8_u32 bits = d->cur_nz_y;
            if (mb_y > 0) {
                if (mb_x >= d->mbw - 1)
                    v8_memset(tr, d->top_y[mb_x][15], 4);
                else
                    v8_memcpy(tr, d->top_y[mb_x + 1], 4);
            }
            v8_memcpy(tr + 4 * V8_BPS, tr, 4);
            v8_memcpy(tr + 8 * V8_BPS, tr, 4);
            v8_memcpy(tr + 12 * V8_BPS, tr, 4);
            for (n = 0; n < 16; n++, bits <<= 2) {
                v8_u8 *dst = yd + v8_scan[n];
                v8_pred_luma4(dst, mb->bmodes[n]);
                v8_do_transform(bits, coeffs + n * 16, dst);
            }
        } else {
            const int pred = v8_check_mode(mb_x, mb_y, mb->mode);
            v8_u32 bits = d->cur_nz_y;
            v8_pred_luma16(yd, pred);
            if (bits != 0) {
                for (n = 0; n < 16; n++, bits <<= 2)
                    v8_do_transform(bits, coeffs + n * 16,
                                    yd + v8_scan[n]);
            }
        }
        {
            const v8_u32 bits_uv = d->cur_nz_uv;
            const int pred = v8_check_mode(mb_x, mb_y,
                                           mb->uvmode);
            v8_pred_chroma8(ud, pred);
            v8_pred_chroma8(vd, pred);
            v8_do_uv_transform(bits_uv, coeffs + 16 * 16, ud);
            v8_do_uv_transform(bits_uv >> 8,
                               coeffs + 20 * 16, vd);
        }
    } else {
        const struct v8_frame *rf = v8_ref_frame(d, mb->ref);
        const int pw = d->mbw * 16, ph = d->mbh * 16;
        const int cw = d->mbw * 8, ch = d->mbh * 8;
        v8_u32 bits = d->cur_nz_y;
        for (n = 0; n < 16; n++, bits <<= 2) {
            v8_u8 *dst = yd + v8_scan[n];
            v8_mc_block(d, rf->y, d->yw, pw, ph,
                        mb_x * 16 + (n & 3) * 4,
                        mb_y * 16 + (n >> 2) * 4,
                        mb->mv_row[n], mb->mv_col[n], dst);
            v8_do_transform(bits, coeffs + n * 16, dst);
        }
        for (n = 0; n < 4; n++) {
            /* chroma block n covers luma subblocks
               {0,1,4,5} offset by (n&1)*2 + (n>>1)*8 */
            const int b0 = (n & 1) * 2 + (n >> 1) * 8;
            const int cmv_row = v8_avg_mv(
                mb->mv_row[b0], mb->mv_row[b0 + 1],
                mb->mv_row[b0 + 4], mb->mv_row[b0 + 5]);
            const int cmv_col = v8_avg_mv(
                mb->mv_col[b0], mb->mv_col[b0 + 1],
                mb->mv_col[b0 + 4], mb->mv_col[b0 + 5]);
            const int bx = mb_x * 8 + (n & 1) * 4;
            const int by = mb_y * 8 + (n >> 1) * 4;
            v8_mc_block(d, rf->u, d->uw, cw, ch, bx, by,
                        cmv_row, cmv_col,
                        ud + (n & 1) * 4 + (n >> 1) * 4 * V8_BPS);
            v8_mc_block(d, rf->v, d->uw, cw, ch, bx, by,
                        cmv_row, cmv_col,
                        vd + (n & 1) * 4 + (n >> 1) * 4 * V8_BPS);
        }
        v8_do_uv_transform(d->cur_nz_uv, coeffs + 16 * 16, ud);
        v8_do_uv_transform(d->cur_nz_uv >> 8,
                           coeffs + 20 * 16, vd);
    }
    if (mb_y < d->mbh - 1) {
        v8_memcpy(d->top_y[mb_x], yd + 15 * V8_BPS, 16);
        v8_memcpy(d->top_u[mb_x], ud + 7 * V8_BPS, 8);
        v8_memcpy(d->top_v[mb_x], vd + 7 * V8_BPS, 8);
    }
    {
        const int yw = d->yw, uw = d->uw;
        for (j = 0; j < 16; j++)
            v8_memcpy(d->cur.y + (mb_y * 16 + j) * yw + mb_x * 16,
                      yd + j * V8_BPS, 16);
        for (j = 0; j < 8; j++) {
            v8_memcpy(d->cur.u + (mb_y * 8 + j) * uw + mb_x * 8,
                      ud + j * V8_BPS, 8);
            v8_memcpy(d->cur.v + (mb_y * 8 + j) * uw + mb_x * 8,
                      vd + j * V8_BPS, 8);
        }
    }
}

static void v8_reconstruct_row_init(struct vp8dec *d, int mb_y)
{
    v8_u8 *yd = d->scr_y + V8_BPS + 8;
    v8_u8 *ud = d->scr_u + V8_BPS + 8;
    v8_u8 *vd = d->scr_v + V8_BPS + 8;
    int j;
    for (j = 0; j < 16; j++)
        yd[j * V8_BPS - 1] = 129;
    for (j = 0; j < 8; j++) {
        ud[j * V8_BPS - 1] = 129;
        vd[j * V8_BPS - 1] = 129;
    }
    if (mb_y > 0) {
        yd[-1 - V8_BPS] = 129;
        ud[-1 - V8_BPS] = 129;
        vd[-1 - V8_BPS] = 129;
    } else {
        v8_memset(yd - V8_BPS - 1, 127, 16 + 4 + 1);
        v8_memset(ud - V8_BPS - 1, 127, 8 + 1);
        v8_memset(vd - V8_BPS - 1, 127, 8 + 1);
    }
}

/* ---------------- loop filter ----------------
   Adapted from webpdec.h (RFC 15), with the per-MB
   level now including segment, ref-frame and mode
   deltas, and the interframe hev threshold. */
static void v8_filter2(v8_u8 *p, int step)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    const int a = 3 * (q0 - p0) + v8_sclip1(p1 - q1);
    const int a1 = v8_sclip2((a + 4) >> 3);
    const int a2 = v8_sclip2((a + 3) >> 3);
    p[-step] = (v8_u8)v8_clip8(p0 + a2);
    p[0] = (v8_u8)v8_clip8(q0 - a1);
}

static void v8_filter4(v8_u8 *p, int step)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    const int a = 3 * (q0 - p0);
    const int a1 = v8_sclip2((a + 4) >> 3);
    const int a2 = v8_sclip2((a + 3) >> 3);
    const int a3 = (a1 + 1) >> 1;
    p[-2 * step] = (v8_u8)v8_clip8(p1 + a3);
    p[-step] = (v8_u8)v8_clip8(p0 + a2);
    p[0] = (v8_u8)v8_clip8(q0 - a1);
    p[step] = (v8_u8)v8_clip8(q1 - a3);
}

static void v8_filter6(v8_u8 *p, int step)
{
    const int p2 = p[-3 * step], p1 = p[-2 * step],
              p0 = p[-step];
    const int q0 = p[0], q1 = p[step], q2 = p[2 * step];
    const int a = v8_sclip1(3 * (q0 - p0) +
                            v8_sclip1(p1 - q1));
    const int a1 = (27 * a + 63) >> 7;
    const int a2 = (18 * a + 63) >> 7;
    const int a3 = (9 * a + 63) >> 7;
    p[-3 * step] = (v8_u8)v8_clip8(p2 + a3);
    p[-2 * step] = (v8_u8)v8_clip8(p1 + a2);
    p[-step] = (v8_u8)v8_clip8(p0 + a1);
    p[0] = (v8_u8)v8_clip8(q0 - a1);
    p[step] = (v8_u8)v8_clip8(q1 - a2);
    p[2 * step] = (v8_u8)v8_clip8(q2 - a3);
}

static int v8_hev(const v8_u8 *p, int step, int thresh)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    return v8_abs(p1 - p0) > thresh ||
           v8_abs(q1 - q0) > thresh;
}

static int v8_needs_filter(const v8_u8 *p, int step, int t)
{
    const int p1 = p[-2 * step], p0 = p[-step], q0 = p[0],
              q1 = p[step];
    return (4 * v8_abs(p0 - q0) + v8_abs(p1 - q1)) <= t;
}

static int v8_needs_filter2(const v8_u8 *p, int step, int t,
                            int it)
{
    const int p3 = p[-4 * step], p2 = p[-3 * step],
              p1 = p[-2 * step], p0 = p[-step], q0 = p[0];
    const int q1 = p[step], q2 = p[2 * step], q3 = p[3 * step];
    if ((4 * v8_abs(p0 - q0) + v8_abs(p1 - q1)) > t)
        return 0;
    return v8_abs(p3 - p2) <= it && v8_abs(p2 - p1) <= it &&
           v8_abs(p1 - p0) <= it && v8_abs(q3 - q2) <= it &&
           v8_abs(q2 - q1) <= it && v8_abs(q1 - q0) <= it;
}

static void v8_filter_loop26(v8_u8 *p, int step_across,
                             int step_along, int size,
                             int thresh, int ithresh,
                             int hev_thresh)
{
    const int thresh2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (v8_needs_filter2(p, step_across, thresh2, ithresh)) {
            if (v8_hev(p, step_across, hev_thresh))
                v8_filter2(p, step_across);
            else
                v8_filter6(p, step_across);
        }
        p += step_along;
    }
}

static void v8_filter_loop24(v8_u8 *p, int step_across,
                             int step_along, int size,
                             int thresh, int ithresh,
                             int hev_thresh)
{
    const int thresh2 = 2 * thresh + 1;
    while (size-- > 0) {
        if (v8_needs_filter2(p, step_across, thresh2, ithresh)) {
            if (v8_hev(p, step_across, hev_thresh))
                v8_filter2(p, step_across);
            else
                v8_filter4(p, step_across);
        }
        p += step_along;
    }
}

/* per-MB filter level: segment adjustment, then (when
   enabled) ref-frame delta and mode delta (0 B_PRED,
   1 ZEROMV, 2 other inter, 3 SPLITMV; intra non-B gets
   no mode delta), clamped to [0,63] */
static int v8_mb_filter_level(struct vp8dec *d,
                              const struct v8_mb *mb)
{
    int level = d->f_level;
    if (d->use_segment) {
        level = d->seg_f[mb->segment];
        if (!d->seg_abs)
            level += d->f_level;
    }
    if (d->use_lf_delta) {
        level += d->ref_lf[mb->ref];
        if (mb->ref == V8R_INTRA) {
            if (mb->mode == V8M_B_PRED)
                level += d->mode_lf[0];
        } else if (mb->mode == V8M_ZERO) {
            level += d->mode_lf[1];
        } else if (mb->mode == V8M_SPLIT) {
            level += d->mode_lf[3];
        } else {
            level += d->mode_lf[2];
        }
    }
    return level < 0 ? 0 : level > 63 ? 63 : level;
}

static void v8_filter_mb(struct vp8dec *d, int mb_x, int mb_y)
{
    const struct v8_mb *mb = &d->mb[mb_y * d->mbw + mb_x];
    const int level = v8_mb_filter_level(d, mb);
    const int inner = mb->eob || mb->mode == V8M_SPLIT ||
                      mb->mode == V8M_B_PRED;
    const int yw = d->yw, uw = d->uw;
    v8_u8 *yd = d->cur.y + mb_y * 16 * yw + mb_x * 16;
    v8_u8 *ud = d->cur.u + mb_y * 8 * uw + mb_x * 8;
    v8_u8 *vd = d->cur.v + mb_y * 8 * uw + mb_x * 8;
    int i, k, ilevel, limit, hev;
    if (level == 0)
        return;
    ilevel = level;
    if (d->f_sharp > 0) {
        ilevel >>= d->f_sharp > 4 ? 2 : 1;
        if (ilevel > 9 - d->f_sharp)
            ilevel = 9 - d->f_sharp;
    }
    if (ilevel < 1)
        ilevel = 1;
    limit = 2 * level + ilevel;
    hev = (level >= 15) + (level >= 40) +
          (!d->key && level >= 20);
    if (d->f_simple) {
        if (mb_x > 0) {
            const int t2 = 2 * (limit + 4) + 1;
            for (i = 0; i < 16; i++)
                if (v8_needs_filter(yd + i * yw, 1, t2))
                    v8_filter2(yd + i * yw, 1);
        }
        if (inner) {
            const int t2 = 2 * limit + 1;
            for (k = 1; k <= 3; k++)
                for (i = 0; i < 16; i++)
                    if (v8_needs_filter(yd + i * yw + 4 * k,
                                        1, t2))
                        v8_filter2(yd + i * yw + 4 * k, 1);
        }
        if (mb_y > 0) {
            const int t2 = 2 * (limit + 4) + 1;
            for (i = 0; i < 16; i++)
                if (v8_needs_filter(yd + i, yw, t2))
                    v8_filter2(yd + i, yw);
        }
        if (inner) {
            const int t2 = 2 * limit + 1;
            for (k = 1; k <= 3; k++)
                for (i = 0; i < 16; i++)
                    if (v8_needs_filter(yd + 4 * k * yw + i,
                                        yw, t2))
                        v8_filter2(yd + 4 * k * yw + i, yw);
        }
        return;
    }
    if (mb_x > 0) {
        v8_filter_loop26(yd, 1, yw, 16, limit + 4, ilevel, hev);
        v8_filter_loop26(ud, 1, uw, 8, limit + 4, ilevel, hev);
        v8_filter_loop26(vd, 1, uw, 8, limit + 4, ilevel, hev);
    }
    if (inner) {
        for (k = 1; k <= 3; k++)
            v8_filter_loop24(yd + 4 * k, 1, yw, 16, limit,
                             ilevel, hev);
        v8_filter_loop24(ud + 4, 1, uw, 8, limit, ilevel, hev);
        v8_filter_loop24(vd + 4, 1, uw, 8, limit, ilevel, hev);
    }
    if (mb_y > 0) {
        v8_filter_loop26(yd, yw, 1, 16, limit + 4, ilevel, hev);
        v8_filter_loop26(ud, uw, 1, 8, limit + 4, ilevel, hev);
        v8_filter_loop26(vd, uw, 1, 8, limit + 4, ilevel, hev);
    }
    if (inner) {
        for (k = 1; k <= 3; k++)
            v8_filter_loop24(yd + 4 * k * yw, yw, 1, 16,
                             limit, ilevel, hev);
        v8_filter_loop24(ud + 4 * uw, uw, 1, 8, limit,
                         ilevel, hev);
        v8_filter_loop24(vd + 4 * uw, uw, 1, 8, limit,
                         ilevel, hev);
    }
}

static void v8_filter_frame(struct vp8dec *d)
{
    int mb_x, mb_y;
    /* a zero base level disables the filter for the
       whole frame, even if ref/mode deltas would raise
       individual MB levels (reference behaviour, as in
       webpdec.h's filter_type) */
    if (d->f_level == 0)
        return;
    for (mb_y = 0; mb_y < d->mbh; mb_y++)
        for (mb_x = 0; mb_x < d->mbw; mb_x++)
            v8_filter_mb(d, mb_x, mb_y);
}

/* ---------------- YUV -> RGB565 ----------------
   BT.601 limited range, fancy (bilinear) chroma
   upsampling: the same conversion as webpdec.h. */
static int v8_mulhi(int v, int c)
{
    return (v * c) >> 8;
}
static v8_u16 v8_yuv565(int y, int u, int v)
{
    const int r = v8_clip8((v8_mulhi(y, 19077) +
                            v8_mulhi(v, 26149) - 14234) >> 6);
    const int g = v8_clip8((v8_mulhi(y, 19077) -
                            v8_mulhi(u, 6419) -
                            v8_mulhi(v, 13320) + 8708) >> 6);
    const int b = v8_clip8((v8_mulhi(y, 19077) +
                            v8_mulhi(u, 33050) - 17685) >> 6);
    return (v8_u16)(((r >> 3) << 11) | ((g >> 2) << 5) |
                    (b >> 3));
}

static void v8_fancy_pair(struct vp8dec *d, const v8_u8 *y0,
                          const v8_u8 *y1, const v8_u8 *tu,
                          const v8_u8 *tv, const v8_u8 *cu,
                          const v8_u8 *cv, int row0,
                          v8_u16 *out, int stride_px)
{
    const int len = d->yw;
    const int w = d->w;
    const int have1 = y1 != 0 && row0 + 1 < d->h;
    const int have0 = row0 < d->h;
    v8_u16 *dst0 = out + row0 * stride_px;
    v8_u16 *dst1 = out + (row0 + 1) * stride_px;
    int tl_u = tu[0], tl_v = tv[0], l_u = cu[0], l_v = cv[0];
    int x;
    if (have0)
        dst0[0] = v8_yuv565(y0[0], (3 * tl_u + l_u + 2) >> 2,
                            (3 * tl_v + l_v + 2) >> 2);
    if (have1)
        dst1[0] = v8_yuv565(y1[0], (3 * l_u + tl_u + 2) >> 2,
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
                dst0[2 * x - 1] = v8_yuv565(
                    y0[2 * x - 1], (d12_u + tl_u) >> 1,
                    (d12_v + tl_v) >> 1);
            if (2 * x < w)
                dst0[2 * x] = v8_yuv565(
                    y0[2 * x], (d03_u + t_u) >> 1,
                    (d03_v + t_v) >> 1);
        }
        if (have1) {
            if (2 * x - 1 < w)
                dst1[2 * x - 1] = v8_yuv565(
                    y1[2 * x - 1], (d03_u + l_u) >> 1,
                    (d03_v + l_v) >> 1);
            if (2 * x < w)
                dst1[2 * x] = v8_yuv565(
                    y1[2 * x], (d12_u + c_u) >> 1,
                    (d12_v + c_v) >> 1);
        }
        tl_u = t_u; tl_v = t_v; l_u = c_u; l_v = c_v;
    }
    if (!(len & 1)) {
        if (have0 && len - 1 < w)
            dst0[len - 1] = v8_yuv565(
                y0[len - 1], (3 * tl_u + l_u + 2) >> 2,
                (3 * tl_v + l_v + 2) >> 2);
        if (have1 && len - 1 < w)
            dst1[len - 1] = v8_yuv565(
                y1[len - 1], (3 * l_u + tl_u + 2) >> 2,
                (3 * l_v + tl_v + 2) >> 2);
    }
}

static void v8_convert565(struct vp8dec *d, v8_u16 *out,
                          int stride_px)
{
    const int hp = d->mbh * 16;
    int r;
    v8_fancy_pair(d, d->cur.y, 0, d->cur.u, d->cur.v,
                  d->cur.u, d->cur.v, 0, out, stride_px);
    for (r = 1; 2 * r <= hp - 1; r++) {
        const v8_u8 *y0 = d->cur.y + (2 * r - 1) * d->yw;
        if (2 * r - 1 >= d->h)
            break;
        v8_fancy_pair(d, y0, y0 + d->yw,
                      d->cur.u + (r - 1) * d->uw,
                      d->cur.v + (r - 1) * d->uw,
                      d->cur.u + r * d->uw,
                      d->cur.v + r * d->uw,
                      2 * r - 1, out, stride_px);
    }
    if (!(hp & 1) && hp - 1 < d->h) {
        const int q = hp / 2 - 1;
        v8_fancy_pair(d, d->cur.y + (hp - 1) * d->yw, 0,
                      d->cur.u + q * d->uw,
                      d->cur.v + q * d->uw,
                      d->cur.u + q * d->uw,
                      d->cur.v + q * d->uw,
                      hp - 1, out, stride_px);
    }
}

/* ---------------- MV decoding (RFC 17) ---------------- */
/* one component; returns eighth-pel units (coded
   quarter-pel value doubled) */
static int v8_read_mv_component(v8_bd *br, const v8_u8 *p)
{
    int a = 0;
    if (v8_bd_bit(br, p[0])) { /* long: 8..1023 */
        int i;
        for (i = 0; i < 3; i++)
            a += v8_bd_bit(br, p[9 + i]) << i;
        for (i = 9; i > 3; i--)
            a += v8_bd_bit(br, p[9 + i]) << i;
        if (!(a & 0xfff0) || v8_bd_bit(br, p[9 + 3]))
            a += 8;
    } else { /* short MV tree over p[2..8]; probability
                order is depth-first: root, left subtree
                (node, leaves), right subtree (node,
                leaves) -- RFC small_mv_tree */
        const v8_u8 *q = p + 2;
        a = !v8_bd_bit(br, q[0]) ?
                (!v8_bd_bit(br, q[1]) ?
                    v8_bd_bit(br, q[2]) :
                    2 + v8_bd_bit(br, q[3])) :
                (!v8_bd_bit(br, q[4]) ?
                    4 + v8_bd_bit(br, q[5]) :
                    6 + v8_bd_bit(br, q[6]));
    }
    if (a && v8_bd_bit(br, p[1]))
        a = -a;
    return a << 1;
}

static void v8_read_mv(struct vp8dec *d, v8_bd *br,
                       int *mv_row, int *mv_col)
{
    *mv_row = v8_read_mv_component(br, d->mv_prob[0]);
    *mv_col = v8_read_mv_component(br, d->mv_prob[1]);
}

/* clamp an MV to the umv border around this MB
   (16 pel margin beyond the frame edges, eighth-pel) */
static void v8_clamp_mv(struct vp8dec *d, int mb_x, int mb_y,
                        int *mv_row, int *mv_col)
{
    const int left = -(mb_x * 16 * 8) - 128;
    const int right = ((d->mbw - 1 - mb_x) * 16) * 8 + 128;
    const int top = -(mb_y * 16 * 8) - 128;
    const int bottom = ((d->mbh - 1 - mb_y) * 16) * 8 + 128;
    if (*mv_col < left)
        *mv_col = left;
    else if (*mv_col > right)
        *mv_col = right;
    if (*mv_row < top)
        *mv_row = top;
    else if (*mv_row > bottom)
        *mv_row = bottom;
}

/* neighbour MB or 0 when outside the frame (border MBs
   count as intra with zero MV) */
static const struct v8_mb *v8_neighbour(struct vp8dec *d,
                                        int mb_x, int mb_y)
{
    if (mb_x < 0 || mb_y < 0 || mb_x >= d->mbw || mb_y >= d->mbh)
        return 0;
    return &d->mb[mb_y * d->mbw + mb_x];
}

/* nearest/near/best census (RFC 16.3, following the
   reference find_near_mvs exactly, including its
   distinct-vector list handling).  Outputs are
   unclamped; the caller clamps what it uses. */
static void v8_find_near(struct vp8dec *d, int mb_x, int mb_y,
                         int ref, int near_mv[3][2], int cnt[4])
{
    /* near_mv[0]=best/zero slot, [1]=nearest, [2]=near;
       a fourth slot holds a possible third distinct MV */
    int mvs[4][2];
    int i, slot = 0, cntx = 0;
    static const int dx[3] = { 0, -1, -1 };
    static const int dy[3] = { -1, 0, -1 };
    static const int wt[3] = { 2, 2, 1 };
    for (i = 0; i < 4; i++) {
        mvs[i][0] = mvs[i][1] = 0;
        cnt[i] = 0;
    }
    for (i = 0; i < 3; i++) {
        const struct v8_mb *nb =
            v8_neighbour(d, mb_x + dx[i], mb_y + dy[i]);
        int r, c;
        if (!nb || nb->ref == V8R_INTRA)
            continue;
        r = nb->mv_row[15];
        c = nb->mv_col[15];
        if (r || c) {
            if (d->sign_bias[nb->ref] != d->sign_bias[ref]) {
                r = -r;
                c = -c;
            }
            if (i == 0) {
                slot = 1;
                mvs[slot][0] = r;
                mvs[slot][1] = c;
                cntx = 1;
            } else {
                if (r != mvs[slot][0] || c != mvs[slot][1]) {
                    slot++;
                    mvs[slot][0] = r;
                    mvs[slot][1] = c;
                    cntx++;
                }
            }
            cnt[cntx] += wt[i];
        } else {
            cnt[0] += wt[i];
        }
    }
    if (cnt[3]) {
        if (mvs[slot][0] == mvs[1][0] &&
            mvs[slot][1] == mvs[1][1])
            cnt[1] += 1;
    }
    {
        const struct v8_mb *a = v8_neighbour(d, mb_x, mb_y - 1);
        const struct v8_mb *l = v8_neighbour(d, mb_x - 1, mb_y);
        const struct v8_mb *al =
            v8_neighbour(d, mb_x - 1, mb_y - 1);
        cnt[3] = ((a && a->mode == V8M_SPLIT) +
                  (l && l->mode == V8M_SPLIT)) * 2 +
                 (al && al->mode == V8M_SPLIT);
    }
    if (cnt[2] > cnt[1]) {
        int t;
        t = cnt[1]; cnt[1] = cnt[2]; cnt[2] = t;
        t = mvs[1][0]; mvs[1][0] = mvs[2][0]; mvs[2][0] = t;
        t = mvs[1][1]; mvs[1][1] = mvs[2][1]; mvs[2][1] = t;
    }
    if (cnt[1] >= cnt[0]) {
        mvs[0][0] = mvs[1][0];
        mvs[0][1] = mvs[1][1];
    }
    for (i = 0; i < 3; i++) {
        near_mv[i][0] = mvs[i][0];
        near_mv[i][1] = mvs[i][1];
    }
}

/* subblock MV to the left/above subblock b of the
   current MB (already-decoded subsets, neighbour MBs,
   zero for intra/outside) */
static void v8_left_block_mv(struct vp8dec *d, int mb_x, int mb_y,
                             const struct v8_mb *mb, int b,
                             int *r, int *c)
{
    if (!(b & 3)) {
        const struct v8_mb *l = v8_neighbour(d, mb_x - 1, mb_y);
        if (!l || l->ref == V8R_INTRA) {
            *r = *c = 0;
        } else if (l->mode == V8M_SPLIT) {
            *r = l->mv_row[b + 3];
            *c = l->mv_col[b + 3];
        } else {
            *r = l->mv_row[15];
            *c = l->mv_col[15];
        }
    } else {
        *r = mb->mv_row[b - 1];
        *c = mb->mv_col[b - 1];
    }
}

static void v8_above_block_mv(struct vp8dec *d, int mb_x, int mb_y,
                              const struct v8_mb *mb, int b,
                              int *r, int *c)
{
    if (b < 4) {
        const struct v8_mb *a = v8_neighbour(d, mb_x, mb_y - 1);
        if (!a || a->ref == V8R_INTRA) {
            *r = *c = 0;
        } else if (a->mode == V8M_SPLIT) {
            *r = a->mv_row[b + 12];
            *c = a->mv_col[b + 12];
        } else {
            *r = a->mv_row[15];
            *c = a->mv_col[15];
        }
    } else {
        *r = mb->mv_row[b - 4];
        *c = mb->mv_col[b - 4];
    }
}

/* SPLITMV partition subsets: first subblock and the
   subblock mask of each subset, in decode order.
   Partition ids from the tree: 0 = 16x8 (top/bottom),
   1 = 8x16 (left/right), 2 = 8x8 quarters, 3 = 4x4. */
static void v8_parse_split(struct vp8dec *d, v8_bd *br,
                           int mb_x, int mb_y, struct v8_mb *mb,
                           int best_row, int best_col)
{
    static const v8_u8 firsts[4][16] = {
        { 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 0, 2, 8, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }
    };
    static const v8_u8 counts[4] = { 2, 2, 4, 16 };
    int part, s, b;
    if (!v8_bd_bit(br, v8_split_probs[0]))
        part = 3; /* MV_16 */
    else if (!v8_bd_bit(br, v8_split_probs[1]))
        part = 2; /* quarters */
    else
        part = v8_bd_bit(br, v8_split_probs[2]) ? 1 : 0;
    for (s = 0; s < counts[part]; s++) {
        const int fb = firsts[part][s];
        int lr, lc, ar, ac, r, c, ctx, sub;
        v8_left_block_mv(d, mb_x, mb_y, mb, fb, &lr, &lc);
        v8_above_block_mv(d, mb_x, mb_y, mb, fb, &ar, &ac);
        if (lr == ar && lc == ac)
            ctx = (lr == 0 && lc == 0) ? 4 : 3;
        else if (ar == 0 && ac == 0)
            ctx = 2;
        else if (lr == 0 && lc == 0)
            ctx = 1;
        else
            ctx = 0;
        if (!v8_bd_bit(br, v8_sub_mv_ref_prob[ctx][0]))
            sub = 0; /* LEFT */
        else if (!v8_bd_bit(br, v8_sub_mv_ref_prob[ctx][1]))
            sub = 1; /* ABOVE */
        else
            sub = v8_bd_bit(br, v8_sub_mv_ref_prob[ctx][2]) ?
                3 : 2; /* NEW / ZERO */
        if (sub == 0) {
            r = lr; c = lc;
        } else if (sub == 1) {
            r = ar; c = ac;
        } else if (sub == 2) {
            r = c = 0;
        } else {
            v8_read_mv(d, br, &r, &c);
            r += best_row;
            c += best_col;
        }
        for (b = 0; b < 16; b++) {
            int in = 0;
            if (part == 0)
                in = (b >> 3) == s;
            else if (part == 1)
                in = ((b & 3) >> 1) == s;
            else if (part == 2)
                in = ((b & 3) >> 1) == (s & 1) &&
                     (b >> 3) == (s >> 1);
            else
                in = b == s;
            if (in) {
                mb->mv_row[b] = (v8_i16)r;
                mb->mv_col[b] = (v8_i16)c;
            }
        }
    }
}

/* 4x4 intra subblock mode from the bmode tree
   (webpdec.h numbering) */
static int v8_read_bmode(v8_bd *br, const v8_u8 *prob)
{
    return !v8_bd_bit(br, prob[0]) ? 0 :
           !v8_bd_bit(br, prob[1]) ? 1 :
           !v8_bd_bit(br, prob[2]) ? 2 :
           !v8_bd_bit(br, prob[3]) ?
               (!v8_bd_bit(br, prob[4]) ? 3 :
                   (!v8_bd_bit(br, prob[5]) ? 4 : 5)) :
           (!v8_bd_bit(br, prob[6]) ? 6 :
               (!v8_bd_bit(br, prob[7]) ? 7 :
                   (!v8_bd_bit(br, prob[8]) ? 8 : 9)));
}

/* ---------------- MB mode parsing (RFC 11/16) -------- */
static void v8_parse_mb_mode(struct vp8dec *d, v8_bd *br,
                             int mb_x, int mb_y)
{
    struct v8_mb *mb = &d->mb[mb_y * d->mbw + mb_x];
    int i;
    for (i = 0; i < 16; i++) {
        mb->mv_row[i] = 0;
        mb->mv_col[i] = 0;
        mb->bmodes[i] = 0;
    }
    mb->eob = 0;
    mb->uvmode = 0;
    if (d->update_map) {
        mb->segment = (v8_u8)(!v8_bd_bit(br, d->seg_probs[0]) ?
            v8_bd_bit(br, d->seg_probs[1]) :
            v8_bd_bit(br, d->seg_probs[2]) + 2);
    } else if (d->use_segment) {
        mb->segment = d->segmap[mb_y * d->mbw + mb_x];
    } else {
        mb->segment = 0;
    }
    mb->skip = d->use_skip ?
        (v8_u8)v8_bd_bit(br, d->skip_p) : 0;
    if (mb->skip)
        d->st_mb_skip++;
    if (d->key || !v8_bd_bit(br, d->prob_intra)) {
        int ymode;
        mb->ref = V8R_INTRA;
        d->st_mb_intra++;
        if (d->key) {
            ymode = !v8_bd_bit(br, 145) ? V8M_B_PRED :
                    v8_bd_bit(br, 156) ?
                        (v8_bd_bit(br, 128) ? 3 : 2) :
                        (v8_bd_bit(br, 163) ? 1 : 0);
        } else {
            const v8_u8 *p = d->ymode_prob;
            ymode = !v8_bd_bit(br, p[0]) ? 0 :
                    !v8_bd_bit(br, p[1]) ?
                        (v8_bd_bit(br, p[2]) ? 2 : 1) :
                        (v8_bd_bit(br, p[3]) ? V8M_B_PRED : 3);
        }
        mb->mode = (v8_u8)ymode;
        mb->is4 = ymode == V8M_B_PRED;
        if (mb->is4) {
            v8_u8 *top = d->top_modes[mb_x];
            v8_u8 *left = d->left_modes;
            int x, y;
            d->st_mb_bpred++;
            for (y = 0; y < 4; y++) {
                int m = left[y];
                for (x = 0; x < 4; x++) {
                    const v8_u8 *prob = d->key ?
                        &v8_kf_bmode_prob[(top[x] * 10 + m) * 9] :
                        v8_bmode_prob;
                    m = v8_read_bmode(br, prob);
                    top[x] = (v8_u8)m;
                }
                for (x = 0; x < 4; x++)
                    mb->bmodes[y * 4 + x] = top[x];
                left[y] = (v8_u8)m;
            }
        } else {
            /* subblock-mode context of a 16x16 MB */
            const int ctx = ymode == 0 ? 0 : ymode == 1 ? 2 :
                            ymode == 2 ? 3 : 1;
            for (i = 0; i < 4; i++) {
                d->top_modes[mb_x][i] = (v8_u8)ctx;
                d->left_modes[i] = (v8_u8)ctx;
            }
        }
        {
            static const v8_u8 kf_uv_prob[3] = { 142, 114, 183 };
            const v8_u8 *p = d->key ? kf_uv_prob : d->uv_prob;
            mb->uvmode = (v8_u8)(!v8_bd_bit(br, p[0]) ? 0 :
                                 !v8_bd_bit(br, p[1]) ? 1 :
                                 v8_bd_bit(br, p[2]) ? 3 : 2);
        }
    } else {
        int near_mv[3][2], cnt[4];
        v8_u8 probs[4];
        int mode, r = 0, c = 0;
        mb->ref = (v8_u8)(!v8_bd_bit(br, d->prob_last) ?
            V8R_LAST :
            !v8_bd_bit(br, d->prob_gf) ? V8R_GOLD : V8R_ALT);
        d->st_mb_inter++;
        d->st_ref[mb->ref]++;
        v8_find_near(d, mb_x, mb_y, mb->ref, near_mv, cnt);
        for (i = 0; i < 4; i++)
            probs[i] = v8_mode_contexts[cnt[i]][i];
        mode = !v8_bd_bit(br, probs[0]) ? V8M_ZERO :
               !v8_bd_bit(br, probs[1]) ? V8M_NEAREST :
               !v8_bd_bit(br, probs[2]) ? V8M_NEAR :
               v8_bd_bit(br, probs[3]) ? V8M_SPLIT : V8M_NEW;
        mb->mode = (v8_u8)mode;
        mb->is4 = mode == V8M_SPLIT;
        if (mode == V8M_SPLIT) {
            int br_ = near_mv[0][0], bc = near_mv[0][1];
            d->st_mb_split++;
            v8_clamp_mv(d, mb_x, mb_y, &br_, &bc);
            v8_parse_split(d, br, mb_x, mb_y, mb, br_, bc);
        } else {
            if (mode == V8M_NEAREST) {
                r = near_mv[1][0]; c = near_mv[1][1];
                v8_clamp_mv(d, mb_x, mb_y, &r, &c);
            } else if (mode == V8M_NEAR) {
                r = near_mv[2][0]; c = near_mv[2][1];
                v8_clamp_mv(d, mb_x, mb_y, &r, &c);
            } else if (mode == V8M_NEW) {
                int br_ = near_mv[0][0], bc = near_mv[0][1];
                v8_clamp_mv(d, mb_x, mb_y, &br_, &bc);
                v8_read_mv(d, br, &r, &c);
                r += br_;
                c += bc;
                v8_clamp_mv(d, mb_x, mb_y, &r, &c);
            }
            for (i = 0; i < 16; i++) {
                mb->mv_row[i] = (v8_i16)r;
                mb->mv_col[i] = (v8_i16)c;
            }
        }
        for (i = 0; i < 4; i++) {
            d->top_modes[mb_x][i] = 0;
            d->left_modes[i] = 0;
        }
    }
}

/* ---------------- frame decode driver ---------------- */
static void v8_copy_frame(struct vp8dec *d, struct v8_frame *dst,
                          const struct v8_frame *src)
{
    v8_memcpy(dst->y, src->y, d->yw * d->mbh * 16);
    v8_memcpy(dst->u, src->u, d->uw * d->mbh * 8);
    v8_memcpy(dst->v, src->v, d->uw * d->mbh * 8);
}

/* Decode one raw VP8 frame.
   Returns 0 (visible, rgb565 filled), 1 (invisible
   frame decoded, rgb565 untouched), or a negative
   error: -1 format, -2 truncated, -3 unsupported,
   -4 over size cap, -5 entropy stream overrun,
   -6 interframe without a reference (need key frame).
   w/h/keyframe outputs are set on success (0 and 1) when
   non-NULL.  rgb565 may be NULL only if the caller
   accepts losing visible frames (they still decode
   and update references). */
int vp8dec_decode(struct vp8dec *d, const unsigned char *data,
                  unsigned int len, unsigned short *rgb565,
                  int stride_px, int *w, int *h, int *keyframe)
{
    v8_u32 bits;
    int part0_len, token_len, nparts_m1, p, mb_x, mb_y, i;
    int refresh_last, refresh_gold, refresh_alt;
    int copy_gold = 0, copy_alt = 0, refresh_entropy;
    int hdr_off;
    const v8_u8 *token_area;
    v8_bd hdr, parts[8];

    if (!d || !data || len < 3) {
        if (d)
            d->have_ref = 0;
        return -2;
    }
    bits = (v8_u32)data[0] | ((v8_u32)data[1] << 8) |
           ((v8_u32)data[2] << 16);
    d->key = !(bits & 1);
    d->version = (int)((bits >> 1) & 7);
    d->show = (int)((bits >> 4) & 1);
    part0_len = (int)(bits >> 5);
    if (d->version > 3) {
        d->have_ref = 0;
        return -3;
    }
    if (d->key) {
        int nw, nh;
        if (len < 10) {
            d->have_ref = 0;
            return -2;
        }
        if (data[3] != 0x9d || data[4] != 0x01 ||
            data[5] != 0x2a) {
            d->have_ref = 0;
            return -1;
        }
        nw = (data[6] | (data[7] << 8)) & 0x3fff;
        nh = (data[8] | (data[9] << 8)) & 0x3fff;
        if (nw == 0 || nh == 0) {
            d->have_ref = 0;
            return -1;
        }
        if (nw > VP8DEC_MAXW || nh > VP8DEC_MAXH) {
            d->have_ref = 0;
            return -4;
        }
        d->w = nw;
        d->h = nh;
        d->mbw = (nw + 15) >> 4;
        d->mbh = (nh + 15) >> 4;
        d->yw = d->mbw * 16;
        d->uw = d->mbw * 8;
        hdr_off = 10;
        /* key frame resets persistent state */
        for (i = 0; i < 4; i++) {
            d->seg_q[i] = 0;
            d->seg_f[i] = 0;
            d->ref_lf[i] = 0;
            d->mode_lf[i] = 0;
            d->sign_bias[i] = 0;
        }
        d->seg_abs = 0; /* delta mode until updated */
        for (i = 0; i < V8_MAX_MBW * V8_MAX_MBH; i++)
            d->segmap[i] = 0;
        v8_reset_probs(d);
    } else {
        if (!d->have_ref)
            return -6;
        hdr_off = 3;
    }
    if (part0_len <= 0 ||
        hdr_off + part0_len > (int)len) {
        d->have_ref = 0;
        return -2;
    }
    v8_save_probs(d);
    v8_bd_init(&hdr, data + hdr_off, part0_len);
    if (d->key) {
        (void)v8_bd_bit(&hdr, 128); /* color space */
        (void)v8_bd_bit(&hdr, 128); /* clamping type */
    }
    v8_parse_segment_header(d, &hdr);
    v8_parse_filter_header(d, &hdr);
    nparts_m1 = (1 << v8_bd_value(&hdr, 2)) - 1;
    if (nparts_m1 + 1 > d->st_max_parts)
        d->st_max_parts = nparts_m1 + 1;
    token_area = data + hdr_off + part0_len;
    token_len = (int)len - hdr_off - part0_len;
    if (token_len < 3 * nparts_m1) {
        d->have_ref = 0;
        v8_restore_probs(d);
        return -2;
    }
    {
        const v8_u8 *pos = token_area + 3 * nparts_m1;
        int remaining = token_len - 3 * nparts_m1;
        for (p = 0; p < nparts_m1; p++) {
            int sz = token_area[3 * p] |
                     (token_area[3 * p + 1] << 8) |
                     (token_area[3 * p + 2] << 16);
            if (sz > remaining)
                sz = remaining;
            v8_bd_init(&parts[p], pos, sz);
            pos += sz;
            remaining -= sz;
        }
        v8_bd_init(&parts[nparts_m1], pos, remaining);
    }
    v8_parse_quant(d, &hdr);
    if (d->key) {
        refresh_entropy = v8_bd_bit(&hdr, 128);
        refresh_last = refresh_gold = refresh_alt = 1;
    } else {
        refresh_gold = v8_bd_bit(&hdr, 128);
        refresh_alt = v8_bd_bit(&hdr, 128);
        if (!refresh_gold)
            copy_gold = v8_bd_value(&hdr, 2);
        if (!refresh_alt)
            copy_alt = v8_bd_value(&hdr, 2);
        d->sign_bias[V8R_INTRA] = 0;
        d->sign_bias[V8R_LAST] = 0;
        d->sign_bias[V8R_GOLD] = v8_bd_bit(&hdr, 128);
        d->sign_bias[V8R_ALT] = v8_bd_bit(&hdr, 128);
        refresh_entropy = v8_bd_bit(&hdr, 128);
        refresh_last = v8_bd_bit(&hdr, 128);
    }
    v8_parse_coef_probs(d, &hdr);
    d->use_skip = v8_bd_bit(&hdr, 128);
    d->skip_p = d->use_skip ? v8_bd_value(&hdr, 8) : 0;
    if (!d->key) {
        d->prob_intra = v8_bd_value(&hdr, 8);
        d->prob_last = v8_bd_value(&hdr, 8);
        d->prob_gf = v8_bd_value(&hdr, 8);
        if (v8_bd_bit(&hdr, 128)) {
            for (i = 0; i < 4; i++)
                d->ymode_prob[i] = (v8_u8)v8_bd_value(&hdr, 8);
        }
        if (v8_bd_bit(&hdr, 128)) {
            for (i = 0; i < 3; i++)
                d->uv_prob[i] = (v8_u8)v8_bd_value(&hdr, 8);
        }
        for (p = 0; p < 2; p++) {
            for (i = 0; i < 19; i++) {
                if (v8_bd_bit(&hdr, v8_mv_update_probs[p][i])) {
                    const int x = v8_bd_value(&hdr, 7);
                    d->mv_prob[p][i] = (v8_u8)(x ? x << 1 : 1);
                }
            }
        }
    }
    if (hdr.eof) {
        d->have_ref = 0;
        v8_restore_probs(d);
        return -5;
    }
    if (d->use_segment)
        d->st_seg_frames++;
    if (d->use_lf_delta)
        d->st_lf_delta_frames++;
    /* per-frame contexts */
    for (i = 0; i < d->mbw; i++) {
        int k;
        for (k = 0; k < 4; k++) {
            d->tnz_y[i][k] = 0;
            d->top_modes[i][k] = 0;
        }
        for (k = 0; k < 2; k++) {
            d->tnz_u[i][k] = 0;
            d->tnz_v[i][k] = 0;
        }
        d->tnz_dc[i] = 0;
    }
    for (mb_y = 0; mb_y < d->mbh; mb_y++) {
        v8_bd *token_br = &parts[mb_y & nparts_m1];
        for (i = 0; i < 4; i++) {
            d->lnz_y[i] = 0;
            d->left_modes[i] = 0;
        }
        d->lnz_u[0] = d->lnz_u[1] = 0;
        d->lnz_v[0] = d->lnz_v[1] = 0;
        d->lnz_dc = 0;
        for (mb_x = 0; mb_x < d->mbw; mb_x++)
            v8_parse_mb_mode(d, &hdr, mb_x, mb_y);
        if (hdr.eof) {
            d->have_ref = 0;
            v8_restore_probs(d);
            return -5;
        }
        v8_reconstruct_row_init(d, mb_y);
        for (mb_x = 0; mb_x < d->mbw; mb_x++) {
            struct v8_mb *mb = &d->mb[mb_y * d->mbw + mb_x];
            if (mb->skip) {
                v8_skip_contexts(d, mb_x, mb);
                mb->eob = 0;
            } else {
                mb->eob = (v8_u8)!v8_parse_residuals(
                    d, token_br, mb_x, mb);
            }
            if (token_br->eof) {
                d->have_ref = 0;
                v8_restore_probs(d);
                return -5;
            }
            v8_reconstruct_mb(d, mb_x, mb_y, mb);
        }
    }
    v8_filter_frame(d);
    /* segment map persists for later frames */
    if (d->use_segment && d->update_map) {
        for (i = 0; i < d->mbw * d->mbh; i++)
            d->segmap[i] = d->mb[i].segment;
    }
    /* reference buffer update, in reference order:
       copy to altref first (its golden source is the
       old golden), then copy to golden (its altref
       source is the possibly-new altref), then the
       refreshes, last last */
    if (copy_alt == 1)
        v8_copy_frame(d, &d->alt, &d->last);
    else if (copy_alt == 2)
        v8_copy_frame(d, &d->alt, &d->gold);
    if (copy_gold == 1)
        v8_copy_frame(d, &d->gold, &d->last);
    else if (copy_gold == 2)
        v8_copy_frame(d, &d->gold, &d->alt);
    if (refresh_gold)
        v8_copy_frame(d, &d->gold, &d->cur);
    if (refresh_alt)
        v8_copy_frame(d, &d->alt, &d->cur);
    if (refresh_last)
        v8_copy_frame(d, &d->last, &d->cur);
    if (!refresh_entropy)
        v8_restore_probs(d);
    d->have_ref = 1;
    d->st_frames++;
    if (d->key)
        d->st_key++;
    else
        d->st_inter++;
    if (w)
        *w = d->w;
    if (h)
        *h = d->h;
    if (keyframe)
        *keyframe = d->key;
    if (!d->show) {
        d->st_invisible++;
        return 1;
    }
    if (rgb565 && stride_px >= d->w)
        v8_convert565(d, rgb565, stride_px);
    return 0;
}

#endif /* VP8DEC_H */
