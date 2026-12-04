/* png_test.c - host-side validation of pngdec.h (WEB-S2).
   Decodes every PNG listed in a manifest produced by
   tools/gen-png-tests.py and compares the RGB565 output
   pixel-for-pixel against the expected .u16 files (which
   the generator computed from the source pixels, and - for
   the two Pillow-written files - from Pillow's own decode).
   The guest kernel runs this exact decoder code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/pngdec.h"

static u8 filebuf[2 * 1024 * 1024];
static u16 outpx[PNGDEC_MAX_W * PNGDEC_MAX_H];
static u16 exppx[PNGDEC_MAX_W * PNGDEC_MAX_H];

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
    const char *dir = argc > 1 ? argv[1] : "state/web-s2/pngtests";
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
        pngdec_info info;
        if (fscanf(mf, "%127s %d %d", name, &w, &h) != 3)
            break;
        snprintf(path, sizeof(path), "%s/%s.png", dir, name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        snprintf(path, sizeof(path), "%s/%s.u16", dir, name);
        en = readfile(path, (u8 *)exppx, (int)sizeof(exppx));
        if (n < 0 || en != w * h * 2) {
            printf("FAIL %s: input read (png %d, u16 %d want %d)\n",
                   name, n, en, w * h * 2);
            fail++;
            continue;
        }
        rc = pngdec_decode(filebuf, n, outpx, w * h, &info);
        if (rc != PNGDEC_OK) {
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
        for (i = 0; i < w * h; i++) {
            if (outpx[i] != exppx[i])
                break;
        }
        if (i < w * h) {
            printf("FAIL %s: pixel %d (x=%d y=%d) got 0x%04x "
                   "want 0x%04x (ct=%d bd=%d crc_bad=%d "
                   "blocks=%d)\n",
                   name, i, i % w, i / w, outpx[i], exppx[i],
                   info.ct, info.bd, info.crc_bad, info.blocks);
            fail++;
            continue;
        }
        printf("PASS %s (%dx%d ct=%d bd=%d blocks=%d "
               "crc_bad=%d)\n",
               name, w, h, info.ct, info.bd, info.blocks,
               info.crc_bad);
        pass++;
    }
    fclose(mf);
    printf("PNG HOST TEST pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
