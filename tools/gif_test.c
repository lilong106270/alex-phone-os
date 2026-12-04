/* gif_test.c - host-side validation of gifdec.h
   (GIF-S1). Decodes every GIF listed in the manifest
   produced by tools/gen-gif-tests.py and compares the
   RGB565 output against the Pillow reference dumps
   PIXEL-EXACT (GIF is lossless, so no tolerance, the
   PNG test's standard). Negative samples must fail
   with the expected error code (or any nonzero code
   where the manifest says -1). The guest kernel runs
   this exact decoder code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/gifdec.h"

static u8 filebuf[4 * 1024 * 1024];
static u16 outpx[GIFDEC_MAX_W * GIFDEC_MAX_H];
static u16 refpx[GIFDEC_MAX_W * GIFDEC_MAX_H];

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
                               : "state/gif-s1/giftests";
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
        int w, h, n, en, i, rc, bad;
        gifdec_info info;
        if (fscanf(mf, "%127s %d %d", name, &w, &h) != 3)
            break;
        snprintf(path, sizeof(path), "%s/%s.gif", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        snprintf(path, sizeof(path), "%s/%s.u16", dir, name);
        en = readfile(path, (u8 *)refpx, (int)sizeof(refpx));
        if (n < 0 || en != w * h * 2) {
            printf("FAIL %s: input read (gif %d, u16 %d "
                   "want %d)\n", name, n, en, w * h * 2);
            fail++;
            continue;
        }
        rc = gifdec_decode(filebuf, n, outpx, w * h, &info);
        if (rc != GIFDEC_OK) {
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
        bad = -1;
        for (i = 0; i < w * h; i++)
            if (outpx[i] != refpx[i]) {
                bad = i;
                break;
            }
        if (bad >= 0) {
            printf("FAIL %s: pixel %d (x=%d y=%d) got "
                   "0x%04x want 0x%04x colors=%d "
                   "trans=%d lace=%d\n",
                   name, bad, bad % w, bad / w,
                   outpx[bad], refpx[bad], info.colors,
                   info.trans, info.interlaced);
            fail++;
            continue;
        }
        printf("PASS %s (%dx%d frame %dx%d colors=%d "
               "trans=%d lace=%d)\n",
               name, w, h, info.fw, info.fh, info.colors,
               info.trans, info.interlaced);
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
        gifdec_info info;
        if (fscanf(mf, "%127s %d", name, &want) != 2)
            break;
        snprintf(path, sizeof(path), "%s/%s.gif", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0) {
            printf("FAIL %s: input read\n", name);
            fail++;
            continue;
        }
        rc = gifdec_decode(filebuf, n, outpx,
                           GIFDEC_MAX_W * GIFDEC_MAX_H, &info);
        if (want >= 0 ? rc != want : rc == GIFDEC_OK) {
            printf("FAIL %s: rc=%d want %s%d\n",
                   name, rc, want >= 0 ? "" : "nonzero ",
                   want);
            fail++;
            continue;
        }
        printf("PASS %s (negative, rc=%d)\n", name, rc);
        pass++;
    }
    fclose(mf);
    printf("GIF HOST TEST pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
