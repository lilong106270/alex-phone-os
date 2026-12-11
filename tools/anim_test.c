/* anim_test.c - host-side validation of ANIM-S1
   (APNG in pngdec.h + animated WebP in webpdec.h).
   Decodes every sample in manifest.txt through the
   frames_rgba entries and grades composited frames
   against the reference dumps from
   tools/gen-anim-tests.py:
   - kind A (APNG): every channel EXACT (spec
     compositor reference);
   - kind W (WebP): tol 0 exact, tol 1 per-channel
     max <= 1 (libwebp semi-over-semi rounding),
     tol 2 lossy envelope (mae <= 0.01, max <= 10);
   - kind S/T (still PNG/WebP): frames entry must
     report nf=1, not animated.
   Frame count, loop, dimensions and per-frame delays
   are asserted for every sample. Negatives must fail
   with the expected code (10 = over budget, with the
   true frame count; -1 = any nonzero). The guest
   kernel runs this exact decoder code.

   Usage: anim_test [dir] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/pngdec.h"
#include "../arm64-p1/webpdec.h"

static u8 filebuf[4 * 1024 * 1024];
static u32 outpx[4 * 1024 * 1024];
static u8 refpx[16 * 1024 * 1024];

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
                               : "state/anim-s1/animtests";
    char path[1024], line[1024];
    FILE *mf;
    int pass = 0, fail = 0;

    snprintf(path, sizeof(path), "%s/manifest.txt", dir);
    mf = fopen(path, "r");
    if (!mf) {
        fprintf(stderr, "no manifest at %s\n", path);
        return 1;
    }
    while (fgets(line, sizeof(line), mf)) {
        char kind, name[128], delays[512];
        int w, h, nf, loop, tol, n, rc, onf = 0, oloop = 0;
        int i, ok = 1, maxd = 0;
        double mae = 0;
        if (sscanf(line, " %c %127s %d %d %d %d %511s %d",
                   &kind, name, &w, &h, &nf, &loop,
                   delays, &tol) != 8)
            continue;
        snprintf(path, sizeof(path), "%s/%s.%s", dir, name,
                 (kind == 'A' || kind == 'S') ? "png" : "webp");
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (n < 0) {
            printf("FAIL %s (missing file)\n", name);
            fail++;
            continue;
        }
        if (kind == 'A' || kind == 'S') {
            pngdec_frame meta[PNGDEC_MAX_FRAMES];
            pngdec_info info;
            rc = pngdec_decode_frames_rgba(
                filebuf, n, outpx, 4 * 1024 * 1024, meta,
                PNGDEC_MAX_FRAMES, &info, &onf, &oloop);
            if (rc != 0 || onf != nf || oloop != loop ||
                (kind == 'A' &&
                 (info.w != w || info.h != h)) ||
                info.animated != (kind == 'A'))
                ok = 0;
            if (ok && kind == 'A') {
                char *p = delays;
                for (i = 0; i < nf; i++) {
                    int want = strtol(p, &p, 10);
                    if (*p == ',')
                        p++;
                    if (meta[i].delay_ms != want)
                        ok = 0;
                }
            }
        } else {
            webpdec_frame meta[WEBPDEC_MAX_FRAMES];
            webpdec_info info;
            rc = webpdec_decode_frames_rgba(
                filebuf, n, outpx, 4 * 1024 * 1024, meta,
                WEBPDEC_MAX_FRAMES, &info, &onf, &oloop);
            if (rc != 0 || onf != nf || oloop != loop ||
                (kind == 'W' &&
                 (info.w != w || info.h != h)) ||
                info.animated != (kind == 'W'))
                ok = 0;
            if (ok && kind == 'W') {
                char *p = delays;
                for (i = 0; i < nf; i++) {
                    int want = strtol(p, &p, 10);
                    if (*p == ',')
                        p++;
                    if (meta[i].delay_ms != want)
                        ok = 0;
                }
            }
        }
        if (ok && (kind == 'A' || kind == 'W')) {
            int rn, total = nf * w * h;
            snprintf(path, sizeof(path), "%s/%s.rgba",
                     dir, name);
            rn = readfile(path, refpx, (int)sizeof(refpx));
            if (rn != total * 4) {
                ok = 0;
            } else {
                long sum = 0;
                for (i = 0; i < total; i++) {
                    u32 p = outpx[i];
                    int got[4], k;
                    got[0] = (int)((p >> 16) & 0xFF);
                    got[1] = (int)((p >> 8) & 0xFF);
                    got[2] = (int)(p & 0xFF);
                    got[3] = (int)(p >> 24);
                    for (k = 0; k < 4; k++) {
                        int d = got[k] - refpx[i * 4 + k];
                        if (d < 0)
                            d = -d;
                        if (d > maxd)
                            maxd = d;
                        sum += d;
                    }
                }
                mae = (double)sum / (total * 4);
                if (tol == 0 && maxd != 0)
                    ok = 0;
                if (tol == 1 && maxd > 1)
                    ok = 0;
                if (tol == 2 && (maxd > 10 || mae > 0.01))
                    ok = 0;
            }
        }
        printf("%s %s rc=%d nf=%d loop=%d maxd=%d mae=%.4f\n",
               ok ? "PASS" : "FAIL", name, rc, onf, oloop,
               maxd, mae);
        if (ok)
            pass++;
        else
            fail++;
    }
    fclose(mf);

    snprintf(path, sizeof(path), "%s/negatives.txt", dir);
    mf = fopen(path, "r");
    if (!mf) {
        fprintf(stderr, "no negatives at %s\n", path);
        return 1;
    }
    while (fgets(line, sizeof(line), mf)) {
        char name[128], fmt;
        int want_rc, want_nf, n, rc, onf = 0, oloop = 0, ok;
        if (sscanf(line, "%127s %c %d %d", name, &fmt,
                   &want_rc, &want_nf) != 4)
            continue;
        snprintf(path, sizeof(path), "%s/%s.%s", dir, name,
                 fmt == 'A' ? "png" : "webp");
        n = readfile(path, filebuf, (int)sizeof(filebuf));
        if (fmt == 'A') {
            pngdec_frame meta[PNGDEC_MAX_FRAMES];
            pngdec_info info;
            rc = pngdec_decode_frames_rgba(
                filebuf, n, outpx, 1024 * 1024, meta,
                PNGDEC_MAX_FRAMES, &info, &onf, &oloop);
        } else {
            webpdec_frame meta[WEBPDEC_MAX_FRAMES];
            webpdec_info info;
            rc = webpdec_decode_frames_rgba(
                filebuf, n, outpx, 1024 * 1024, meta,
                WEBPDEC_MAX_FRAMES, &info, &onf, &oloop);
        }
        ok = want_rc < 0 ? rc != 0
                         : rc == want_rc && onf == want_nf;
        printf("%s %s rc=%d (want %d) nf=%d (want %d)\n",
               ok ? "PASS" : "FAIL", name, rc, want_rc,
               onf, want_nf);
        if (ok)
            pass++;
        else
            fail++;
    }
    fclose(mf);
    printf("ANIM HOST %d pass %d fail\n", pass, fail);
    return fail ? 1 : 0;
}
