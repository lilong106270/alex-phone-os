/* arith_dac_gen.c - JPEG-S2 host sample generator:
   arithmetic-coded JPEGs with NON-default DAC conditioning
   parameters, which cjpeg cannot emit. Reads a binary PPM
   (P6) or PGM (P5), encodes with libjpeg-turbo's
   arithmetic coder and caller-chosen conditioning values,
   so the guest decoder's DAC parsing and conditioning
   categories are exercised against a real encoder.

   Usage: arith_dac_gen in.ppm out.jpg quality sample
          L0 U0 K0 L1 U1 K1 [progressive]
   sample is 1x1, 2x1 or 2x2 (ignored for grayscale).
   Build: gcc -O2 -o arith_dac_gen tools/arith_dac_gen.c -ljpeg */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <jpeglib.h>

struct errmgr {
    struct jpeg_error_mgr pub;
    jmp_buf jb;
};

static void on_error(j_common_ptr cinfo)
{
    struct errmgr *e = (struct errmgr *)cinfo->err;
    (*cinfo->err->output_message)(cinfo);
    longjmp(e->jb, 1);
}

int main(int argc, char **argv)
{
    FILE *in, *out;
    char magic[3];
    int w, h, maxv, gray, i, y;
    unsigned char *pixels;
    struct jpeg_compress_struct cinfo;
    struct errmgr err;
    JSAMPROW row;

    if (argc < 11) {
        fprintf(stderr, "usage: %s in.ppm out.jpg quality "
                "sample L0 U0 K0 L1 U1 K1 [progressive]\n",
                argv[0]);
        return 1;
    }
    in = fopen(argv[1], "rb");
    if (!in || fscanf(in, "%2s %d %d %d", magic, &w, &h,
                      &maxv) != 4 || maxv != 255 ||
        (strcmp(magic, "P6") && strcmp(magic, "P5"))) {
        fprintf(stderr, "bad input %s\n", argv[1]);
        return 1;
    }
    gray = magic[1] == '5';
    fgetc(in); /* single whitespace after maxval */
    pixels = malloc((size_t)w * h * (gray ? 1 : 3));
    if (fread(pixels, 1, (size_t)w * h * (gray ? 1 : 3), in)
        != (size_t)w * h * (gray ? 1 : 3)) {
        fprintf(stderr, "short input\n");
        return 1;
    }
    fclose(in);
    out = fopen(argv[2], "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s\n", argv[2]);
        return 1;
    }
    cinfo.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = on_error;
    if (setjmp(err.jb))
        return 1;
    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, out);
    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = gray ? 1 : 3;
    cinfo.in_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, atoi(argv[3]), TRUE);
    if (!gray) {
        if (!strcmp(argv[4], "1x1")) {
            cinfo.comp_info[0].h_samp_factor = 1;
            cinfo.comp_info[0].v_samp_factor = 1;
        } else if (!strcmp(argv[4], "2x1")) {
            cinfo.comp_info[0].h_samp_factor = 2;
            cinfo.comp_info[0].v_samp_factor = 1;
        } else if (!strcmp(argv[4], "2x2")) {
            cinfo.comp_info[0].h_samp_factor = 2;
            cinfo.comp_info[0].v_samp_factor = 2;
        } else {
            fprintf(stderr, "bad sample %s\n", argv[4]);
            return 1;
        }
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
    }
    cinfo.arith_code = TRUE;
    for (i = 0; i < 2; i++) {
        cinfo.arith_dc_L[i] = (UINT8)atoi(argv[5 + i * 3]);
        cinfo.arith_dc_U[i] = (UINT8)atoi(argv[6 + i * 3]);
        cinfo.arith_ac_K[i] = (UINT8)atoi(argv[7 + i * 3]);
    }
    if (argc > 11 && !strcmp(argv[11], "progressive"))
        jpeg_simple_progression(&cinfo);
    jpeg_start_compress(&cinfo, TRUE);
    for (y = 0; y < h; y++) {
        row = pixels + (size_t)y * w * (gray ? 1 : 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    fclose(out);
    free(pixels);
    return 0;
}
