/* vpx_enc.c - one-off fixture encoder: encode one
   I420 frame as a VP8 keyframe with a chosen token
   partition count, using the system libvpx (libwebp's
   still encoder will not emit multi-partition files).
   The raw frame packet is written out; the caller wraps
   it into a RIFF/WEBP container.
   Usage: vpx_enc in.yuv w h token_parts_log2 out.frame */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vpx/vpx_encoder.h"
#include "vpx/vp8cx.h"

int main(int argc, char **argv)
{
    FILE *f;
    vpx_codec_ctx_t ctx;
    vpx_codec_enc_cfg_t cfg;
    vpx_image_t img;
    vpx_codec_iter_t iter = NULL;
    const vpx_codec_cx_pkt_t *pkt;
    int w, h, got = 0;
    long ysize, uvsize;
    uint8_t *buf;
    if (argc != 6) {
        fprintf(stderr, "usage: vpx_enc in.yuv w h tp out\n");
        return 2;
    }
    w = atoi(argv[2]);
    h = atoi(argv[3]);
    ysize = (long)w * h;
    uvsize = (long)((w + 1) / 2) * ((h + 1) / 2);
    buf = malloc(ysize + 2 * uvsize);
    f = fopen(argv[1], "rb");
    if (!f)
        return 1;
    if (fread(buf, 1, ysize + 2 * uvsize, f) !=
        (size_t)(ysize + 2 * uvsize)) {
        fprintf(stderr, "short yuv\n");
        return 1;
    }
    fclose(f);
    if (vpx_codec_enc_config_default(vpx_codec_vp8_cx(),
                                     &cfg, 0))
        return 1;
    cfg.g_w = w;
    cfg.g_h = h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 30;
    cfg.rc_target_bitrate = 800;
    cfg.g_lag_in_frames = 0;
    if (vpx_codec_enc_init(&ctx, vpx_codec_vp8_cx(), &cfg,
                           0))
        return 1;
    if (vpx_codec_control(&ctx, VP8E_SET_TOKEN_PARTITIONS,
                          atoi(argv[4])) != VPX_CODEC_OK) {
        fprintf(stderr, "set token partitions failed\n");
        return 1;
    }
    if (!vpx_img_alloc(&img, VPX_IMG_FMT_I420, w, h, 1))
        return 1;
    memcpy(img.planes[0], buf, ysize);
    memcpy(img.planes[1], buf + ysize, uvsize);
    memcpy(img.planes[2], buf + ysize + uvsize, uvsize);
    if (vpx_codec_encode(&ctx, &img, 0, 1, 0,
                         VPX_DL_GOOD_QUALITY) != VPX_CODEC_OK) {
        fprintf(stderr, "encode failed: %s\n",
                vpx_codec_error(&ctx));
        return 1;
    }
    while ((pkt = vpx_codec_get_cx_data(&ctx, &iter))) {
        if (pkt->kind == VPX_CODEC_CX_FRAME_PKT) {
            f = fopen(argv[5], "wb");
            fwrite(pkt->data.frame.buf, 1,
                   pkt->data.frame.sz, f);
            fclose(f);
            printf("frame %zu bytes key=%d\n",
                   pkt->data.frame.sz,
                   !!(pkt->data.frame.flags & VPX_FRAME_IS_KEY));
            got = 1;
        }
    }
    vpx_img_free(&img);
    vpx_codec_destroy(&ctx);
    return got ? 0 : 1;
}
