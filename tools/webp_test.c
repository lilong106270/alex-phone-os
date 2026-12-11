/* webp_test.c - host-side validation of webpdec.h
   (WEBP-S1). Decodes every WebP listed in the manifest
   produced by tools/gen-webp-tests.py through the
   RGB888 twin entry point (identical decode to the
   guest's RGB565 path) and grades the result against
   the Pillow/libwebp reference dumps, printing the
   per-channel mean absolute error and max error per
   sample. Negative samples must fail with the expected
   error code (or any nonzero where the manifest says
   -1). The guest kernel runs this exact decoder code.
 *
 * Usage: webp_test [dir] [fancy|simple]
 * The second argument flips the chroma upsampling path
 * so both can be measured against Pillow; the decoder
 * default (and the guest) is fancy. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/webpdec.h"

static u8 filebuf[4 * 1024 * 1024];
static u8 outpx[WEBPDEC_MAX_W * WEBPDEC_MAX_H * 3];
static u8 refpx[WEBPDEC_MAX_W * WEBPDEC_MAX_H * 3];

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
                               : "state/webp-s1/webptests";
    char mpath[1024], path[1024];
    FILE *mf;
    int pass = 0, fail = 0;
    double worst_mae = 0;
    int worst_max = 0;
    if (argc > 2 && strcmp(argv[2], "simple") == 0)
        webp_upsample_fancy = 0;
    printf("upsampling: %s\n",
           webp_upsample_fancy ? "fancy" : "simple");
    snprintf(mpath, sizeof(mpath), "%s/manifest.txt", dir);
    mf = fopen(mpath, "r");
    if (!mf) {
        fprintf(stderr, "no manifest at %s\n", mpath);
        return 1;
    }
    for (;;) {
        char name[128];
        int w, h, n, en, i, rc;
        long long sum = 0;
        int mx = 0;
        double mae;
        webpdec_info info;
        if (fscanf(mf, "%127s %d %d", name, &w, &h) != 3)
            break;
        snprintf(path, sizeof(path), "%s/%s.webp", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        snprintf(path, sizeof(path), "%s/%s.rgb", dir, name);
        en = readfile(path, refpx, (int)sizeof(refpx));
        if (n < 0 || en != w * h * 3) {
            printf("FAIL %s: input read (webp %d, rgb %d "
                   "want %d)\n", name, n, en, w * h * 3);
            fail++;
            continue;
        }
        rc = webpdec_decode_rgb888(filebuf, n, outpx, w * h,
                                   &info);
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
        for (i = 0; i < w * h * 3; i++) {
            int d = (int)outpx[i] - (int)refpx[i];
            if (d < 0)
                d = -d;
            sum += d;
            if (d > mx)
                mx = d;
        }
        mae = (double)sum / (w * h * 3);
        if (mae > worst_mae)
            worst_mae = mae;
        if (mx > worst_max)
            worst_max = mx;
        printf("%-10s %4dx%-4d mae=%.3f max=%d "
               "filter=%d parts=%d alpha=%d\n",
               name, w, h, mae, mx, info.filter_type,
               info.partitions, info.alpha);
        pass++;
    }
    fclose(mf);
    /* negatives */
    snprintf(mpath, sizeof(mpath), "%s/negatives.txt", dir);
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
        rc = webpdec_decode_rgb888(filebuf, n, outpx,
                                   WEBPDEC_MAX_W * WEBPDEC_MAX_H,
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
    printf("webp_test: %d pass, %d fail; worst mae=%.3f "
           "worst max=%d (positives)\n",
           pass, fail, worst_mae, worst_max);
    return fail ? 1 : 0;
}
