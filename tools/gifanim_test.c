/* gifanim_test.c - host-side validation of the
   multi-frame path in gifdec.h (GIFANIM-S1,
   gifdec_decode_frames). Every sample in the manifest
   from tools/gen-gifanim-tests.py is decoded frame by
   frame and compared PIXEL-EXACT against the Pillow
   seek-composited reference dumps (GIF is lossless, so
   no tolerance), and the per-frame metadata (clamped
   delay, disposal, rectangle) plus the NETSCAPE loop
   count are checked against the manifest. Negative
   samples must fail with the expected error code. The
   guest kernel runs this exact decoder code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/gifdec.h"

static u8 filebuf[4 * 1024 * 1024];
static u16 outpx[GIFDEC_MAX_FRAMES * GIFDEC_MAX_W *
                GIFDEC_MAX_H];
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

static int parse_ints(char *s, int *out, int max)
{
    int n = 0;
    char *save = NULL, *tok;
    for (tok = strtok_r(s, ",", &save); tok && n < max;
         tok = strtok_r(NULL, ",", &save))
        out[n++] = atoi(tok);
    return n;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1]
                               : "state/gifanim-s1/animtests";
    char path[1024], line[4096];
    FILE *mf;
    int pass = 0, fail = 0;
    /* metadata side table from the "name@" lines */
    static char meta_name[16][128];
    static int meta_disp[16][GIFDEC_MAX_FRAMES];
    static int meta_rect[16][GIFDEC_MAX_FRAMES][4];
    static int meta_n[16];
    int nmeta = 0;

    snprintf(path, sizeof(path), "%s/manifest.txt", dir);
    mf = fopen(path, "r");
    if (!mf) {
        fprintf(stderr, "no manifest at %s\n", path);
        return 1;
    }
    /* first pass: collect the @ metadata lines */
    while (fgets(line, sizeof(line), mf)) {
        char name[128], rest[3900];
        if (sscanf(line, "%127s %3900[^\n]", name,
                   rest) != 2)
            continue;
        if (!strchr(name, '@'))
            continue;
        name[strlen(name) - 1] = 0;
        {
            int mi = nmeta++, fi = 0;
            char *save = NULL, *grp;
            snprintf(meta_name[mi], 128, "%s", name);
            for (grp = strtok_r(rest, ";", &save); grp;
                 grp = strtok_r(NULL, ";", &save)) {
                int v[5];
                char tmp[256];
                snprintf(tmp, sizeof(tmp), "%s", grp);
                if (parse_ints(tmp, v, 5) == 5 &&
                    fi < GIFDEC_MAX_FRAMES) {
                    meta_disp[mi][fi] = v[0];
                    meta_rect[mi][fi][0] = v[1];
                    meta_rect[mi][fi][1] = v[2];
                    meta_rect[mi][fi][2] = v[3];
                    meta_rect[mi][fi][3] = v[4];
                    fi++;
                }
            }
            meta_n[mi] = fi;
        }
    }
    rewind(mf);
    while (fgets(line, sizeof(line), mf)) {
        char name[128], dstr[1024];
        int w, h, nf, loop, n, rc, k, i, bad;
        int delays[GIFDEC_MAX_FRAMES], nd = 0;
        gifdec_frame meta[GIFDEC_MAX_FRAMES];
        gifdec_info info;
        int got_nf = -1, got_loop = -2, mi = -1;
        if (sscanf(line, "%127s %d %d %d %d %1023s",
                   name, &w, &h, &nf, &loop, dstr) != 6)
            continue;
        if (strchr(name, '@'))
            continue;
        nd = parse_ints(dstr, delays, GIFDEC_MAX_FRAMES);
        for (i = 0; i < nmeta; i++)
            if (!strcmp(meta_name[i], name))
                mi = i;
        snprintf(path, sizeof(path), "%s/%s.gif", dir,
                 name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0 || mi < 0 || nd != nf) {
            printf("FAIL %s: setup (gif %d, meta %d, "
                   "delays %d want %d)\n",
                   name, n, mi, nd, nf);
            fail++;
            continue;
        }
        rc = gifdec_decode_frames(
            filebuf, n, outpx,
            GIFDEC_MAX_FRAMES * GIFDEC_MAX_W *
                GIFDEC_MAX_H,
            meta, GIFDEC_MAX_FRAMES, &info, &got_nf,
            &got_loop);
        if (rc != GIFDEC_OK) {
            printf("FAIL %s: decode_frames rc=%d\n",
                   name, rc);
            fail++;
            continue;
        }
        if (got_nf != nf || got_loop != loop ||
            info.w != w || info.h != h) {
            printf("FAIL %s: header nf=%d (want %d) "
                   "loop=%d (want %d) dims %dx%d "
                   "(want %dx%d)\n",
                   name, got_nf, nf, got_loop, loop,
                   info.w, info.h, w, h);
            fail++;
            continue;
        }
        bad = 0;
        for (k = 0; k < nf && !bad; k++) {
            if (meta[k].delay_ms != delays[k] ||
                meta[k].disposal != meta_disp[mi][k] ||
                meta[k].fx != meta_rect[mi][k][0] ||
                meta[k].fy != meta_rect[mi][k][1] ||
                meta[k].fw != meta_rect[mi][k][2] ||
                meta[k].fh != meta_rect[mi][k][3]) {
                printf("FAIL %s: frame %d meta delay=%d "
                       "(want %d) disp=%d (want %d) "
                       "rect %d,%d %dx%d (want "
                       "%d,%d %dx%d)\n",
                       name, k, meta[k].delay_ms,
                       delays[k], meta[k].disposal,
                       meta_disp[mi][k], meta[k].fx,
                       meta[k].fy, meta[k].fw,
                       meta[k].fh, meta_rect[mi][k][0],
                       meta_rect[mi][k][1],
                       meta_rect[mi][k][2],
                       meta_rect[mi][k][3]);
                bad = 1;
                break;
            }
            snprintf(path, sizeof(path), "%s/%s.f%d.u16",
                     dir, name, k);
            if (readfile(path, (u8 *)refpx, w * h * 2) !=
                w * h * 2) {
                printf("FAIL %s: frame %d ref read\n",
                       name, k);
                bad = 1;
                break;
            }
            for (i = 0; i < w * h; i++)
                if (outpx[k * w * h + i] != refpx[i]) {
                    printf("FAIL %s: frame %d pixel %d "
                           "(x=%d y=%d) got 0x%04x want "
                           "0x%04x\n",
                           name, k, i, i % w, i / w,
                           outpx[k * w * h + i],
                           refpx[i]);
                    bad = 1;
                    break;
                }
        }
        if (bad) {
            fail++;
            continue;
        }
        printf("PASS %s (%dx%d, %d frames, loop=%d)\n",
               name, w, h, nf, loop);
        pass++;
    }
    fclose(mf);

    snprintf(path, sizeof(path), "%s/negatives.txt", dir);
    mf = fopen(path, "r");
    if (!mf) {
        fprintf(stderr, "no negatives at %s\n", path);
        return 1;
    }
    while (fgets(line, sizeof(line), mf)) {
        char name[128];
        int want, n, rc, got_nf = -1, got_loop = -2;
        gifdec_frame meta[GIFDEC_MAX_FRAMES];
        gifdec_info info;
        if (sscanf(line, "%127s %d", name, &want) != 2)
            continue;
        snprintf(path, sizeof(path), "%s/%s.gif", dir,
                 name);
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0) {
            printf("FAIL %s: input read\n", name);
            fail++;
            continue;
        }
        rc = gifdec_decode_frames(
            filebuf, n, outpx,
            GIFDEC_MAX_FRAMES * GIFDEC_MAX_W *
                GIFDEC_MAX_H,
            meta, GIFDEC_MAX_FRAMES, &info, &got_nf,
            &got_loop);
        if (rc != want) {
            printf("FAIL %s: rc=%d want %d (nframes=%d)\n",
                   name, rc, want, got_nf);
            fail++;
            continue;
        }
        printf("PASS %s (negative, rc=%d, nframes=%d)\n",
               name, rc, got_nf);
        pass++;
    }
    fclose(mf);
    printf("GIFANIM HOST TEST pass=%d fail=%d\n", pass,
           fail);
    return fail ? 1 : 0;
}
