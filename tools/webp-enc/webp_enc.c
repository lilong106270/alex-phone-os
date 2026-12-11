/* webp_enc.c - one-off fixture encoder: encode raw
   RGB888 with an explicit VP8 loop-filter type, using
   the system libwebp (Pillow's encoder will not choose
   the strong/complex filter for photo-size images).
   Usage: webp_enc in.rgb w h quality filter_type out.webp
   filter_type: 0 = simple, 1 = strong (libwebp config
   semantics; the caller verifies the bitstream). */
#include <stdio.h>
#include <stdlib.h>
#include "encode.h"

int main(int argc, char **argv)
{
    FILE *f;
    long n;
    uint8_t *rgb, *out;
    size_t out_size;
    WebPConfig config;
    WebPPicture pic;
    WebPMemoryWriter writer;
    int w, h, rc;
    if (argc != 7 && argc != 9) {
        fprintf(stderr, "usage: webp_enc in.rgb w h q ftype out [parts_log2 sharp]\n");
        return 2;
    }
    w = atoi(argv[2]);
    h = atoi(argv[3]);
    f = fopen(argv[1], "rb");
    if (!f)
        return 1;
    rgb = malloc((size_t)w * h * 3);
    n = (long)fread(rgb, 1, (size_t)w * h * 3, f);
    fclose(f);
    if (n != (long)w * h * 3) {
        fprintf(stderr, "short rgb\n");
        return 1;
    }
    if (!WebPConfigInit(&config))
        return 1;
    config.quality = (float)atof(argv[4]);
    config.method = 4;
    config.filter_type = atoi(argv[5]);
    config.segments = 4;
    config.partitions = argc > 8 ? atoi(argv[7]) : 0;
    config.filter_sharpness = argc > 8 ? atoi(argv[8]) : 0;
    if (!WebPValidateConfig(&config))
        return 1;
    if (!WebPPictureInit(&pic))
        return 1;
    pic.width = w;
    pic.height = h;
    pic.use_argb = 0;
    if (!WebPPictureImportRGB(&pic, rgb, w * 3))
        return 1;
    WebPMemoryWriterInit(&writer);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &writer;
    rc = WebPEncode(&config, &pic);
    WebPPictureFree(&pic);
    if (!rc) {
        fprintf(stderr, "encode failed err=%d\n", pic.error_code);
        return 1;
    }
    out = writer.mem;
    out_size = writer.size;
    f = fopen(argv[6], "wb");
    if (!f)
        return 1;
    fwrite(out, 1, out_size, f);
    fclose(f);
    printf("wrote %s %zu bytes\n", argv[6], out_size);
    return 0;
}
