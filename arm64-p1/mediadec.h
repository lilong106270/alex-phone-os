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
 *   MP3  MPEG-1/2/2.5 Layer III, full decode: Huffman,
 *        requantize, joint stereo (MS + intensity), alias
 *        reduction, IMDCT (long/short/mixed), polyphase
 *        synthesis. CBR and VBR, bit reservoir, ID3v2
 *        skipped, CRC ignored (not verified). LSF
 *        (MPEG-2/2.5, 8-24 kHz) added MEDIA-S2: 576
 *        samples/frame, 9-bit scalefac_compress group
 *        scalefactors, intensity positions 0..30
 *        (31 = illegal). Layer I/II refused.
 *   Opus Ogg-Opus (.opus): RFC 6716 SILK + CELT +
 *        hybrid, all configs/frame durations, mono and
 *        stereo (downmixed). OPUS-S1; decoder in
 *        opusdec.c + opus_silk.c + opus_celt.c, same
 *        float TU group.
 *   Vorbis Ogg-Vorbis: Vorbis I full decode (codebooks,
 *        floor 0/1, residue 0/1/2, coupling, IMDCT),
 *        up to 8 channels downmixed. VORBIS-S1;
 *        decoder in vorbisdec.c, same float TU group.
 *   FLAC native FLAC and Ogg-FLAC: full decode
 *        (constant/verbatim/fixed/LPC subframes,
 *        Rice residual incl. escape partitions,
 *        wasted bits, channel decorrelation; frame
 *        CRC-8/CRC-16 verified). FLAC-S1; decoder
 *        in flacdec.c, same float TU group.
 *   AAC  MPEG-4/MPEG-2 AAC-LC: ADTS and MP4/M4A
 *        containers, SCE/CPE/LFE/PCE, Huffman
 *        codebooks 1..11, M/S + intensity stereo,
 *        PNS, TNS, pulse, sine/KBD windows.
 *        AAC-S1; decoder in aacdec.c, same float
 *        TU group. HE-AAC v1/v2 (SBR/PS) added AAC-S2;
 *        Main/SSR/LTP refused.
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
#define MEDIA_FMT_OPUS 3
#define MEDIA_FMT_VORBIS 4
#define MEDIA_FMT_FLAC 5
#define MEDIA_FMT_AAC 6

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

/* MEDIA-S3: prefix form for progressive download.
   The input may be a truncated prefix of the full
   source: complete frames decode, a truncated tail
   frame is dropped instead of failing the whole
   decode (FLAC/M4A needed this; MP3/ADTS/Ogg/WAV
   already behaved so - host-measured 2026-12-15).
   info.dur_ms still reports the container duration
   when headers carry it, else the prefix span.
   Whole-file corruption semantics of media_decode
   are unchanged. */
int media_decode_partial(const unsigned char *data,
                         int len, short *out, int cap,
                         int out_rate,
                         struct media_info *info);
int media_decode_flac_partial(const unsigned char *data,
                              int len, short *out,
                              int cap, int out_rate,
                              struct media_info *info);
int media_decode_aac_partial(const unsigned char *data,
                             int len, short *out,
                             int cap, int out_rate,
                             struct media_info *info);

/* OPUS-S1: decode a bare Opus packet sequence (the
   WebM audio track form). pkts index into src; the
   layout matches webmdec.h's struct webm_frame so
   ui.c can pass its audio frame table directly.
   channels/preskip/gain_q8 come from the OpusHead in
   CodecPrivate (gain in Q7.8 dB, 0 = unity); packets
   are placed by time_ms (gaps padded with silence,
   overlaps trimmed), preskip samples at 48 kHz are
   discarded from the head. Same output contract as
   media_decode. */
struct media_pkt {
    unsigned int off, len;
    int time_ms;
    int key;
};
int media_decode_opus_packets(const unsigned char *src,
                              const struct media_pkt *pkts,
                              int npkts, int channels,
                              int preskip, int gain_q8,
                              short *out, int cap,
                              int out_rate,
                              struct media_info *info);

/* Ogg-Opus whole-file entry (media_decode dispatch);
   out == NULL probes only. */
int media_decode_opus_ogg(const unsigned char *data,
                          int len, short *out, int cap,
                          int out_rate,
                          struct media_info *info);

/* VORBIS-S1: Ogg-Vorbis whole-file entry
   (media_decode dispatch); out == NULL probes. */
int media_decode_vorbis_ogg(const unsigned char *data,
                            int len, short *out, int cap,
                            int out_rate,
                            struct media_info *info);

/* VORBIS-S1: bare Vorbis packet sequence (the WebM
   A_VORBIS track form). pkts index into src (layout
   matches webmdec.h struct webm_frame); priv is the
   CodecPrivate Xiph-laced header block. Packets are
   placed by time_ms like the Opus track. Same output
   contract as media_decode. */
int media_decode_vorbis_packets(const unsigned char *src,
                                const struct media_pkt *pkts,
                                int npkts,
                                const unsigned char *priv,
                                int priv_len,
                                short *out, int cap,
                                int out_rate,
                                struct media_info *info);

/* FLAC-S1: native FLAC / Ogg-FLAC whole-file entry
   (media_decode dispatch); out == NULL probes. */
int media_decode_flac(const unsigned char *data,
                      int len, short *out, int cap,
                      int out_rate,
                      struct media_info *info);

/* AAC-S1: AAC-LC (ADTS / MP4-M4A) whole-file entry
   (media_decode dispatch); out == NULL probes. */
int media_decode_aac(const unsigned char *data,
                     int len, short *out, int cap,
                     int out_rate,
                     struct media_info *info);

/* VIDEO-S2: bare AAC packet sequence (the MP4
   audio track form). pkts index into src (layout
   matches mp4dec.h struct mp4_frame); asc is the
   AudioSpecificConfig from the esds
   DecoderSpecificInfo. Packets decode in order
   (AAC has no reorder); priming samples are not
   trimmed (AAC-S1 precedent). Same output
   contract as media_decode. */
int media_decode_aac_packets(const unsigned char *src,
                             const struct media_pkt *pkts,
                             int npkts,
                             const unsigned char *asc,
                             int asc_len,
                             short *out, int cap,
                             int out_rate,
                             struct media_info *info);

#endif /* MEDIADEC_H */
