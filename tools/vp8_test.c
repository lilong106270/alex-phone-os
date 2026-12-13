/* vp8_test.c - host-side validation of vp8dec.h
   (VIDEO-S1).  Decodes an IVF file (VP80) frame by
   frame through the exact guest decoder and grades
   every visible frame against reference dumps produced
   by ffmpeg decoding the same file:
     - YUV420P rawvideo: compared plane-by-plane against
       the decoder's reconstruction (VP8 reconstruction
       is deterministic, so this should be exact), and
     - RGB24 rawvideo: compared against the RGB565
       output expanded back to 8 bits per channel
       (quantization + chroma-upsampling differences
       against swscale live here).
   Invisible frames (show_frame=0, e.g. altref) must
   return 1 and consume no reference frame.
 *
 * Usage:
 *   vp8_test <file.ivf> <ref.yuv420p> <ref.rgb24> [out.ppm]
 *   vp8_test --negatives <file.ivf>
 * The second form runs the negative samples (truncated
 * frame, garbage, bad sync, oversize header, reserved
 * version, interframe before any key frame) and checks
 * the error codes; nothing may crash.
 *
 * IVF layout: 32-byte header ("DKIF", version, header
 * length, "VP80" fourcc, width, height, ...), then per
 * frame a 4-byte little-endian size, an 8-byte
 * timestamp, and the raw VP8 frame. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../arm64-p1/vp8dec.h"

static struct vp8dec dec;
static unsigned char framebuf[2 * 1024 * 1024];
static unsigned short rgb565[VP8DEC_MAXW * VP8DEC_MAXH];
static unsigned char refyuv[VP8DEC_MAXW * VP8DEC_MAXH * 3 / 2];
static unsigned char refrgb[VP8DEC_MAXW * VP8DEC_MAXH * 3];

static unsigned int rd32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) |
           ((unsigned int)p[3] << 24);
}

/* read IVF header; returns 0 and fills w/h */
static int ivf_open(FILE *f, int *w, int *h)
{
    unsigned char hdr[32];
    if (fread(hdr, 1, 32, f) != 32)
        return -1;
    if (memcmp(hdr, "DKIF", 4) != 0 ||
        memcmp(hdr + 8, "VP80", 4) != 0)
        return -1;
    *w = hdr[12] | (hdr[13] << 8);
    *h = hdr[14] | (hdr[15] << 8);
    return 0;
}

/* read one IVF frame; returns size, 0 at EOF, -1 error */
static int ivf_next(FILE *f)
{
    unsigned char fh[12];
    unsigned int sz;
    size_t got = fread(fh, 1, 12, f);
    if (got == 0)
        return 0;
    if (got != 12)
        return -1;
    sz = rd32(fh);
    if (sz == 0 || sz > sizeof(framebuf))
        return -1;
    if (fread(framebuf, 1, sz, f) != sz)
        return -1;
    return (int)sz;
}

static void write_ppm(const char *path, int w, int h)
{
    FILE *f = fopen(path, "wb");
    int x, y;
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            unsigned int v = rgb565[y * VP8DEC_MAXW + x];
            unsigned char px[3];
            px[0] = (unsigned char)(((v >> 11) << 3) |
                                    ((v >> 11) >> 2));
            px[1] = (unsigned char)((((v >> 5) & 63) << 2) |
                                    (((v >> 5) & 63) >> 4));
            px[2] = (unsigned char)(((v & 31) << 3) |
                                    ((v & 31) >> 2));
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

static int run_fixture(const char *ivf_path,
                       const char *yuv_path,
                       const char *rgb_path,
                       const char *ppm_path)
{
    FILE *fi = fopen(ivf_path, "rb");
    FILE *fy = fopen(yuv_path, "rb");
    FILE *fr = fopen(rgb_path, "rb");
    int iw, ih, sz, packets = 0, visible = 0, errors = 0;
    double yuv_abs = 0, rgb_abs = 0, rgb565_abs = 0;
    long yuv_n = 0, rgb_n = 0;
    int yuv_max = 0, rgb_max = 0, rgb565_max = 0;
    double worst_frame_mae = 0;
    int last_w = 0, last_h = 0;
    if (!fi || !fy || !fr) {
        fprintf(stderr, "cannot open inputs\n");
        return 1;
    }
    if (ivf_open(fi, &iw, &ih) != 0) {
        fprintf(stderr, "bad IVF header\n");
        return 1;
    }
    vp8dec_init(&dec);
    printf("sizeof(struct vp8dec)=%zu ivf=%dx%d\n",
           sizeof(dec), iw, ih);
    while ((sz = ivf_next(fi)) > 0) {
        int w = 0, h = 0, key = 0, rc, x, y;
        packets++;
        rc = vp8dec_decode(&dec, framebuf, (unsigned int)sz,
                           rgb565, VP8DEC_MAXW, &w, &h, &key);
        if (rc < 0) {
            printf("packet %d: decode error %d\n", packets, rc);
            errors++;
            break;
        }
        if (rc == 1)
            continue; /* invisible: no reference frame */
        visible++;
        last_w = w;
        last_h = h;
        {
            const int cw = (w + 1) / 2, ch = (h + 1) / 2;
            const size_t ysz = (size_t)w * h;
            const size_t csz = (size_t)cw * ch;
            double frame_abs = 0;
            long frame_n = 0;
            if (fread(refyuv, 1, ysz + 2 * csz, fy) !=
                ysz + 2 * csz) {
                printf("reference YUV exhausted at visible "
                       "frame %d\n", visible);
                errors++;
                break;
            }
            for (y = 0; y < h; y++) {
                for (x = 0; x < w; x++) {
                    int e = dec.cur.y[y * dec.yw + x] -
                            refyuv[y * w + x];
                    if (e < 0)
                        e = -e;
                    yuv_abs += e;
                    frame_abs += e;
                    if (e > yuv_max)
                        yuv_max = e;
                }
            }
            yuv_n += (long)ysz;
            frame_n += (long)ysz;
            for (y = 0; y < ch; y++) {
                for (x = 0; x < cw; x++) {
                    int eu = dec.cur.u[y * dec.uw + x] -
                             refyuv[ysz + y * cw + x];
                    int ev = dec.cur.v[y * dec.uw + x] -
                             refyuv[ysz + csz + y * cw + x];
                    if (eu < 0)
                        eu = -eu;
                    if (ev < 0)
                        ev = -ev;
                    yuv_abs += eu + ev;
                    frame_abs += eu + ev;
                    if (eu > yuv_max)
                        yuv_max = eu;
                    if (ev > yuv_max)
                        yuv_max = ev;
                }
            }
            yuv_n += 2 * (long)csz;
            frame_n += 2 * (long)csz;
            if (frame_n && frame_abs / frame_n > worst_frame_mae)
                worst_frame_mae = frame_abs / frame_n;
        }
        if (fread(refrgb, 1, (size_t)w * h * 3, fr) !=
            (size_t)w * h * 3) {
            printf("reference RGB exhausted at visible "
                   "frame %d\n", visible);
            errors++;
            break;
        }
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                unsigned int v = rgb565[y * VP8DEC_MAXW + x];
                int got[3], c;
                got[0] = (int)(((v >> 11) << 3) | ((v >> 11) >> 2));
                got[1] = (int)((((v >> 5) & 63) << 2) |
                               (((v >> 5) & 63) >> 4));
                got[2] = (int)(((v & 31) << 3) | ((v & 31) >> 2));
                for (c = 0; c < 3; c++) {
                    const int ref = refrgb[(y * w + x) * 3 + c];
                    /* reference truncated to RGB565 and
                       expanded back: the quantization floor
                       of the comparison */
                    const int refq = c == 1 ?
                        ((ref >> 2) << 2) | (ref >> 6) :
                        ((ref >> 3) << 3) | (ref >> 5);
                    int e = got[c] - ref;
                    int eq = got[c] - refq;
                    if (e < 0)
                        e = -e;
                    if (eq < 0)
                        eq = -eq;
                    rgb_abs += e;
                    rgb565_abs += eq;
                    if (e > rgb_max)
                        rgb_max = e;
                    if (eq > rgb565_max)
                        rgb565_max = eq;
                }
            }
        }
        rgb_n += (long)w * h * 3;
    }
    if (sz < 0) {
        printf("IVF read error\n");
        errors++;
    }
    /* reference files must be exactly consumed */
    if (fgetc(fy) != EOF || fgetc(fr) != EOF) {
        printf("reference has extra frames (visible=%d)\n",
               visible);
        errors++;
    }
    fclose(fi);
    fclose(fy);
    fclose(fr);
    if (ppm_path && visible)
        write_ppm(ppm_path, last_w, last_h);
    printf("packets=%d visible=%d key=%d inter=%d "
           "invisible=%d errors=%d\n",
           packets, visible, dec.st_key, dec.st_inter,
           dec.st_invisible, errors);
    printf("mb intra=%d inter=%d split=%d bpred=%d skip=%d "
           "ref[last=%d gold=%d alt=%d] seg_frames=%d "
           "lf_delta_frames=%d max_token_parts=%d\n",
           dec.st_mb_intra, dec.st_mb_inter, dec.st_mb_split,
           dec.st_mb_bpred, dec.st_mb_skip, dec.st_ref[1],
           dec.st_ref[2], dec.st_ref[3], dec.st_seg_frames,
           dec.st_lf_delta_frames, dec.st_max_parts);
    printf("YUV MAE=%.6f max=%d worst_frame_MAE=%.6f\n",
           yuv_n ? yuv_abs / yuv_n : 0, yuv_max,
           worst_frame_mae);
    printf("RGB MAE=%.6f max=%d (vs ffmpeg rgb24; includes "
           "565 quantization and chroma-upsampling phase "
           "differences)\n",
           rgb_n ? rgb_abs / rgb_n : 0, rgb_max);
    printf("RGB565-space MAE=%.6f max=%d\n",
           rgb_n ? rgb565_abs / rgb_n : 0, rgb565_max);
    if (errors || !visible)
        return 1;
    if (yuv_n && yuv_abs / yuv_n > 0.5)
        return 1;
    /* YUV reconstruction is deterministic and is the
       pass criterion.  The RGB figures are reported
       only: ffmpeg's swscale chroma upsampling phase
       differs from the libwebp fancy upsampling this
       decoder shares with webpdec.h (verified bit-
       identical to webpdec on the same frame), which
       dominates the RGB error on saturated synthetic
       edges, on top of the RGB565 quantization floor. */
    return 0;
}

static int neg_check(const char *name, int rc, int want)
{
    const int ok = want == -99 ? rc < 0 : rc == want;
    printf("negative %-28s rc=%d want=%s %s\n", name, rc,
           want == -99 ? "any<0" : "exact",
           ok ? "PASS" : "FAIL");
    if (want != -99 && !ok)
        printf("  (wanted %d)\n", want);
    return ok ? 0 : 1;
}

static int run_negatives(const char *ivf_path)
{
    FILE *fi = fopen(ivf_path, "rb");
    int iw, ih, sz, fails = 0, w, h, key;
    static unsigned char keyframe[2 * 1024 * 1024];
    static unsigned char interframe[2 * 1024 * 1024];
    int key_len = 0, inter_len = 0;
    unsigned char craft[64];
    int i;
    if (!fi || ivf_open(fi, &iw, &ih) != 0) {
        fprintf(stderr, "cannot open %s\n", ivf_path);
        return 1;
    }
    while ((sz = ivf_next(fi)) > 0) {
        if (!(framebuf[0] & 1) && !key_len) {
            memcpy(keyframe, framebuf, (size_t)sz);
            key_len = sz;
        } else if ((framebuf[0] & 1) && !inter_len) {
            memcpy(interframe, framebuf, (size_t)sz);
            inter_len = sz;
        }
        if (key_len && inter_len)
            break;
    }
    fclose(fi);
    if (!key_len || !inter_len) {
        fprintf(stderr, "need a key and an inter frame\n");
        return 1;
    }
    /* interframe before any key frame -> -6 */
    vp8dec_init(&dec);
    fails += neg_check("inter-without-ref",
        vp8dec_decode(&dec, interframe, (unsigned int)inter_len,
                      rgb565, VP8DEC_MAXW, &w, &h, &key), -6);
    /* garbage data -> negative, no crash */
    for (i = 0; i < 64; i++)
        craft[i] = (unsigned char)(i * 37 + 11);
    vp8dec_init(&dec);
    fails += neg_check("garbage",
        vp8dec_decode(&dec, craft, 64, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -99);
    /* key frame with bad sync code -> -1 */
    memcpy(craft, keyframe, 32);
    craft[3] = 0;
    vp8dec_init(&dec);
    fails += neg_check("bad-sync",
        vp8dec_decode(&dec, craft, 32, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -1);
    /* oversize key header (800x600) -> -4 */
    memset(craft, 0, sizeof(craft));
    craft[0] = 0x10 | (1 << 5); /* key, show, part0=1 */
    craft[3] = 0x9d; craft[4] = 0x01; craft[5] = 0x2a;
    craft[6] = 800 & 0xff; craft[7] = 800 >> 8;
    craft[8] = 600 & 0xff; craft[9] = 600 >> 8;
    vp8dec_init(&dec);
    fails += neg_check("oversize-800x600",
        vp8dec_decode(&dec, craft, 16, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -4);
    /* reserved version 5 -> -3 */
    memcpy(craft, keyframe, 32);
    craft[0] = (unsigned char)((craft[0] & ~0x0e) | (5 << 1));
    vp8dec_init(&dec);
    fails += neg_check("version-5",
        vp8dec_decode(&dec, craft, 32, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -3);
    /* truncated key frame -> negative */
    vp8dec_init(&dec);
    fails += neg_check("truncated-key",
        vp8dec_decode(&dec, keyframe,
                      (unsigned int)(key_len / 3),
                      rgb565, VP8DEC_MAXW, &w, &h, &key), -99);
    /* truncated interframe, then state must demand key */
    vp8dec_init(&dec);
    if (vp8dec_decode(&dec, keyframe, (unsigned int)key_len,
                      rgb565, VP8DEC_MAXW, &w, &h, &key) != 0) {
        printf("negative setup: key frame failed\n");
        return 1;
    }
    fails += neg_check("truncated-inter",
        vp8dec_decode(&dec, interframe,
                      (unsigned int)(inter_len / 2),
                      rgb565, VP8DEC_MAXW, &w, &h, &key), -99);
    fails += neg_check("inter-after-error",
        vp8dec_decode(&dec, interframe,
                      (unsigned int)inter_len,
                      rgb565, VP8DEC_MAXW, &w, &h, &key), -6);
    /* empty / tiny inputs */
    vp8dec_init(&dec);
    fails += neg_check("empty",
        vp8dec_decode(&dec, craft, 0, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -2);
    fails += neg_check("two-bytes",
        vp8dec_decode(&dec, craft, 2, rgb565, VP8DEC_MAXW,
                      &w, &h, &key), -2);
    printf("negatives: %s\n", fails ? "FAIL" : "all PASS");
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "--negatives") == 0)
        return run_negatives(argv[2]);
    if (argc < 4) {
        fprintf(stderr,
                "usage: vp8_test <file.ivf> <ref.yuv> "
                "<ref.rgb> [out.ppm]\n"
                "       vp8_test --negatives <file.ivf>\n");
        return 2;
    }
    return run_fixture(argv[1], argv[2], argv[3],
                       argc > 4 ? argv[4] : NULL);
}
