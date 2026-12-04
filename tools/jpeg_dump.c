/* jpeg_dump.c - host-side pixel oracle for MAP-S5.
   Decodes one JPEG with the *same* jpegdec.h the guest runs
   and writes the raw RGB565 pixels (little-endian u16,
   row-major) to an output file; prints "W H" on stdout.
   ui-drive's sattiles mode compares the guest's screen
   against this dump of the same upstream tile, so both
   sides of the comparison execute bit-identical decoder
   code (the png_dump.c pattern, JPEG twin).

   Usage: jpeg_dump <in.jpg> <out.u16> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

#include "../arm64-p1/jpegdec.h"

static u8 filebuf[2 * 1024 * 1024];
static u16 outpx[JPEGDEC_MAX_W * JPEGDEC_MAX_H];

int main(int argc, char **argv)
{
    FILE *f;
    int n, rc;
    jpegdec_info info;
    if (argc != 3) {
        fprintf(stderr, "usage: jpeg_dump <in.jpg> <out.u16>\n");
        return 2;
    }
    f = fopen(argv[1], "rb");
    if (!f) {
        perror(argv[1]);
        return 2;
    }
    n = (int)fread(filebuf, 1, sizeof(filebuf), f);
    fclose(f);
    rc = jpegdec_decode(filebuf, n, outpx,
                        JPEGDEC_MAX_W * JPEGDEC_MAX_H, &info);
    if (rc != JPEGDEC_OK) {
        fprintf(stderr, "jpegdec rc=%d\n", rc);
        return 1;
    }
    f = fopen(argv[2], "wb");
    if (!f) {
        perror(argv[2]);
        return 2;
    }
    fwrite(outpx, 2, (size_t)(info.w * info.h), f);
    fclose(f);
    printf("%d %d\n", info.w, info.h);
    return 0;
}
