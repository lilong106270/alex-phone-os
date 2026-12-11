/* media_test.c - MEDIA-S1 host harness for mediadec.c.
   Usage: media_test <file> <out.raw> [out_rate]
   Decodes to mono s16 at out_rate (default: native rate),
   prints one MEDIA line with probe info + samples written.
   Compare against ffmpeg with state/media-s1/compare.py. */
#include <stdio.h>
#include <stdlib.h>
#include "../arm64-p1/mediadec.h"

int main(int argc, char **argv)
{
    FILE *f;
    long len;
    unsigned char *data;
    struct media_info info;
    short *out;
    int cap = 48000 * 130, n, rate;
    if (argc < 3) {
        fprintf(stderr, "usage: media_test file out.raw [rate]\n");
        return 2;
    }
    f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc(len);
    if (fread(data, 1, len, f) != (size_t)len)
        return 2;
    fclose(f);
    n = media_probe(data, (int)len, &info);
    if (n < 0) {
        printf("MEDIA probe-error %d\n", n);
        return 1;
    }
    rate = argc > 3 ? atoi(argv[3]) : info.rate;
    out = malloc(cap * sizeof(short));
    n = media_decode(data, (int)len, out, cap, rate, &info);
    printf("MEDIA fmt=%d rate=%d ch=%d dur_ms=%d frames=%d "
           "out_rate=%d samples=%d\n",
           info.fmt, info.rate, info.channels, info.dur_ms,
           info.frames, rate, n);
    if (n < 0)
        return 1;
    f = fopen(argv[2], "wb");
    fwrite(out, sizeof(short), n, f);
    fclose(f);
    return 0;
}
