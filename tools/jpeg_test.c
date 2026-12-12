/* jpeg_test.c - host-side validation of jpegdec.h
   (JPEG-S1). Decodes every JPEG listed in the manifest
   produced by tools/gen-jpeg-tests.py through the RGB888
   twin entry point (identical decode to the guest's
   RGB565 path) and grades the result against the
   Pillow/libjpeg reference dumps: per-channel mean
   absolute error must be <= 2 and max <= 12. Negative
   samples must fail with the expected error code (or any
   nonzero code where the manifest says -1). The guest
   kernel runs this exact decoder code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/jpegdec.h"

#define MAE_LIMIT 2.0
#define MAX_LIMIT 12

static u8 filebuf[2 * 1024 * 1024];
static u8 outpx[JPEGDEC_MAX_W * JPEGDEC_MAX_H * 3];
static u8 refpx[JPEGDEC_MAX_W * JPEGDEC_MAX_H * 3];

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
                               : "state/jpeg-s1/jpgtests";
    char mpath[1024], path[1024];
    FILE *mf;
    int pass = 0, fail = 0;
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
        jpegdec_info info;
        if (fscanf(mf, "%127s %d %d", name, &w, &h) != 3)
            break;
        snprintf(path, sizeof(path), "%s/%s.jpg", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        snprintf(path, sizeof(path), "%s/%s.rgb", dir, name);
        en = readfile(path, refpx, (int)sizeof(refpx));
        if (n < 0 || en != w * h * 3) {
            printf("FAIL %s: input read (jpg %d, rgb %d "
                   "want %d)\n", name, n, en, w * h * 3);
            fail++;
            continue;
        }
        rc = jpegdec_decode_rgb888(filebuf, n, outpx, w * h,
                                   &info);
        if (rc != JPEGDEC_OK) {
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
        mae = (double)sum / (double)(w * h * 3);
        if (mae > MAE_LIMIT || mx > MAX_LIMIT) {
            printf("FAIL %s: mae=%.3f max=%d (limits %.1f/%d) "
                   "ncomp=%d samp=%dx%d rst=%d\n",
                   name, mae, mx, MAE_LIMIT, MAX_LIMIT,
                   info.ncomp, info.hsamp, info.vsamp,
                   info.restarts);
            fail++;
            continue;
        }
        printf("PASS %s (%dx%d ncomp=%d samp=%dx%d "
               "rst=%d prog=%d arith=%d) mae=%.3f max=%d\n",
               name, w, h, info.ncomp, info.hsamp, info.vsamp,
               info.restarts, info.progressive,
               info.arithmetic, mae, mx);
        pass++;
    }
    fclose(mf);

    snprintf(mpath, sizeof(mpath), "%s/negatives.txt", dir);
    mf = fopen(mpath, "r");
    if (!mf) {
        fprintf(stderr, "no negatives at %s\n", mpath);
        return 1;
    }
    for (;;) {
        char name[128];
        int want, n, rc;
        jpegdec_info info;
        if (fscanf(mf, "%127s %d", name, &want) != 2)
            break;
        snprintf(path, sizeof(path), "%s/%s.jpg", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0) {
            printf("FAIL %s: input read\n", name);
            fail++;
            continue;
        }
        rc = jpegdec_decode_rgb888(filebuf, n, outpx,
                                   JPEGDEC_MAX_W * JPEGDEC_MAX_H,
                                   &info);
        if (want >= 0 ? rc != want : rc == JPEGDEC_OK) {
            printf("FAIL %s: rc=%d want %s%d (prog=%d)\n",
                   name, rc, want >= 0 ? "" : "nonzero ",
                   want, info.progressive);
            fail++;
            continue;
        }
        printf("PASS %s (negative, rc=%d prog=%d)\n",
               name, rc, info.progressive);
        pass++;
    }
    fclose(mf);
    printf("JPEG HOST TEST pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
