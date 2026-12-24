/* encoder.h - ENCODER-S1: WebCodecs encoder cores.
 *
 * Real (lossy) encoders, written as the inverse of this
 * guest's own decoder cores, stated scope:
 *   - H.264 Baseline intra-only CAVLC (every frame is an
 *     I picture; IDR on keyframe request, non-IDR I for
 *     delta chunks; deblocking disabled in the stream).
 *     Even width/height, up to 640x480.
 *   - VP8 intra-only (DC_PRED 16x16 luma / DC 8x8
 *     chroma, loop filter level 0, one token partition,
 *     default coefficient probabilities).  Any width /
 *     height up to 640x480.
 *   - AAC-LC (long sine windows only, no TNS/PNS/MS/
 *     intensity; simplified scalefactor search, no
 *     psychoacoustic model).  Mono/stereo, sample rates
 *     in the AAC table.
 *   - Opus CELT-only mono 48 kHz 20 ms fullband
 *     (config 31), intra energy prediction every frame,
 *     no SILK, no hybrid, no stereo.
 * Bitrate is honoured only coarsely (quantizer / packet
 * size mapping), not exact rate control - stated.
 * Compiled in the BUILD_UI float group only. */
#ifndef ENCODER_H
#define ENCODER_H

#define ENC_VP8 1
#define ENC_AVC 2
#define ENC_OPUS 1
#define ENC_AAC 2

struct enc_video {
    int kind;          /* ENC_VP8 / ENC_AVC */
    int w, h;          /* display size */
    int qp;            /* H.264 QP 12..44 */
    int vq;            /* VP8 quantizer index 0..127 */
    int frame_num;     /* H.264 frame_num counter */
    int idr_id;
    int started;       /* a frame was encoded */
    unsigned char *y;  /* recon planes, coded size */
    unsigned char *u;
    unsigned char *v;
    unsigned char *nz; /* H.264 nz map: mb * 24 */
};

struct enc_audio {
    int kind;          /* ENC_OPUS / ENC_AAC */
    int rate, channels;
    int bitrate;
    float prev[2][1024]; /* AAC MDCT history */
    short opus_pend[960]; /* CELT pending frame (the
                             analysis MDCT needs 120
                             samples of lookahead, so
                             output lags input by one
                             frame; flush pads zeros) */
    int opus_have;
    float preemph;     /* CELT preemphasis memory */
    unsigned seed;     /* CELT folding LCG seed */
    int started;
};

/* Configure (allocates recon planes).  Returns 0 or -1. */
int enc_video_init(struct enc_video *e, int kind, int w,
                   int h, int bitrate, double framerate);
void enc_video_free(struct enc_video *e);
/* Encode one RGBA8888 frame (w*h*4).  annexb only
   matters for AVC.  On success *out_len bytes are in out
   (cap bytes), *is_key set; desc/desc_len receive the
   avcC description for AVC avc-format keyframes (else
   *desc_len = 0).  Returns 0 or negative. */
int enc_video_frame(struct enc_video *e,
                    const unsigned char *rgba, int key,
                    int annexb, unsigned char *out,
                    int cap, int *out_len, int *is_key,
                    unsigned char *desc, int *desc_len);

int enc_audio_init(struct enc_audio *e, int kind, int rate,
                   int channels, int bitrate);
/* AAC: frames must be 1024; Opus: 960 (48 kHz mono).
   pcm is interleaved s16.  desc receives the
   AudioSpecificConfig (AAC) or OpusHead (Opus) on the
   first frame, *desc_len = 0 afterwards. */
int enc_audio_frame(struct enc_audio *e, const short *pcm,
                    int frames, unsigned char *out,
                    int cap, int *out_len,
                    unsigned char *desc, int *desc_len);
/* AAC sample-rate index, -1 when not in the table. */
int enc_aac_rate_index(int rate);
/* Opus only: emit the pending frame with zero
   lookahead.  *out_len = 0 when nothing is pending.
   AAC: always *out_len = 0. */
int enc_audio_flush(struct enc_audio *e,
                    unsigned char *out, int cap,
                    int *out_len, unsigned char *desc,
                    int *desc_len);

#endif /* ENCODER_H */
