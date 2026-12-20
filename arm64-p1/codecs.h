/* codecs.h - CODECS-S1: WebCodecs host bridge.
 *
 * Plain-C surface between codecs.c (the JS API, float
 * group) and ui.c (owner of the video/image decoder
 * cores, integer-only).  VideoDecoder instances BORROW
 * one of the two <video> slots' decoder instances: the
 * cores are huge (AV1 ~21 MiB, HEVC ~23 MiB of BSS per
 * instance) and the JS arena is 16 MiB, so per-decoder
 * allocation is not possible on this guest.  Stated
 * caps: at most 2 concurrent VideoDecoders, and a slot
 * held by a live <video> element is unavailable.
 *
 * Frames are delivered as RGB565 (the cores' native
 * output); codecs.c expands to RGBA8888 for VideoFrame.
 * pts is milliseconds (the cores' pts_ms convention);
 * codecs.c converts to/from WebCodecs microseconds.
 */
#ifndef CODECS_H
#define CODECS_H

#define CD_VP8 1
#define CD_VP9 2
#define CD_AV1 3
#define CD_H264 4
#define CD_HEVC 5

typedef void (*cd_frame_cb)(void *arg,
                            const unsigned short *rgb565,
                            int stride_px, int w, int h,
                            int pts_ms);

/* Claim a borrowed decoder instance for kind.
   Returns slot 0/1, or -1 when both slots are taken
   (by codecs or by live <video> elements).  The
   instance is reset on claim. */
int cd_vdec_claim(int kind);
void cd_vdec_release(int kind, int slot);

/* Apply description/extradata (avcC/hvcC/AV1 config
   record; ignored for VP8/VP9).  Returns the NAL
   length size for H.264/HEVC (0 = Annex B / none),
   0 for the others, negative on a bad record. */
int cd_vdec_configure(int kind, int slot,
                      const unsigned char *extra, int len,
                      int length_size_hint);

/* Decode one chunk.  Visible frames go to cb in
   presentation order.  Returns 0 or a negative core
   error.  length_size 0 = Annex B (H.264/HEVC). */
int cd_vdec_decode(int kind, int slot,
                   const unsigned char *data, int len,
                   int length_size, int pts_ms,
                   cd_frame_cb cb, void *arg);

/* Drain the reorder buffer (H.264/HEVC); other kinds
   have nothing buffered.  Returns 0 or negative. */
int cd_vdec_flush(int kind, int slot,
                  cd_frame_cb cb, void *arg);

/* Reset to needing a key frame (instance kept). */
void cd_vdec_reset(int kind, int slot);

/* ImageDecoder bridge: decode a whole image file
   (PNG/APNG/JPEG/GIF/WebP by magic) into caller RGBA
   (cap_px pixels per frame, max_frames frames).
   meta delays in ms per frame.  Returns 0 and fills
   w/h/nframes/loop (-1 = loop forever/absent), or
   negative: -1 unknown, -2 unsupported, -3 corrupt,
   -4 over cap. */
int cd_img_decode(const unsigned char *data, int len,
                  unsigned int *rgba, int cap_px,
                  int max_frames, int *delays_ms,
                  int *w, int *h, int *nframes,
                  int *loop);

#endif /* CODECS_H */
