/* mediadec.h - MEDIA-S1: <audio> source decoding.
 *
 * Decodes a whole in-memory audio file to mono s16 PCM at a
 * requested sample rate (the guest asks for 8000, the
 * virtio-snd pipeline rate; the host test asks for the
 * native rate to compare against ffmpeg).
 *
 * Formats, stated scope:
 *   WAV  RIFF/WAVE, PCM integer 8/16/24/32-bit, IEEE float
 *        32/64-bit, A-law/mu-law, WAVE_FORMAT_EXTENSIBLE
 *        wrapping any of those; any channel count (downmixed
 *        by averaging), any sample rate.
 *   MP3  MPEG-1 Layer III, full decode: Huffman, requantize,
 *        joint stereo (MS + intensity), alias reduction,
 *        IMDCT (long/short/mixed), polyphase synthesis.
 *        CBR and VBR, bit reservoir, ID3v2 skipped, CRC
 *        ignored (not verified). MPEG-2/2.5 (LSF) frames
 *        are refused with MEDIA_EUNSUPPORTED - stated, not
 *        silently misdecoded.
 *   OGG/Opus/AAC/FLAC and everything else: refused.
 *
 * This file is compiled WITHOUT -mgeneral-regs-only (the
 * QuickJS group's flags): ui.c itself is integer-only, so
 * the float decoder lives here and ui.c calls it through
 * this header. Only BUILD_UI builds it.
 */
#ifndef MEDIADEC_H
#define MEDIADEC_H

#define MEDIA_FMT_WAV 1
#define MEDIA_FMT_MP3 2

#define MEDIA_EUNKNOWN (-1)     /* not a recognised format */
#define MEDIA_EUNSUPPORTED (-2) /* recognised, out of scope */
#define MEDIA_ECORRUPT (-3)     /* recognised, broken */

struct media_info {
    int fmt;        /* MEDIA_FMT_* */
    int rate;       /* native sample rate */
    int channels;   /* native channel count */
    int dur_ms;     /* full duration, from headers/frame scan */
    int frames;     /* native-rate samples per channel, full */
};

/* Identify + measure without decoding. Returns 0 or MEDIA_E*. */
int media_probe(const unsigned char *data, int len,
                struct media_info *info);

/* Decode to mono s16 at out_rate, at most cap samples.
   Returns samples written (>= 0) or MEDIA_E*. info (if
   non-NULL) is filled as in media_probe; when the decoded
   output is truncated by cap, info still reports the full
   duration. Resampling is a box-average decimator when
   downsampling (cheap anti-alias) and linear interpolation
   when upsampling. */
int media_decode(const unsigned char *data, int len,
                 short *out, int cap, int out_rate,
                 struct media_info *info);

#endif /* MEDIADEC_H */
