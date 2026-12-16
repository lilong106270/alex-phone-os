/* webmdec.h - WebM (EBML/Matroska subset) demuxer for
 * VIDEO-S1. Integer-only, freestanding-friendly (no
 * malloc, no libc beyond the caller's types): the
 * caller supplies the whole source (the media element
 * fetches it whole, like <audio>) and a frame index
 * table; this header walks EBML elements and records
 * every VP8 video frame's offset/length/timestamp.
 *
 * Scope, stated: DocType "webm" or "matroska";
 * Segment/Info (TimestampScale, Duration), Tracks
 * (TrackNumber/Type/CodecID, Video PixelWidth/Height),
 * Cluster (Timestamp, SimpleBlock, BlockGroup>Block).
 * Block lacing: none, Xiph, fixed-size and EBML lace
 * are all split. The video track must be V_VP8,
 * V_VP9 (VIDEO-S3) or V_AV1 (VIDEO-S4, its
 * CodecPrivate - the AV1CodecConfigurationRecord -
 * located via video_priv_off/len) -
 * V_MPEG4/ISO/AVC and anything else is refused
 * (-2), never misdecoded. OPUS-S1: an A_OPUS audio
 * track's packets are indexed into a second table
 * (webm_parse_av) with the OpusHead from CodecPrivate
 * parsed into the info, so <video> plays with sound.
 * VORBIS-S1: an A_VORBIS track is indexed the same
 * way, its CodecPrivate (Xiph-laced header packets)
 * located via audio_priv_off/len. The first
 * supported audio track (vorbis or opus) wins;
 * later audio tracks are ignored. Other audio
 * codecs are reported (audio_codec=3) but not
 * indexed (silent, stated).
 * Cues/SeekHead/Tags/Chapters/Attachments are skipped.
 * Unknown-size Segment/Cluster (the streaming muxer
 * form) is handled by scanning to the parent's end.
 *
 * Errors: 0 ok; -1 not EBML/WebM; -2 no VP8/VP9/AV1
 * track;
 * -3 truncated / malformed; -4 frame table full
 * (frames beyond the cap are dropped, info.nframes
 * still reports the stored count; duration is then
 * the capped span). */
#ifndef WEBMDEC_H
#define WEBMDEC_H

#ifndef WEBMDEC_U8
typedef unsigned char webm_u8;
typedef unsigned int webm_u32;
typedef unsigned long long webm_u64;
#define WEBMDEC_U8
#endif

/* MEDIA-S3: caps raised for streamed sources
   (600 -> 1800 frames = 120 s at 15 fps,
   1500 -> 6000 audio packets) */
#define WEBM_MAXFRAMES 1800
#define WEBM_MAXAFRAMES 6000

struct webm_frame {
    webm_u32 off;  /* byte offset into the source */
    webm_u32 len;  /* frame byte length */
    int time_ms;   /* presentation timestamp, ms */
    int key;       /* block keyframe flag */
};

struct webm_info {
    int w, h;        /* PixelWidth/Height, 0 if absent */
    int dur_ms;      /* container duration or last frame */
    int nframes;     /* frames stored in the table */
    int has_audio;   /* an audio track exists */
    int audio_codec; /* 0 none, 1 vorbis, 2 opus, 3 other */
    int video_codec; /* 8 = V_VP8, 9 = V_VP9,
                        11 = V_AV1 (VIDEO-S4) */
    int video_priv_off;/* VIDEO-S4: CodecPrivate
                          offset (AV1 config record) */
    int video_priv_len;/* CodecPrivate length, 0 none */
    /* OPUS-S1 audio index (webm_parse_av only) */
    int naudio;        /* opus packets stored */
    int audio_trunc;   /* packet table filled */
    int audio_channels;/* OpusHead channels, 0 unknown */
    int audio_preskip; /* OpusHead pre-skip, 48k samples */
    int audio_gain_q8; /* OpusHead gain, Q7.8 dB */
    int audio_rate;    /* SamplingFrequency, 0 unknown */
    int audio_priv_off;/* CodecPrivate offset (vorbis) */
    int audio_priv_len;/* CodecPrivate length, 0 none */
    int init_len;    /* MEDIA-S3: offset of the first
                        Cluster (init segment length) */
};

/* ---- EBML primitives ---- */

/* element ID: vint with the marker bit KEPT.
   Returns byte length 1..4, or -1. */
static int webm_id(const webm_u8 *p, int avail,
                   webm_u32 *id)
{
    webm_u32 v;
    int n, i;
    if (avail < 1 || p[0] == 0)
        return -1;
    if (p[0] & 0x80) n = 1;
    else if (p[0] & 0x40) n = 2;
    else if (p[0] & 0x20) n = 3;
    else if (p[0] & 0x10) n = 4;
    else return -1;
    if (avail < n)
        return -1;
    v = 0;
    for (i = 0; i < n; i++)
        v = (v << 8) | p[i];
    *id = v;
    return n;
}

/* element size: vint with the marker bit stripped.
   Returns byte length 1..8, or -1. *unknown set when
   the size is the all-ones "unknown" form. */
static int webm_size(const webm_u8 *p, int avail,
                     webm_u64 *size, int *unknown)
{
    webm_u64 v;
    int n, i;
    webm_u8 first;
    if (avail < 1 || p[0] == 0)
        return -1;
    first = p[0];
    n = 1;
    while (n <= 8 && !(first & (0x80 >> (n - 1))))
        n++;
    if (n > 8 || avail < n)
        return -1;
    v = first & (0xFF >> n);
    for (i = 1; i < n; i++)
        v = (v << 8) | p[i];
    *unknown =
        (v == (((webm_u64)1 << (7 * n)) - 1));
    *size = v;
    return n;
}

/* read one element header at p (avail bytes to the
   parent end). On success returns header length,
   *id set, *body = payload length clamped to the
   parent, *unknown for unknown-size elements (body
   then runs to the parent end). -1 on malformed. */
static int webm_elem(const webm_u8 *p, int avail,
                     webm_u32 *id, int *body,
                     int *unknown)
{
    webm_u64 sz;
    int a = webm_id(p, avail, id);
    int b;
    if (a < 0)
        return -1;
    b = webm_size(p + a, avail - a, &sz, unknown);
    if (b < 0)
        return -1;
    if (*unknown || sz > (webm_u64)(avail - a - b))
        *body = avail - a - b;
    else
        *body = (int)sz;
    return a + b;
}

/* MEDIA-S3: like webm_elem, but *trunc reports a
   declared size running past the available bytes -
   the progressive-download prefix case. Walkers use
   it to drop a half-downloaded tail block instead of
   indexing it clamped (which decoded as garbage). */
static int webm_elem_trunc(const webm_u8 *p, int avail,
                           webm_u32 *id, int *body,
                           int *unknown, int *trunc)
{
    webm_u64 sz;
    int a = webm_id(p, avail, id);
    int b;
    *trunc = 0;
    if (a < 0)
        return -1;
    b = webm_size(p + a, avail - a, &sz, unknown);
    if (b < 0)
        return -1;
    if (!*unknown && sz > (webm_u64)(avail - a - b))
        *trunc = 1;
    if (*unknown || *trunc)
        *body = avail - a - b;
    else
        *body = (int)sz;
    return a + b;
}

static webm_u64 webm_uint(const webm_u8 *p, int n)
{
    webm_u64 v = 0;
    int i;
    if (n > 8)
        n = 8;
    for (i = 0; i < n; i++)
        v = (v << 8) | p[i];
    return v;
}

/* float32/64 element -> milli-units of the value
   (integer math; Duration is the only float read).
   Returns -1 for NaN/negative/huge. */
static int webm_float_milli(const webm_u8 *p, int n)
{
    webm_u64 bits = webm_uint(p, n);
    int sign, exp, mant_bits;
    webm_u64 mant;
    if (n == 4) {
        sign = (int)(bits >> 31);
        exp = (int)((bits >> 23) & 0xFF) - 127;
        mant = (bits & 0x7FFFFF) | 0x800000;
        mant_bits = 23;
        if (((bits >> 23) & 0xFF) == 0) {
            mant = bits & 0x7FFFFF;
            exp = -126;
        }
        if (((bits >> 23) & 0xFF) == 0xFF)
            return -1;
    } else if (n == 8) {
        sign = (int)(bits >> 63);
        exp = (int)((bits >> 52) & 0x7FF) - 1023;
        mant = (bits & (((webm_u64)1 << 52) - 1)) |
               ((webm_u64)1 << 52);
        mant_bits = 52;
        if (((bits >> 52) & 0x7FF) == 0) {
            mant = bits & (((webm_u64)1 << 52) - 1);
            exp = -1022;
        }
        if (((bits >> 52) & 0x7FF) == 0x7FF)
            return -1;
    } else {
        return -1;
    }
    if (sign || mant == 0)
        return mant == 0 && !sign ? 0 : -1;
    /* value*1000 = mant * 1000 * 2^(exp-mant_bits);
       normalize mant to 20 bits first */
    while (mant_bits > 20) {
        mant >>= 1;
        mant_bits--;
    }
    {
        webm_u64 v = mant * 1000;
        int sh = exp - mant_bits;
        if (sh >= 0) {
            if (sh > 20)
                return -1;
            v <<= sh;
        } else {
            if (-sh > 40)
                return 0;
            v >>= -sh;
        }
        if (v > 0x7FFFFFFF)
            return -1;
        return (int)v;
    }
}

static int webm_streq(const webm_u8 *p, int n,
                      const char *s)
{
    int i;
    for (i = 0; s[i]; i++)
        if (i >= n || p[i] != (webm_u8)s[i])
            return 0;
    return i == n;
}

/* ---- block parsing ---- */

struct webm_ctx {
    const webm_u8 *data;
    int len;
    struct webm_frame *frames;
    int maxframes;
    struct webm_frame *aframes; /* OPUS-S1 audio index */
    int maxaframes;
    struct webm_info *info;
    int vtrack;      /* video track number, -1 none */
    int atrack;      /* claimed audio track, -1 none */
    int saw_vtrack;  /* any video track seen */
    int tracks_complete; /* MEDIA-S3: Tracks element
                            fully present */
    webm_u64 scale;  /* TimestampScale, ns per tick */
    int dur_ticks_milli; /* Duration*1000 in ticks, -1 */
    int overflow;    /* frame table filled */
};

/* lace size vint (marker stripped, signed variant for
   EBML lace deltas). Returns bytes consumed or -1. */
static int webm_lace_vint(const webm_u8 *p, int avail,
                          int *val, int sign)
{
    webm_u64 v;
    int unknown, n = webm_size(p, avail, &v, &unknown);
    if (n < 0)
        return -1;
    if (sign)
        *val = (int)v - ((1 << (7 * n - 1)) - 1);
    else
        *val = (int)v;
    return n;
}

/* one SimpleBlock/Block payload at data[off..off+len).
   cluster_ms = cluster timestamp already in ms. */
static void webm_block(struct webm_ctx *c, int off,
                       int len, int cluster_ms)
{
    const webm_u8 *p = c->data + off;
    int track, n, i, lace, nlace, hdr;
    int timecode, key;
    int sizes[256];
    int total = 0, pos;
    n = webm_lace_vint(p, len, &track, 0);
    if (n < 0 || len < n + 3)
        return;
    timecode = (int)(short)((p[n] << 8) | p[n + 1]);
    key = (p[n + 2] & 0x80) != 0;
    lace = (p[n + 2] >> 1) & 3;
    hdr = n + 3;
    if (track != c->vtrack && track != c->atrack)
        return; /* other track: skipped */
    nlace = 1;
    if (lace != 0) {
        if (hdr >= len)
            return;
        nlace = p[hdr++] + 1;
        if (nlace > 256)
            return;
    }
    pos = hdr;
    if (lace == 1) { /* Xiph */
        for (i = 0; i < nlace - 1; i++) {
            int s = 0;
            while (pos < len && p[pos] == 255) {
                s += 255;
                pos++;
            }
            if (pos >= len)
                return;
            s += p[pos++];
            sizes[i] = s;
            total += s;
        }
    } else if (lace == 2) { /* fixed */
        int each;
        if ((len - pos) % nlace)
            return;
        each = (len - pos) / nlace;
        for (i = 0; i < nlace; i++)
            sizes[i] = each;
        total = len - pos;
    } else if (lace == 3) { /* EBML */
        int v, cur;
        n = webm_lace_vint(p + pos, len - pos, &v, 0);
        if (n < 0)
            return;
        pos += n;
        sizes[0] = cur = v;
        total += v;
        for (i = 1; i < nlace - 1; i++) {
            n = webm_lace_vint(p + pos, len - pos,
                               &v, 1);
            if (n < 0)
                return;
            pos += n;
            cur += v;
            if (cur < 0)
                return;
            sizes[i] = cur;
            total += cur;
        }
    }
    if (lace != 2) {
        int last = (len - pos) - total;
        if (last < 0)
            return;
        sizes[nlace - 1] = last;
    }
    /* laced frames share the block timestamp (the
       Matroska rule: no per-lace time; players spread
       them by frame duration - we keep the block time
       for all, stated) */
    {
        int foff = off + pos;
        int tms = cluster_ms +
                  (int)((long long)timecode *
                        (long long)c->scale / 1000000);
        for (i = 0; i < nlace; i++) {
            if (track == c->atrack) {
                if (c->aframes &&
                    c->info->naudio < c->maxaframes &&
                    sizes[i] > 0) {
                    struct webm_frame *F =
                        &c->aframes[c->info->naudio++];
                    F->off = (webm_u32)foff;
                    F->len = (webm_u32)sizes[i];
                    F->time_ms = tms;
                    F->key = key && i == 0;
                } else if (sizes[i] > 0) {
                    c->info->audio_trunc = 1;
                }
            } else {
                if (c->info->nframes >= c->maxframes) {
                    c->overflow = 1;
                    return;
                }
                if (sizes[i] > 0) {
                    struct webm_frame *F =
                        &c->frames[c->info->nframes++];
                    F->off = (webm_u32)foff;
                    F->len = (webm_u32)sizes[i];
                    F->time_ms = tms;
                    F->key = key && i == 0;
                }
            }
            foff += sizes[i];
        }
    }
}

/* ---- element walkers ---- */

static void webm_walk_info(struct webm_ctx *c, int off,
                           int len)
{
    int pos = off, end = off + len;
    while (pos < end) {
        webm_u32 id;
        int body, unk, hdr =
            webm_elem(c->data + pos, end - pos,
                      &id, &body, &unk);
        if (hdr < 0)
            return;
        if (id == 0x2AD7B1) /* TimestampScale */
            c->scale =
                webm_uint(c->data + pos + hdr, body);
        else if (id == 0x4489) /* Duration */
            c->dur_ticks_milli = webm_float_milli(
                c->data + pos + hdr, body);
        pos += hdr + body;
    }
}

static void webm_walk_track(struct webm_ctx *c, int off,
                            int len)
{
    int pos = off, end = off + len;
    int number = -1, type = -1, w = 0, h = 0;
    const webm_u8 *codec = 0;
    int codec_len = 0;
    const webm_u8 *priv = 0;
    int priv_len = 0, ach = 0, arate = 0;
    while (pos < end) {
        webm_u32 id;
        int body, unk, hdr =
            webm_elem(c->data + pos, end - pos,
                      &id, &body, &unk);
        const webm_u8 *p;
        if (hdr < 0)
            break;
        p = c->data + pos + hdr;
        if (id == 0xD7) /* TrackNumber */
            number = (int)webm_uint(p, body);
        else if (id == 0x83) /* TrackType */
            type = (int)webm_uint(p, body);
        else if (id == 0x86) { /* CodecID */
            codec = p;
            codec_len = body;
        } else if (id == 0x63A2) { /* CodecPrivate */
            priv = p;
            priv_len = body;
        } else if (id == 0xE1) { /* Audio */
            int ap = pos + hdr, aend = ap + body;
            while (ap < aend) {
                webm_u32 aid;
                int ab, au, ah = webm_elem(
                    c->data + ap, aend - ap,
                    &aid, &ab, &au);
                if (ah < 0)
                    break;
                if (aid == 0xB5) /* SamplingFrequency */
                    arate = webm_float_milli(
                                c->data + ap + ah, ab) /
                            1000;
                else if (aid == 0x9F) /* Channels */
                    ach = (int)webm_uint(
                        c->data + ap + ah, ab);
                ap += ah + ab;
            }
        } else if (id == 0xE0) { /* Video */
            int vp = pos + hdr, vend = vp + body;
            while (vp < vend) {
                webm_u32 vid;
                int vb, vu, vh = webm_elem(
                    c->data + vp, vend - vp,
                    &vid, &vb, &vu);
                if (vh < 0)
                    break;
                if (vid == 0xB0) /* PixelWidth */
                    w = (int)webm_uint(
                        c->data + vp + vh, vb);
                else if (vid == 0xBA) /* PixelHeight */
                    h = (int)webm_uint(
                        c->data + vp + vh, vb);
                vp += vh + vb;
            }
        }
        pos += hdr + body;
    }
    if (type == 1) { /* video */
        c->saw_vtrack = 1;
        if (codec && c->vtrack < 0 &&
            (webm_streq(codec, codec_len, "V_VP8") ||
             webm_streq(codec, codec_len, "V_VP9") ||
             webm_streq(codec, codec_len, "V_AV1"))) {
            c->vtrack = number;
            c->info->w = w;
            c->info->h = h;
            c->info->video_codec =
                codec[2] == 'A' ? 11
                : codec[4] == '9' ? 9 : 8;
            /* VIDEO-S4: AV1 CodecPrivate is the
               AV1CodecConfigurationRecord */
            if (c->info->video_codec == 11 &&
                priv && priv_len > 0) {
                c->info->video_priv_off =
                    (int)(priv - c->data);
                c->info->video_priv_len = priv_len;
            }
        }
    } else if (type == 2) { /* audio */
        c->info->has_audio = 1;
        if (c->atrack >= 0) {
            /* first supported audio track already
               claimed; later ones are ignored */
        } else if (codec &&
                   webm_streq(codec, codec_len,
                              "A_VORBIS")) {
            c->info->audio_codec = 1;
            c->atrack = number;
            c->info->audio_channels = ach;
            c->info->audio_rate = arate;
            /* CodecPrivate holds the three Vorbis
               header packets, Xiph-laced */
            if (priv && priv_len > 0) {
                c->info->audio_priv_off =
                    (int)(priv - c->data);
                c->info->audio_priv_len = priv_len;
            }
        } else if (codec &&
                   webm_streq(codec, codec_len,
                              "A_OPUS")) {
            c->info->audio_codec = 2;
            c->atrack = number;
            c->info->audio_channels = ach;
            c->info->audio_rate = arate;
            /* CodecPrivate is the OpusHead */
            if (priv && priv_len >= 19 &&
                webm_streq(priv, 8, "OpusHead")) {
                c->info->audio_channels = priv[9];
                c->info->audio_preskip =
                    priv[10] | (priv[11] << 8);
                c->info->audio_gain_q8 =
                    (short)(priv[16] |
                            (priv[17] << 8));
            }
        } else
            c->info->audio_codec = 3;
    }
}

static void webm_walk_cluster(struct webm_ctx *c,
                              int off, int len)
{
    int pos = off, end = off + len;
    int cluster_ms = 0;
    while (pos < end) {
        webm_u32 id;
        int body, unk, trunc, hdr =
            webm_elem_trunc(c->data + pos, end - pos,
                            &id, &body, &unk, &trunc);
        if (hdr < 0)
            return;
        /* MEDIA-S3: a half-downloaded tail block is
           not indexed; the next chunk completes it */
        if (trunc)
            return;
        if (id == 0xE7) { /* Timestamp */
            webm_u64 t =
                webm_uint(c->data + pos + hdr, body);
            cluster_ms = (int)(t * c->scale / 1000000);
        } else if (id == 0xA3) { /* SimpleBlock */
            webm_block(c, pos + hdr, body, cluster_ms);
        } else if (id == 0xA0) { /* BlockGroup */
            int bp = pos + hdr, bend = bp + body;
            while (bp < bend) {
                webm_u32 bid;
                int bb, bu, bt, bh = webm_elem_trunc(
                    c->data + bp, bend - bp,
                    &bid, &bb, &bu, &bt);
                if (bh < 0 || bt)
                    break;
                if (bid == 0xA1) /* Block */
                    webm_block(c, bp + bh, bb,
                               cluster_ms);
                bp += bh + bb;
            }
        }
        pos += hdr + body;
    }
}

static int webm_parse_av_ex(const webm_u8 *data, int len,
                            struct webm_frame *frames,
                            int maxframes,
                            struct webm_frame *aframes,
                            int maxaframes,
                            struct webm_info *info,
                            int allow_no_video)
{
    struct webm_ctx c;
    webm_u32 id;
    int body, unk, hdr, pos, end;
    int i;
    for (i = 0; i < (int)sizeof(*info); i++)
        ((webm_u8 *)info)[i] = 0;
    if (!data || len < 4)
        return -1;
    /* EBML header must come first */
    hdr = webm_elem(data, len, &id, &body, &unk);
    if (hdr < 0 || id != 0x1A45DFA3)
        return -1;
    /* DocType check inside the header (best effort:
       absent DocType is tolerated, a foreign one is
       refused) */
    {
        int p = hdr, e = hdr + body;
        while (p < e && p < len) {
            webm_u32 eid;
            int eb, eu, eh = webm_elem(
                data + p, (e < len ? e : len) - p,
                &eid, &eb, &eu);
            if (eh < 0)
                break;
            if (eid == 0x4282) { /* DocType */
                if (!webm_streq(data + p + eh, eb,
                                "webm") &&
                    !webm_streq(data + p + eh, eb,
                                "matroska"))
                    return -1;
            }
            p += eh + eb;
        }
    }
    c.data = data;
    c.len = len;
    c.frames = frames;
    c.maxframes = maxframes;
    c.aframes = aframes;
    c.maxaframes = maxaframes;
    c.info = info;
    c.vtrack = -1;
    c.atrack = -1;
    c.saw_vtrack = 0;
    c.tracks_complete = 0;
    c.scale = 1000000; /* default 1ms ticks */
    c.dur_ticks_milli = -1;
    c.overflow = 0;
    pos = hdr + body;
    end = len;
    /* Segment (unknown size is the norm for streams);
       tolerate elements before it by scanning */
    while (pos < end) {
        hdr = webm_elem(data + pos, end - pos,
                        &id, &body, &unk);
        if (hdr < 0)
            return -3;
        if (id == 0x18538067) { /* Segment */
            pos += hdr;
            /* MEDIA-S3: ignore the declared segment
               size - MSE appends continue past the
               init segment's declared end (real
               muxers write unknown size; finite-size
               inits must not hide appended clusters) */
            end = len;
            (void)body;
            break;
        }
        pos += hdr + body;
    }
    if (pos >= end)
        return -3;
    /* Two passes would need the tracks before the
       clusters; muxers write Info+Tracks first, but
       be safe: first pass collects Info/Tracks only,
       second pass collects cluster blocks. */
    {
        int pass;
        for (pass = 0; pass < 2; pass++) {
            int p = pos;
            while (p < end) {
                int trunc;
                hdr = webm_elem_trunc(data + p, end - p,
                                      &id, &body, &unk,
                                      &trunc);
                if (hdr < 0)
                    break;
                /* MEDIA-S3 prefix: a truncated Info/
                   Tracks element means metadata is not
                   all here yet - stop this pass; a
                   truncated Cluster still walks (its
                   complete blocks index, the tail
                   block drops in webm_walk_cluster) */
                if (trunc && id != 0x1F43B675)
                    break;
                if (pass == 0 && id == 0x1549A966)
                    webm_walk_info(&c, p + hdr, body);
                else if (pass == 0 &&
                         id == 0x1654AE6B) {
                    /* Tracks */
                    c.tracks_complete = 1;
                    int tp = p + hdr, te = tp + body;
                    while (tp < te) {
                        webm_u32 tid;
                        int tb, tu, th = webm_elem(
                            data + tp, te - tp,
                            &tid, &tb, &tu);
                        if (th < 0)
                            break;
                        if (tid == 0xAE) /* TrackEntry */
                            webm_walk_track(
                                &c, tp + th, tb);
                        tp += th + tb;
                    }
                } else if (pass == 1 &&
                           id == 0x1F43B675) { /* Cluster */
                    if (!info->init_len)
                        info->init_len = p;
                    webm_walk_cluster(&c, p + hdr, body);
                }
                p += hdr + body;
            }
            if (pass == 0 && c.vtrack < 0 &&
                !(allow_no_video && c.atrack >= 0))
                /* MEDIA-S3: Tracks not fully downloaded
                   yet reads as truncated (-3: fetch
                   more), not unsupported (-2) */
                return c.tracks_complete ? -2 : -3;
        }
    }
    if (info->nframes == 0 &&
        !(allow_no_video && info->naudio > 0))
        return -3;
    /* duration: container Duration (ticks) wins; else
       last frame time + one frame interval estimate */
    if (c.dur_ticks_milli > 0) {
        long long ms = (long long)c.dur_ticks_milli *
                       (long long)c.scale / 1000000000LL;
        info->dur_ms = (int)ms;
    }
    if (info->dur_ms <= 0 && info->nframes == 0 &&
        info->naudio > 0) {
        /* MEDIA-S3 audio-only: last packet + 20 ms */
        info->dur_ms =
            aframes[info->naudio - 1].time_ms + 20;
    }
    if (info->dur_ms <= 0) {
        int last = frames[info->nframes - 1].time_ms;
        int step = 40;
        if (info->nframes > 1) {
            int d = last - frames[0].time_ms;
            if (d > 0)
                step = d / (info->nframes - 1);
            if (step < 1)
                step = 1;
            if (step > 1000)
                step = 1000;
        }
        info->dur_ms = last + step;
    }
    if (c.overflow)
        return -4;
    return 0;
}

static int webm_parse_av(const webm_u8 *data, int len,
                         struct webm_frame *frames,
                         int maxframes,
                         struct webm_frame *aframes,
                         int maxaframes,
                         struct webm_info *info)
{
    return webm_parse_av_ex(data, len, frames, maxframes,
                            aframes, maxaframes, info, 0);
}

/* VIDEO-S1 form: video index only. */
static int webm_parse(const webm_u8 *data, int len,
                      struct webm_frame *frames,
                      int maxframes,
                      struct webm_info *info)
{
    return webm_parse_av(data, len, frames, maxframes,
                         0, 0, info);
}

#endif /* WEBMDEC_H */
