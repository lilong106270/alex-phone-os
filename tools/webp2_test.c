/* webp2_test.c - host-side validation of the VP8L +
   ALPH half of webpdec.h (WEBP-S2). Decodes every
   sample listed in manifest2.txt through
   webpdec_decode_rgba8888 and grades it against the
   Pillow/libwebp RGBA reference dumps:
   - kind L (lossless): all four channels must match
     EXACTLY (the lossless yardstick allows no
     tolerance);
   - kind A (lossy + ALPH): the alpha channel must
     match exactly; the RGB channels use the WEBP-S1
     lossy envelope (mae <= 0.01, per-channel max
     <= 10, the observed libwebp YUV dither-free
     spread).
   Negative samples (negatives2.txt) must fail with
   the expected error code (or any nonzero where the
   manifest says -1). The guest kernel runs this exact
   decoder code.
 *
 * Usage: webp2_test [dir] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/webpdec.h"

static u8 filebuf[4 * 1024 * 1024];
static u8 outpx[WEBPDEC_MAX_W * WEBPDEC_MAX_H * 4];
static u8 refpx[WEBPDEC_MAX_W * WEBPDEC_MAX_H * 4];

static int readfile(const char *path, u8 *buf, int cap)
{
    FILE *f = fopen(path, "rb");
    int n;
    if (!f)
        return -1;
    n = (int)fread(buf, 1, (size_t)cap, f);
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1]
                               : "state/webp-s2/webptests2";
    char mpath[1024], path[1024];
    FILE *mf;
    int pass = 0, fail = 0;
    double worst_mae = 0;
    int worst_max = 0;
    snprintf(mpath, sizeof(mpath), "%s/manifest2.txt", dir);
    mf = fopen(mpath, "r");
    if (!mf) {
        fprintf(stderr, "no manifest at %s\n", mpath);
        return 1;
    }
    for (;;) {
        char name[128], kind[8];
        int w, h, n, en, i, rc;
        webpdec_info info;
        if (fscanf(mf, "%127s %d %d %7s", name, &w, &h,
                   kind) != 4)
            break;
        snprintf(path, sizeof(path), "%s/%s.webp", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        snprintf(path, sizeof(path), "%s/%s.rgba", dir, name);
        en = readfile(path, refpx, (int)sizeof(refpx));
        if (n < 0 || en != w * h * 4) {
            printf("FAIL %s: input read (webp %d, rgba %d "
                   "want %d)\n", name, n, en, w * h * 4);
            fail++;
            continue;
        }
        rc = webpdec_decode_rgba8888(filebuf, n, outpx,
                                     w * h, &info);
        if (rc != WEBPDEC_OK) {
            printf("FAIL %s: decode rc=%d\n", name, rc);
            fail++;
            continue;
        }
        if (info.w != w || info.h != h) {
            printf("FAIL %s: dims %dx%d want %dx%d\n",
                   name, info.w, info.h, w, h);
            fail++;
            continue;
        }
        if (kind[0] == 'L') {
            int mism = 0, first = -1;
            if (!info.lossless) {
                printf("FAIL %s: not flagged lossless\n",
                       name);
                fail++;
                continue;
            }
            for (i = 0; i < w * h * 4; i++) {
                if (outpx[i] != refpx[i]) {
                    if (first < 0)
                        first = i;
                    mism++;
                }
            }
            if (mism) {
                printf("FAIL %s: %d channel mismatches, "
                       "first at byte %d (px %d ch %d): "
                       "got %d want %d\n",
                       name, mism, first, first / 4,
                       first % 4, outpx[first], refpx[first]);
                fail++;
                continue;
            }
            printf("%-10s %4dx%-4d LOSSLESS exact\n",
                   name, w, h);
            pass++;
        } else { /* kind A: lossy + ALPH */
            int amism = 0, mx = 0;
            long long sum = 0;
            double mae;
            for (i = 0; i < w * h; i++) {
                int c;
                if (outpx[i * 4 + 3] != refpx[i * 4 + 3])
                    amism++;
                for (c = 0; c < 3; c++) {
                    int d = (int)outpx[i * 4 + c] -
                            (int)refpx[i * 4 + c];
                    if (d < 0)
                        d = -d;
                    sum += d;
                    if (d > mx)
                        mx = d;
                }
            }
            mae = (double)sum / (w * h * 3);
            if (mae > worst_mae)
                worst_mae = mae;
            if (mx > worst_max)
                worst_max = mx;
            if (amism || mae > 0.01 || mx > 10) {
                printf("FAIL %s: alpha mismatches %d, "
                       "rgb mae=%.3f max=%d\n",
                       name, amism, mae, mx);
                fail++;
                continue;
            }
            printf("%-10s %4dx%-4d ALPH alpha exact, "
                   "rgb mae=%.3f max=%d\n",
                   name, w, h, mae, mx);
            pass++;
        }
    }
    fclose(mf);
    /* negatives */
    snprintf(mpath, sizeof(mpath), "%s/negatives2.txt",
             dir);
    mf = fopen(mpath, "r");
    if (!mf) {
        fprintf(stderr, "no negatives at %s\n", mpath);
        return 1;
    }
    for (;;) {
        char name[128];
        int want, n, rc;
        webpdec_info info;
        if (fscanf(mf, "%127s %d", name, &want) != 2)
            break;
        snprintf(path, sizeof(path), "%s/%s.webp", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0) {
            printf("FAIL neg %s: input read\n", name);
            fail++;
            continue;
        }
        rc = webpdec_decode_rgba8888(filebuf, n, outpx,
                                     WEBPDEC_MAX_W *
                                         WEBPDEC_MAX_H,
                                     &info);
        if ((want > 0 && rc != want) ||
            (want < 0 && rc == WEBPDEC_OK)) {
            printf("FAIL neg %s: rc=%d want %d\n",
                   name, rc, want);
            fail++;
            continue;
        }
        printf("neg %-10s rc=%d ok\n", name, rc);
        pass++;
    }
    fclose(mf);
    printf("webp2_test: %d pass, %d fail; worst rgb "
           "mae=%.3f worst max=%d (kind A)\n",
           pass, fail, worst_mae, worst_max);
    return fail ? 1 : 0;
}
