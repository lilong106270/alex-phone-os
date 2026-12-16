/* mp4dec.h - MP4 (ISO-BMFF subset) demuxer for
 * VIDEO-S2. Integer-only, freestanding-friendly (no
 * malloc, no libc beyond the caller's types): the
 * caller supplies the whole source (the media element
 * fetches it whole, like <audio> and WebM) and frame
 * index tables; this header walks boxes and records
 * every H.264 video sample's offset/length/
 * presentation time in DECODE order (B-frames mean
 * presentation order differs; the decoder's reorder
 * queue restores it), plus the AAC audio track's
 * samples in decode (= presentation) order.
 *
 * Scope, stated: ftyp (any brand; presence of the
 * box is the sniff), moov/mvhd, trak/mdia (mdhd
 * timescale, hdlr vide/soun), minf/stbl: stsd
 * (avc1 + avcC child, av01 + av1C child
 * (VIDEO-S4; av1C located into avcc_off/len),
 * hev1/hvc1 + hvcC child (VIDEO-S6; hvcC into
 * avcc_off/len);
 * mp4a + esds child, the
 * DecoderSpecificInfo AudioSpecificConfig located),
 * stts, ctts (v0 unsigned / v1 signed composition
 * offsets), stsz, stsc, stco/co64, stss (absent =
 * every sample is a sync sample). mdat is not walked;
 * sample offsets come from the chunk tables.
 * Edit lists (edts/elst) are IGNORED (stated
 * residual): presentation times are normalised so
 * the earliest video sample is at 0 ms, which covers
 * the common ctts-shift mux; an edit-list start
 * offset or AAC priming trim is not applied (the
 * AAC-S1 precedent). MEDIA-S3: fragmented MP4
 * (moov/mvex/trex + moof/traf/tfhd/tfdt/trun) is
 * parsed by mp4_parse_av_ex - the MSE form; only
 * samples fully inside the available bytes are
 * indexed, so a half-appended segment contributes
 * nothing until its tail arrives. The first
 * vide track must be avc1, av01 or hev1/hvc1 -
 * vp09 and anything else is refused (-2), never
 * misdecoded.
 * The first soun track wins; mp4a is indexed,
 * other audio codecs are reported
 * (audio_codec=3) but not indexed (silent, stated).
 * Later tracks are ignored.
 *
 * Errors: 0 ok; -1 not MP4 (no ftyp/moov);
 * -2 no avc1/av01/hev1/hvc1 video track;
 * -3 truncated /
 * malformed;
 * -4 frame table full (frames beyond the cap are
 * dropped, info.nframes still reports the stored
 * count; duration is then the capped span). */
#ifndef MP4DEC_H
#define MP4DEC_H

#ifndef MP4DEC_U8
typedef unsigned char mp4_u8;
typedef unsigned int mp4_u32;
typedef unsigned long long mp4_u64;
#define MP4DEC_U8
#endif

/* frame record layout matches webmdec.h's
   struct webm_frame (and mediadec.h media_pkt) so
   ui.c can share its tables. */
struct mp4_frame {
    mp4_u32 off;  /* byte offset into the source */
    mp4_u32 len;  /* sample byte length */
    int time_ms;  /* presentation timestamp, ms */
    int key;      /* sync sample flag */
};

struct mp4_info {
    int w, h;        /* sample-entry width/height */
    int dur_ms;      /* container/track duration */
    int nframes;     /* video samples stored */
    int has_audio;   /* an audio track exists */
    int audio_codec; /* 0 none, 3 other, 4 AAC */
    int video_codec; /* 9 avc1, 11 av01, 12 hevc */
    int naudio;      /* AAC samples stored */
    int audio_trunc; /* audio table filled */
    int avcc_off;    /* avcC/av1C/hvcC payload
                        offset, by codec */
    int avcc_len;    /* config payload length */
    int asc_off;     /* AudioSpecificConfig offset */
    int asc_len;     /* ASC length, 0 none */
    int fragmented;  /* MEDIA-S3: moof form */
};

static mp4_u32 mp4_rd32(const mp4_u8 *p)
{
    return ((mp4_u32)p[0] << 24) | (p[1] << 16) |
           (p[2] << 8) | p[3];
}
static int mp4_type_eq(const mp4_u8 *p, const char *t)
{
    return p[0] == (mp4_u8)t[0] && p[1] == (mp4_u8)t[1] &&
           p[2] == (mp4_u8)t[2] && p[3] == (mp4_u8)t[3];
}
/* box header at p (avail bytes to parent end).
   Returns header length, *body = payload length,
   or -1 malformed. size 0 = to parent end,
   size 1 = 64-bit largesize (must fit int). */
static int mp4_box(const mp4_u8 *p, int avail,
                   int *body)
{
    mp4_u32 size;
    if (avail < 8)
        return -1;
    size = mp4_rd32(p);
    if (size == 1) {
        mp4_u64 big;
        int i;
        if (avail < 16)
            return -1;
        big = 0;
        for (i = 0; i < 8; i++)
            big = (big << 8) | p[8 + i];
        if (big < 16 || big > (mp4_u64)avail)
            return -1;
        *body = (int)big - 16;
        return 16;
    }
    if (size == 0) {
        *body = avail - 8;
        return 8;
    }
    if (size < 8 || (mp4_u64)size > (mp4_u64)avail)
        return -1;
    *body = (int)size - 8;
    return 8;
}

/* per-track collection while walking */
struct mp4_track {
    int kind;        /* 1 vide, 2 soun, 0 other */
    int codec;       /* vide: 9 avc1, 11 av01,
                        12 hev1/hvc1, -1 other;
                        soun: 4 mp4a, 3 other */
    int w, h;
    int timescale;
    mp4_u64 duration; /* mdhd units */
    int avcc_off, avcc_len;
    int asc_off, asc_len;
    /* sample table box payload offsets (absolute) */
    int stts_off, stts_len;
    int ctts_off, ctts_len, ctts_ver;
    int stsz_off, stsz_len;
    int stsc_off, stsc_len;
    int stco_off, stco_len, stco64;
    int stss_off, stss_len;
    /* MEDIA-S3 fragmented form */
    int track_id;
    mp4_u32 trex_dur, trex_size, trex_flags;
};

/* locate ASC inside an esds payload (absolute base
   for offsets). Returns 1 found, 0 not. */
static int mp4_esds_asc(const mp4_u8 *d, int base,
                        int len, struct mp4_track *tr)
{
    int pos = 4; /* version/flags */
    while (pos < len) {
        int tag = d[pos++], dlen = 0, n = 0;
        mp4_u8 c;
        do {
            if (pos >= len || n++ > 4)
                return 0;
            c = d[pos++];
            dlen = (dlen << 7) | (c & 0x7F);
        } while (c & 0x80);
        if (pos + dlen > len)
            return 0;
        if (tag == 0x03) { /* ES_Descriptor: descend */
            int flags;
            if (dlen < 3)
                return 0;
            flags = d[pos + 2];
            pos += 3;
            if (flags & 0x80) pos += 2;
            if (flags & 0x40) {
                if (pos >= len)
                    return 0;
                pos += 1 + d[pos];
            }
            if (flags & 0x20) pos += 2;
            continue;
        }
        if (tag == 0x04) { /* DecoderConfigDescriptor */
            if (dlen < 13)
                return 0;
            if (d[pos] != 0x40) /* not AAC */
                return 0;
            pos += 13;
            continue;
        }
        if (tag == 0x05) { /* DecoderSpecificInfo */
            tr->asc_off = base + pos;
            tr->asc_len = dlen;
            return 1;
        }
        pos += dlen;
    }
    return 0;
}

static void mp4_stsd(const mp4_u8 *d, int base, int len,
                     struct mp4_track *tr)
{
    int pos = 8; /* version/flags + entry_count */
    while (pos + 8 <= len) {
        int body, hdr = mp4_box(d + pos, len - pos,
                                &body);
        const mp4_u8 *type;
        if (hdr < 0)
            return;
        type = d + pos + 4;
        if (tr->kind == 1 && tr->codec == 0) {
            if (mp4_type_eq(type, "avc1") ||
                mp4_type_eq(type, "av01") ||
                mp4_type_eq(type, "hev1") ||
                mp4_type_eq(type, "hvc1")) {
                /* VisualSampleEntry: 8 hdr + 6 res +
                   2 dref + 16 predef/res + 2 w + 2 h
                   + 4 hres + 4 vres + 4 res + 2 frames
                   + 32 name + 2 depth + 2 predef,
                   then child boxes at +86 */
                int cpos, cend;
                tr->codec =
                    mp4_type_eq(type, "av01") ? 11
                    : mp4_type_eq(type, "avc1") ? 9
                                                : 12;
                if (body + hdr >= 36) {
                    tr->w = (d[pos + 32] << 8) |
                            d[pos + 33];
                    tr->h = (d[pos + 34] << 8) |
                            d[pos + 35];
                }
                cpos = pos + 86;
                cend = pos + hdr + body;
                while (cpos + 8 <= cend) {
                    int cbody, chdr = mp4_box(
                        d + cpos, cend - cpos, &cbody);
                    if (chdr < 0)
                        break;
                    if (mp4_type_eq(
                            d + cpos + 4,
                            tr->codec == 11 ? "av1C"
                            : tr->codec == 12
                                ? "hvcC"
                                : "avcC")) {
                        tr->avcc_off =
                            base + cpos + chdr;
                        tr->avcc_len = cbody;
                    }
                    cpos += chdr + cbody;
                }
            } else {
                tr->codec = -1; /* vp09/... */
            }
        } else if (tr->kind == 2 && tr->codec == 0) {
            if (mp4_type_eq(type, "mp4a")) {
                /* AudioSampleEntry v0: children at
                   +36 (8 hdr + 28 fixed) */
                int cpos = pos + 36;
                int cend = pos + hdr + body;
                tr->codec = 3;
                while (cpos + 8 <= cend) {
                    int cbody, chdr = mp4_box(
                        d + cpos, cend - cpos, &cbody);
                    if (chdr < 0)
                        break;
                    if (mp4_type_eq(d + cpos + 4,
                                    "esds") &&
                        mp4_esds_asc(d + cpos + chdr,
                                     base + cpos + chdr,
                                     cbody, tr))
                        tr->codec = 4;
                    cpos += chdr + cbody;
                }
            } else {
                tr->codec = 3;
            }
        }
        pos += hdr + body;
    }
}

/* walk boxes in [base, base+len) of d; collect into
   tr (inside a trak) or find tracks at moov level.
   depth: 0 top, 1 moov, 2 trak, 3+ inside trak. */
struct mp4_walk_state {
    struct mp4_track tracks[4];
    int ntracks;
    int mv_timescale;
    mp4_u64 mv_duration;
    int saw_ftyp, saw_moov, saw_moof;
    struct { int id; mp4_u32 dur, size, flags; }
        trex[4];
    int ntrex;
};
static void mp4_walk(const mp4_u8 *d, int base, int len,
                     struct mp4_walk_state *st,
                     struct mp4_track *tr, int depth)
{
    int pos = 0;
    if (depth > 6)
        return;
    while (pos + 8 <= len) {
        int body, hdr = mp4_box(d + base + pos,
                                len - pos, &body);
        const mp4_u8 *type;
        int abspos;
        if (hdr < 0)
            return;
        type = d + base + pos + 4;
        abspos = base + pos + hdr;
        if (mp4_type_eq(type, "ftyp") && depth == 0)
            st->saw_ftyp = 1;
        else if (mp4_type_eq(type, "moof") &&
                 depth == 0)
            st->saw_moof = 1; /* MEDIA-S3: parsed in
                                 the fragment pass */
        else if (mp4_type_eq(type, "mvex") &&
                 depth == 1)
            mp4_walk(d, abspos, body, st, 0, 2);
        else if (mp4_type_eq(type, "trex") &&
                 body >= 24 && st->ntrex < 4) {
            int ti = st->ntrex++;
            st->trex[ti].id =
                (int)mp4_rd32(d + abspos + 4);
            st->trex[ti].dur =
                mp4_rd32(d + abspos + 12);
            st->trex[ti].size =
                mp4_rd32(d + abspos + 16);
            st->trex[ti].flags =
                mp4_rd32(d + abspos + 20);
        } else if (tr && mp4_type_eq(type, "tkhd") &&
                   body >= 24) {
            int ver = d[abspos];
            tr->track_id = (int)mp4_rd32(
                d + abspos + (ver == 1 ? 20 : 12));
        }
        else if (mp4_type_eq(type, "moov") &&
                 depth == 0) {
            st->saw_moov = 1;
            mp4_walk(d, abspos, body, st, 0, 1);
        } else if (mp4_type_eq(type, "mvhd") &&
                   body >= 20) {
            int ver = d[abspos];
            if (ver == 1 && body >= 32) {
                st->mv_timescale =
                    (int)mp4_rd32(d + abspos + 20);
                st->mv_duration =
                    ((mp4_u64)mp4_rd32(d + abspos + 24)
                     << 32) |
                    mp4_rd32(d + abspos + 28);
            } else if (ver == 0) {
                st->mv_timescale =
                    (int)mp4_rd32(d + abspos + 12);
                st->mv_duration =
                    mp4_rd32(d + abspos + 16);
            }
        } else if (mp4_type_eq(type, "trak") &&
                   depth == 1) {
            if (st->ntracks < 4) {
                struct mp4_track *nt =
                    &st->tracks[st->ntracks++];
                int i;
                for (i = 0;
                     i < (int)sizeof(*nt); i++)
                    ((mp4_u8 *)nt)[i] = 0;
                mp4_walk(d, abspos, body, st, nt, 2);
            }
        } else if (tr &&
                   (mp4_type_eq(type, "mdia") ||
                    mp4_type_eq(type, "minf") ||
                    mp4_type_eq(type, "stbl"))) {
            mp4_walk(d, abspos, body, st, tr,
                     depth + 1);
        } else if (tr && mp4_type_eq(type, "mdhd") &&
                   body >= 20) {
            int ver = d[abspos];
            if (ver == 1 && body >= 32) {
                tr->timescale =
                    (int)mp4_rd32(d + abspos + 20);
                tr->duration =
                    ((mp4_u64)mp4_rd32(d + abspos + 24)
                     << 32) |
                    mp4_rd32(d + abspos + 28);
            } else if (ver == 0) {
                tr->timescale =
                    (int)mp4_rd32(d + abspos + 12);
                tr->duration =
                    mp4_rd32(d + abspos + 16);
            }
        } else if (tr && mp4_type_eq(type, "hdlr") &&
                   body >= 12) {
            const mp4_u8 *ht = d + abspos + 8;
            if (mp4_type_eq(ht, "vide"))
                tr->kind = 1;
            else if (mp4_type_eq(ht, "soun"))
                tr->kind = 2;
        } else if (tr && mp4_type_eq(type, "stsd")) {
            mp4_stsd(d + abspos, abspos, body, tr);
        } else if (tr && mp4_type_eq(type, "stts")) {
            tr->stts_off = abspos;
            tr->stts_len = body;
        } else if (tr && mp4_type_eq(type, "ctts")) {
            tr->ctts_off = abspos;
            tr->ctts_len = body;
            tr->ctts_ver = body > 0 ? d[abspos] : 0;
        } else if (tr && mp4_type_eq(type, "stsz")) {
            tr->stsz_off = abspos;
            tr->stsz_len = body;
        } else if (tr && mp4_type_eq(type, "stsc")) {
            tr->stsc_off = abspos;
            tr->stsc_len = body;
        } else if (tr &&
                   (mp4_type_eq(type, "stco") ||
                    mp4_type_eq(type, "co64"))) {
            tr->stco_off = abspos;
            tr->stco_len = body;
            tr->stco64 = mp4_type_eq(type, "co64");
        } else if (tr && mp4_type_eq(type, "stss")) {
            tr->stss_off = abspos;
            tr->stss_len = body;
        }
        pos += hdr + body;
    }
}

/* expand one track's sample table into frames[].
   Returns stored count, or -3 malformed; *trunc set
   when the cap dropped samples. *span_ms receives
   the last presentation end (ms, normalised). */
static int mp4_expand(const mp4_u8 *d, int len,
                      int total_len,
                      const struct mp4_track *tr,
                      struct mp4_frame *frames, int cap,
                      int *trunc, int *span_ms)
{
    int nsamp, uniform, i;
    int stts_n, ctts_n = 0, stsc_n, stco_n;
    int stts_i = 0, stts_left = 0;
    mp4_u32 stts_delta = 0;
    int ctts_i = 0, ctts_left = 0;
    int ctts_off_v = 0;
    int chunk = 0, in_chunk = 0, per_chunk = 0;
    int stsc_i = 0;
    mp4_u64 offset = 0, dts = 0;
    int stored = 0, min_pts = 0, have_min = 0;
    int last_end = 0;
    *trunc = 0;
    *span_ms = 0;
    if (!tr->stsz_off || !tr->stco_off ||
        !tr->stsc_off || !tr->stts_off ||
        tr->timescale <= 0)
        return -3;
    if (tr->stsz_len < 12 || tr->stts_len < 8 ||
        tr->stsc_len < 8 || tr->stco_len < 8)
        return -3;
    uniform = (int)mp4_rd32(d + tr->stsz_off + 4);
    nsamp = (int)mp4_rd32(d + tr->stsz_off + 8);
    if (nsamp < 0 ||
        (!uniform &&
         tr->stsz_len < 12 + nsamp * 4))
        return -3;
    stts_n = (int)mp4_rd32(d + tr->stts_off + 4);
    if (stts_n < 0 || tr->stts_len < 8 + stts_n * 8)
        return -3;
    if (tr->ctts_off) {
        if (tr->ctts_len < 8)
            return -3;
        ctts_n = (int)mp4_rd32(d + tr->ctts_off + 4);
        if (ctts_n < 0 ||
            tr->ctts_len < 8 + ctts_n * 8)
            return -3;
    }
    stsc_n = (int)mp4_rd32(d + tr->stsc_off + 4);
    stco_n = (int)mp4_rd32(d + tr->stco_off + 4);
    if (stsc_n < 0 || tr->stsc_len < 8 + stsc_n * 12 ||
        stco_n < 0 ||
        tr->stco_len < 8 + stco_n * (tr->stco64 ? 8 : 4))
        return -3;
    /* first pass for min presentation time would need
       the whole table; instead record raw pts and
       shift afterwards (stored frames only). */
    for (i = 0; i < nsamp; i++) {
        int ssize = uniform
            ? uniform
            : (int)mp4_rd32(d + tr->stsz_off + 12 +
                            i * 4);
        int pts_ms, dur_ms, key = 1;
        if (stts_left == 0) {
            if (stts_i >= stts_n)
                return -3;
            stts_left = (int)mp4_rd32(
                d + tr->stts_off + 8 + stts_i * 8);
            stts_delta = mp4_rd32(
                d + tr->stts_off + 12 + stts_i * 8);
            stts_i++;
            if (stts_left <= 0)
                return -3;
        }
        if (tr->ctts_off && ctts_left == 0) {
            if (ctts_i < ctts_n) {
                ctts_left = (int)mp4_rd32(
                    d + tr->ctts_off + 8 + ctts_i * 8);
                ctts_off_v = (int)mp4_rd32(
                    d + tr->ctts_off + 12 +
                    ctts_i * 8);
                ctts_i++;
            } else {
                ctts_left = nsamp; /* pad zero */
                ctts_off_v = 0;
            }
        }
        if (in_chunk >= per_chunk) {
            chunk++;
            if (chunk > stco_n)
                return -3;
            while (stsc_i < stsc_n) {
                const mp4_u8 *e = d + tr->stsc_off +
                                  8 + stsc_i * 12;
                if ((int)mp4_rd32(e) <= chunk) {
                    per_chunk = (int)mp4_rd32(e + 4);
                    stsc_i++;
                } else
                    break;
            }
            if (per_chunk <= 0)
                return -3;
            if (tr->stco64) {
                const mp4_u8 *e = d + tr->stco_off +
                                  8 + (chunk - 1) * 8;
                offset = ((mp4_u64)mp4_rd32(e) << 32) |
                         mp4_rd32(e + 4);
            } else {
                offset = mp4_rd32(d + tr->stco_off + 8 +
                                  (chunk - 1) * 4);
            }
            in_chunk = 0;
        }
        /* MEDIA-S3: samples may sit past the
           downloaded prefix (moov-first streaming /
           tail-fetched moov); they are indexed and
           the caller coverage-checks before decode.
           Past the declared total is corruption. */
        if (ssize <= 0 ||
            offset > (mp4_u64)total_len ||
            (mp4_u64)ssize >
                (mp4_u64)total_len - offset)
            return -3;
        if (tr->stss_off) {
            /* binary search the sync list (1-based) */
            int n = tr->stss_len >= 8
                ? (int)mp4_rd32(d + tr->stss_off + 4)
                : 0;
            int lo = 0, hi = n - 1;
            key = 0;
            if (n < 0 ||
                tr->stss_len < 8 + n * 4)
                return -3;
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                int v = (int)mp4_rd32(
                    d + tr->stss_off + 8 + mid * 4);
                if (v == i + 1) {
                    key = 1;
                    break;
                } else if (v < i + 1)
                    lo = mid + 1;
                else
                    hi = mid - 1;
            }
        }
        pts_ms = (int)(((dts +
                         (tr->ctts_off
                              ? (mp4_u64)(long long)
                                    ctts_off_v
                              : 0)) *
                        1000) /
                       (mp4_u64)tr->timescale);
        if (tr->ctts_off && tr->ctts_ver == 1) {
            /* signed offset: recompute signed */
            long long pts = (long long)dts +
                            (long long)ctts_off_v;
            pts_ms = (int)(pts * 1000 /
                           tr->timescale);
        }
        dur_ms = (int)(((mp4_u64)stts_delta * 1000) /
                       (mp4_u64)tr->timescale);
        if (dur_ms < 1)
            dur_ms = 1;
        if (!have_min || pts_ms < min_pts) {
            min_pts = pts_ms;
            have_min = 1;
        }
        if (pts_ms + dur_ms > last_end)
            last_end = pts_ms + dur_ms;
        if (stored < cap) {
            frames[stored].off = (mp4_u32)offset;
            frames[stored].len = (mp4_u32)ssize;
            frames[stored].time_ms = pts_ms;
            frames[stored].key = key;
            stored++;
        } else {
            *trunc = 1;
        }
        dts += stts_delta;
        stts_left--;
        if (tr->ctts_off)
            ctts_left--;
        offset += (mp4_u64)ssize;
        in_chunk++;
    }
    /* normalise: earliest presentation at 0 */
    if (have_min && min_pts != 0) {
        for (i = 0; i < stored; i++)
            frames[i].time_ms -= min_pts;
        last_end -= min_pts;
    }
    *span_ms = last_end;
    return stored;
}

/* MEDIA-S3 fragmented pass: walk moof boxes in
   d[0..len), index complete samples of the chosen
   video/audio tracks. Returns 0, or -3 malformed.
   vspan/aspan receive presentation ends (ms,
   unnormalised); frames carry raw pts for the
   caller's joint normalisation. */
static int mp4_parse_fragments(
    const mp4_u8 *d, int len,
    const struct mp4_track *vt,
    const struct mp4_track *at,
    struct mp4_frame *frames, int maxframes,
    struct mp4_frame *aframes, int maxaframes,
    struct mp4_info *info, int *vspan, int *aspan)
{
    int pos = 0;
    *vspan = 0;
    *aspan = 0;
    info->nframes = 0;
    info->naudio = 0;
    while (pos + 8 <= len) {
        int body, hdr = mp4_box(d + pos, len - pos,
                                &body);
        const mp4_u8 *type;
        int moof_start, tp, tend;
        if (hdr < 0)
            break; /* truncated tail box: stop */
        type = d + pos + 4;
        if (!mp4_type_eq(type, "moof")) {
            pos += hdr + body;
            continue;
        }
        moof_start = pos;
        tp = pos + hdr;
        tend = tp + body;
        while (tp + 8 <= tend) {
            int tbody, thdr = mp4_box(d + tp,
                                      tend - tp,
                                      &tbody);
            const mp4_u8 *ttype;
            int cp, cend;
            const struct mp4_track *tr = 0;
            int is_video = 0;
            mp4_u32 tf_flags = 0, def_dur = 0,
                    def_size = 0, def_sflags = 0;
            mp4_u64 base_off = (mp4_u64)moof_start;
            mp4_u64 decode_time = 0;
            int have_tfdt = 0;
            mp4_u64 next_off = 0;
            int have_next = 0;
            if (thdr < 0)
                break;
            ttype = d + tp + 4;
            if (!mp4_type_eq(ttype, "traf")) {
                tp += thdr + tbody;
                continue;
            }
            cp = tp + thdr;
            cend = cp + tbody;
            /* first pass over traf children: tfhd and
               tfdt must be known before trun samples
               (muxers write them in that order, but
               do not rely on it) */
            {
                int pass;
                for (pass = 0; pass < 2; pass++) {
                    int qp = cp;
                    while (qp + 8 <= cend) {
                        int qbody, qhdr = mp4_box(
                            d + qp, cend - qp,
                            &qbody);
                        const mp4_u8 *qtype;
                        const mp4_u8 *q;
                        if (qhdr < 0)
                            break;
                        qtype = d + qp + 4;
                        q = d + qp + qhdr;
                        if (pass == 0 &&
                            mp4_type_eq(qtype,
                                        "tfhd") &&
                            qbody >= 8) {
                            int o = 4, tid;
                            tf_flags =
                                ((mp4_u32)q[1] << 16) |
                                ((mp4_u32)q[2] << 8) |
                                q[3];
                            tid = (int)mp4_rd32(q + o);
                            o += 4;
                            if (vt &&
                                tid == vt->track_id) {
                                tr = vt;
                                is_video = 1;
                            } else if (at &&
                                       tid ==
                                           at->track_id)
                                tr = at;
                            if (tr) {
                                def_dur = tr->trex_dur;
                                def_size =
                                    tr->trex_size;
                                def_sflags =
                                    tr->trex_flags;
                            }
                            if (tf_flags & 0x1) {
                                if (o + 8 <= qbody)
                                    base_off =
                                        ((mp4_u64)
                                         mp4_rd32(q + o)
                                         << 32) |
                                        mp4_rd32(q + o +
                                                 4);
                                o += 8;
                            }
                            if (tf_flags & 0x2)
                                o += 4;
                            if (tf_flags & 0x8) {
                                if (o + 4 <= qbody)
                                    def_dur =
                                        mp4_rd32(q + o);
                                o += 4;
                            }
                            if (tf_flags & 0x10) {
                                if (o + 4 <= qbody)
                                    def_size =
                                        mp4_rd32(q + o);
                                o += 4;
                            }
                            if (tf_flags & 0x20) {
                                if (o + 4 <= qbody)
                                    def_sflags =
                                        mp4_rd32(q + o);
                                o += 4;
                            }
                        } else if (pass == 0 &&
                                   mp4_type_eq(qtype,
                                               "tfdt") &&
                                   qbody >= 8) {
                            if (q[0] == 1 &&
                                qbody >= 12)
                                decode_time =
                                    ((mp4_u64)
                                     mp4_rd32(q + 4)
                                     << 32) |
                                    mp4_rd32(q + 8);
                            else
                                decode_time =
                                    mp4_rd32(q + 4);
                            have_tfdt = 1;
                        } else if (pass == 1 &&
                                   mp4_type_eq(qtype,
                                               "trun") &&
                                   tr && qbody >= 8) {
                            mp4_u32 rflags =
                                ((mp4_u32)q[1] << 16) |
                                ((mp4_u32)q[2] << 8) |
                                q[3];
                            int ver = q[0];
                            int count =
                                (int)mp4_rd32(q + 4);
                            int o = 8, i;
                            mp4_u64 off;
                            mp4_u32 first_flags = 0;
                            int have_first = 0;
                            if (count < 0 ||
                                count > 100000)
                                return -3;
                            if (rflags & 0x1) {
                                if (o + 4 > qbody)
                                    return -3;
                                off = base_off +
                                      (mp4_u64)(long)
                                      (int)mp4_rd32(
                                          q + o);
                                o += 4;
                            } else if (have_next) {
                                off = next_off;
                            } else {
                                off = base_off;
                            }
                            if (rflags & 0x4) {
                                if (o + 4 > qbody)
                                    return -3;
                                first_flags =
                                    mp4_rd32(q + o);
                                have_first = 1;
                                o += 4;
                            }
                            for (i = 0; i < count;
                                 i++) {
                                mp4_u32 dur = def_dur;
                                mp4_u32 size =
                                    def_size;
                                mp4_u32 sflags =
                                    def_sflags;
                                long long cto = 0;
                                if (rflags & 0x100) {
                                    if (o + 4 > qbody)
                                        return -3;
                                    dur =
                                        mp4_rd32(q + o);
                                    o += 4;
                                }
                                if (rflags & 0x200) {
                                    if (o + 4 > qbody)
                                        return -3;
                                    size =
                                        mp4_rd32(q + o);
                                    o += 4;
                                }
                                if (rflags & 0x400) {
                                    if (o + 4 > qbody)
                                        return -3;
                                    sflags =
                                        mp4_rd32(q + o);
                                    o += 4;
                                }
                                if (rflags & 0x800) {
                                    if (o + 4 > qbody)
                                        return -3;
                                    cto = ver == 1
                                        ? (int)mp4_rd32(
                                              q + o)
                                        : (long long)
                                          mp4_rd32(
                                              q + o);
                                    o += 4;
                                }
                                if (i == 0 && have_first)
                                    sflags =
                                        first_flags;
                                if (dur == 0)
                                    dur = tr->timescale
                                              ? (mp4_u32)(
                                                    tr->timescale /
                                                    30)
                                              : 1;
                                if (size > 0 &&
                                    off <= (mp4_u64)len &&
                                    (mp4_u64)size <=
                                        (mp4_u64)len -
                                            off &&
                                    tr->timescale > 0) {
                                    long long pts =
                                        (long long)
                                            decode_time +
                                        cto;
                                    int pts_ms = (int)(
                                        pts * 1000 /
                                        tr->timescale);
                                    int dur_ms = (int)(
                                        (mp4_u64)dur *
                                        1000 /
                                        (mp4_u64)
                                            tr->timescale);
                                    if (dur_ms < 1)
                                        dur_ms = 1;
                                    if (is_video) {
                                        if (info->nframes <
                                            maxframes) {
                                            struct mp4_frame
                                                *F =
                                                &frames[info->nframes++];
                                            F->off =
                                                (mp4_u32)
                                                off;
                                            F->len = size;
                                            F->time_ms =
                                                pts_ms;
                                            F->key =
                                                !(sflags &
                                                  0x10000);
                                        }
                                        if (pts_ms +
                                                dur_ms >
                                            *vspan)
                                            *vspan =
                                                pts_ms +
                                                dur_ms;
                                    } else {
                                        if (aframes &&
                                            info->naudio <
                                                maxaframes) {
                                            struct mp4_frame
                                                *F =
                                                &aframes[info->naudio++];
                                            F->off =
                                                (mp4_u32)
                                                off;
                                            F->len = size;
                                            F->time_ms =
                                                pts_ms;
                                            F->key = 1;
                                        } else
                                            info->audio_trunc = 1;
                                        if (pts_ms +
                                                dur_ms >
                                            *aspan)
                                            *aspan =
                                                pts_ms +
                                                dur_ms;
                                    }
                                }
                                decode_time += dur;
                                off += size;
                            }
                            next_off = off;
                            have_next = 1;
                        }
                        qp += qhdr + qbody;
                    }
                }
            }
            (void)have_tfdt;
            tp += thdr + tbody;
        }
        pos += hdr + body;
    }
    return 0;
}

/* MEDIA-S3 extended form. len = bytes actually
   present in d; total_len = declared source size
   (== len when unknown/complete). Sample-table
   frames past len but inside total_len are indexed
   for the caller's coverage check; fragment samples
   index only when complete inside len.
   allow_no_video: an AAC-only MP4 parses with
   nframes = 0 (MSE <audio> form). */
static int mp4_parse_av_ex(const mp4_u8 *d, int len,
                           int total_len,
                           struct mp4_frame *frames,
                           int maxframes,
                           struct mp4_frame *aframes,
                           int maxaframes,
                           struct mp4_info *info,
                           int allow_no_video)
{
    struct mp4_walk_state st;
    const struct mp4_track *vt = 0, *at = 0;
    int i, rc, trunc = 0, span = 0;
    int walk_len = total_len > len ? total_len : len;
    for (i = 0; i < (int)sizeof(st); i++)
        ((mp4_u8 *)&st)[i] = 0;
    for (i = 0; i < (int)sizeof(*info); i++)
        ((mp4_u8 *)info)[i] = 0;
    if (len < 8)
        return -1;
    mp4_walk(d, 0, walk_len, &st, 0, 0);
    if (!st.saw_ftyp || !st.saw_moov)
        return -1;
    /* apply trex defaults by track id */
    for (i = 0; i < st.ntracks; i++) {
        int j;
        for (j = 0; j < st.ntrex; j++)
            if (st.trex[j].id ==
                st.tracks[i].track_id) {
                st.tracks[i].trex_dur = st.trex[j].dur;
                st.tracks[i].trex_size =
                    st.trex[j].size;
                st.tracks[i].trex_flags =
                    st.trex[j].flags;
            }
    }
    for (i = 0; i < st.ntracks; i++) {
        if (st.tracks[i].kind == 1 && !vt)
            vt = &st.tracks[i];
        else if (st.tracks[i].kind == 2 && !at)
            at = &st.tracks[i];
    }
    if (vt && vt->codec != 9 && vt->codec != 11 &&
        vt->codec != 12)
        return -2; /* vp09/... refused */
    if (!vt || !vt->avcc_len) {
        if (!(allow_no_video && at &&
              at->codec == 4))
            return -2;
        vt = 0;
    }
    if (vt) {
        info->w = vt->w;
        info->h = vt->h;
        info->video_codec = vt->codec;
        info->avcc_off = vt->avcc_off;
        info->avcc_len = vt->avcc_len;
    }
    if (at) {
        info->has_audio = 1;
        info->audio_codec = at->codec == 4 ? 4 : 3;
        if (at->codec == 4) {
            info->asc_off = at->asc_off;
            info->asc_len = at->asc_len;
        }
    }
    info->fragmented = st.saw_moof;
    if (st.saw_moof ||
        (vt && !vt->stsz_off) ||
        (!vt && at && !at->stsz_off)) {
        int vspan = 0, aspan = 0, min_pts = 0,
            have_min = 0;
        info->fragmented = 1;
        rc = mp4_parse_fragments(
            d, len, vt,
            at && at->codec == 4 ? at : 0,
            frames, maxframes, aframes, maxaframes,
            info, &vspan, &aspan);
        if (rc < 0)
            return rc;
        if (vt && info->nframes == 0)
            return -3; /* init only: no media yet */
        if (!vt && info->naudio == 0)
            return -3;
        for (i = 0; i < info->nframes; i++)
            if (!have_min ||
                frames[i].time_ms < min_pts) {
                min_pts = frames[i].time_ms;
                have_min = 1;
            }
        if (!have_min && info->naudio > 0) {
            min_pts = aframes[0].time_ms;
            have_min = 1;
        }
        if (have_min && min_pts != 0) {
            for (i = 0; i < info->nframes; i++)
                frames[i].time_ms -= min_pts;
            for (i = 0; i < info->naudio; i++)
                aframes[i].time_ms -= min_pts;
            vspan -= min_pts;
            aspan -= min_pts;
        }
        info->dur_ms = vspan > aspan ? vspan : aspan;
        if (st.mv_timescale > 0 &&
            st.mv_duration > 0) {
            int mv = (int)(st.mv_duration * 1000 /
                           (mp4_u64)st.mv_timescale);
            if (mv > info->dur_ms)
                info->dur_ms = mv;
        }
        return 0;
    }
    if (vt) {
        rc = mp4_expand(d, len, walk_len, vt, frames,
                        maxframes, &trunc, &span);
        if (rc < 0)
            return rc;
        info->nframes = rc;
        info->dur_ms = span;
    }
    if (st.mv_timescale > 0 && st.mv_duration > 0) {
        int mv = (int)(st.mv_duration * 1000 /
                       (mp4_u64)st.mv_timescale);
        if (!trunc && mv > 0)
            info->dur_ms = mv;
    }
    if (at && at->codec == 4 && aframes &&
        maxaframes > 0) {
        int atrunc = 0, aspan = 0;
        int arc = mp4_expand(d, len, walk_len, at,
                             aframes, maxaframes,
                             &atrunc, &aspan);
        if (arc >= 0) {
            info->naudio = arc;
            info->audio_trunc = atrunc;
            if (!vt && aspan > info->dur_ms)
                info->dur_ms = aspan;
        } else if (vt) {
            info->audio_codec = 3;
            info->asc_len = 0;
        } else {
            return arc;
        }
    }
    return trunc ? -4 : 0;
}

static int mp4_parse_av(const mp4_u8 *d, int len,
                        struct mp4_frame *frames,
                        int maxframes,
                        struct mp4_frame *aframes,
                        int maxaframes,
                        struct mp4_info *info)
{
    return mp4_parse_av_ex(d, len, len, frames,
                           maxframes, aframes,
                           maxaframes, info, 0);
}

#endif /* MP4DEC_H */
