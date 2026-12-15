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
 * (avc1 + avcC child; mp4a + esds child, the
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
 * AAC-S1 precedent). Fragmented MP4 (moof) is
 * refused (-2: no avc1 sample table). The first
 * vide track must be avc1 - hev1/hvc1/vp09/av01 and
 * anything else is refused (-2), never misdecoded.
 * The first soun track wins; mp4a is indexed,
 * other audio codecs are reported
 * (audio_codec=3) but not indexed (silent, stated).
 * Later tracks are ignored.
 *
 * Errors: 0 ok; -1 not MP4 (no ftyp/moov);
 * -2 no avc1 video track; -3 truncated / malformed;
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
    int w, h;        /* avc1 width/height */
    int dur_ms;      /* container/track duration */
    int nframes;     /* video samples stored */
    int has_audio;   /* an audio track exists */
    int audio_codec; /* 0 none, 3 other, 4 AAC */
    int video_codec; /* 9 = avc1 (only accepted) */
    int naudio;      /* AAC samples stored */
    int audio_trunc; /* audio table filled */
    int avcc_off;    /* avcC payload offset */
    int avcc_len;    /* avcC payload length */
    int asc_off;     /* AudioSpecificConfig offset */
    int asc_len;     /* ASC length, 0 none */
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
    int codec;       /* vide: 9 avc1, -1 other;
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
            if (mp4_type_eq(type, "avc1")) {
                /* VisualSampleEntry: 8 hdr + 6 res +
                   2 dref + 16 predef/res + 2 w + 2 h
                   + 4 hres + 4 vres + 4 res + 2 frames
                   + 32 name + 2 depth + 2 predef,
                   then child boxes at +86 */
                int cpos, cend;
                tr->codec = 9;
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
                    if (mp4_type_eq(d + cpos + 4,
                                    "avcC")) {
                        tr->avcc_off =
                            base + cpos + chdr;
                        tr->avcc_len = cbody;
                    }
                    cpos += chdr + cbody;
                }
            } else {
                tr->codec = -1; /* hev1/vp09/... */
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
    int saw_ftyp, saw_moov;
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
        if (ssize <= 0 || offset > (mp4_u64)len ||
            (mp4_u64)ssize > (mp4_u64)len - offset)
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

static int mp4_parse_av(const mp4_u8 *d, int len,
                        struct mp4_frame *frames,
                        int maxframes,
                        struct mp4_frame *aframes,
                        int maxaframes,
                        struct mp4_info *info)
{
    struct mp4_walk_state st;
    const struct mp4_track *vt = 0, *at = 0;
    int i, rc, trunc = 0, span = 0;
    for (i = 0; i < (int)sizeof(st); i++)
        ((mp4_u8 *)&st)[i] = 0;
    for (i = 0; i < (int)sizeof(*info); i++)
        ((mp4_u8 *)info)[i] = 0;
    if (len < 8)
        return -1;
    mp4_walk(d, 0, len, &st, 0, 0);
    if (!st.saw_ftyp || !st.saw_moov)
        return -1;
    for (i = 0; i < st.ntracks; i++) {
        if (st.tracks[i].kind == 1 && !vt)
            vt = &st.tracks[i];
        else if (st.tracks[i].kind == 2 && !at)
            at = &st.tracks[i];
    }
    if (!vt || vt->codec != 9 || !vt->avcc_len)
        return -2;
    info->w = vt->w;
    info->h = vt->h;
    info->video_codec = 9;
    info->avcc_off = vt->avcc_off;
    info->avcc_len = vt->avcc_len;
    rc = mp4_expand(d, len, vt, frames, maxframes,
                    &trunc, &span);
    if (rc < 0)
        return rc;
    info->nframes = rc;
    info->dur_ms = span;
    if (st.mv_timescale > 0 && st.mv_duration > 0) {
        int mv = (int)(st.mv_duration * 1000 /
                       (mp4_u64)st.mv_timescale);
        if (!trunc && mv > 0)
            info->dur_ms = mv;
    }
    if (at) {
        info->has_audio = 1;
        info->audio_codec = at->codec == 4 ? 4 : 3;
        if (at->codec == 4 && aframes &&
            maxaframes > 0) {
            int atrunc = 0, aspan = 0;
            int arc = mp4_expand(d, len, at, aframes,
                                 maxaframes, &atrunc,
                                 &aspan);
            if (arc >= 0) {
                info->naudio = arc;
                info->audio_trunc = atrunc;
                info->asc_off = at->asc_off;
                info->asc_len = at->asc_len;
            } else {
                info->audio_codec = 3;
            }
        }
    }
    return trunc ? -4 : 0;
}

#endif /* MP4DEC_H */
