/* opus_ec.h - Opus range (entropy) decoder, RFC 6716
 * section 4.1. Shared by the SILK and CELT halves of
 * the OPUS-S1 decoder: one ec_dec state runs over the
 * whole packet (SILK first, then CELT in hybrid mode;
 * raw bits are read from the packet tail).
 *
 * Float TU only (compiled with the JS group flags like
 * mediadec.c); ui.c never includes this. */
#ifndef OPUS_EC_H
#define OPUS_EC_H

typedef unsigned int ec_u32;
#define EC_UNUSED __attribute__((unused))

struct ec_dec {
    const unsigned char *buf;
    int storage;    /* packet byte length */
    int end_offs;   /* bytes consumed from the tail */
    ec_u32 end_window;
    int nend_bits;
    int nbits_total;
    int offs;       /* bytes consumed from the head */
    ec_u32 rng;
    ec_u32 val;
    int rem;
    int error;
};

#define EC_CODE_BOT (1u << 23)
#define EC_CODE_TOP (1u << 31)

static int EC_UNUSED ec_read_byte(struct ec_dec *d)
{
    return d->offs < d->storage ? d->buf[d->offs++] : 0;
}
static int EC_UNUSED ec_read_byte_from_end(struct ec_dec *d)
{
    return d->end_offs < d->storage
               ? d->buf[d->storage - ++d->end_offs]
               : 0;
}
static void EC_UNUSED ec_dec_normalize(struct ec_dec *d)
{
    while (d->rng <= EC_CODE_BOT) {
        int sym;
        d->nbits_total += 8;
        d->rng <<= 8;
        sym = d->rem;
        d->rem = ec_read_byte(d);
        sym = ((sym << 8) | d->rem) >> 1;
        d->val = (d->val << 8) + (255u & ~(ec_u32)sym);
    }
}
static void EC_UNUSED ec_dec_init(struct ec_dec *d,
                        const unsigned char *buf, int len)
{
    d->buf = buf;
    d->storage = len;
    d->end_offs = 0;
    d->end_window = 0;
    d->nend_bits = 0;
    /* EC_CODE_BITS+1 - ((32-7)/8)*8 = 33-24 = 9 */
    d->nbits_total = 9;
    d->offs = 0;
    d->rng = 128;
    d->rem = ec_read_byte(d);
    d->val = d->rng - 1 - (ec_u32)(d->rem >> 1);
    d->error = 0;
    ec_dec_normalize(d);
}
/* cumulative frequency of the next symbol, in [0,ft) */
static ec_u32 EC_UNUSED ec_decode(struct ec_dec *d, ec_u32 ft)
{
    ec_u32 s = d->rng / ft;
    ec_u32 fs = d->val / s + 1;
    if (fs > ft)
        fs = ft;
    return ft - fs;
}
static void EC_UNUSED ec_update(struct ec_dec *d, ec_u32 fl,
                      ec_u32 fh, ec_u32 ft)
{
    ec_u32 s = d->rng / ft;
    if (fl > 0) {
        d->val -= s * (ft - fh);
        d->rng = s * (fh - fl);
    } else {
        d->rng -= s * (ft - fh);
    }
    ec_dec_normalize(d);
}
static int EC_UNUSED ec_dec_bit_logp(struct ec_dec *d, int logp)
{
    ec_u32 r = d->rng >> logp;
    int bit = d->val < r;
    if (!bit)
        d->val -= r;
    d->rng = bit ? r : d->rng - r;
    ec_dec_normalize(d);
    return bit;
}
/* icdf: decreasing table, last entry 0, scaled by
   1<<ftb. Returns the symbol index. */
static int EC_UNUSED ec_dec_icdf(struct ec_dec *d,
                       const unsigned char *icdf, int ftb)
{
    ec_u32 r = d->rng >> ftb;
    ec_u32 s = d->rng, t;
    int ret = -1;
    do {
        t = s;
        s = r * icdf[++ret];
    } while (d->val < s);
    d->val -= s;
    d->rng = t - s;
    ec_dec_normalize(d);
    return ret;
}
static ec_u32 EC_UNUSED ec_dec_bits(struct ec_dec *d, int nb)
{
    ec_u32 ret;
    if (nb == 0)
        return 0;
    while (d->nend_bits < nb) {
        d->end_window |=
            (ec_u32)ec_read_byte_from_end(d)
            << d->nend_bits;
        d->nend_bits += 8;
    }
    ret = d->end_window & ((1u << nb) - 1u);
    d->end_window >>= nb;
    d->nend_bits -= nb;
    d->nbits_total += nb;
    return ret;
}
static int EC_UNUSED ec_ilog(ec_u32 v)
{
    int n = 0;
    while (v) {
        n++;
        v >>= 1;
    }
    return n;
}
static ec_u32 EC_UNUSED ec_dec_uint(struct ec_dec *d, ec_u32 ft)
{
    int ftb = ec_ilog(ft - 1);
    ec_u32 s, t;
    if (ftb > 8) {
        ftb -= 8;
        s = ec_decode(d, ((ft - 1) >> ftb) + 1);
        ec_update(d, s, s + 1, ((ft - 1) >> ftb) + 1);
        t = (s << ftb) | ec_dec_bits(d, ftb);
        if (t <= ft - 1)
            return t;
        d->error = 1;
        return ft - 1;
    }
    s = ec_decode(d, ft);
    ec_update(d, s, s + 1, ft);
    return s;
}
static int EC_UNUSED ec_tell(struct ec_dec *d)
{
    return d->nbits_total - ec_ilog(d->rng);
}
/* fractional tell in 1/8-bit units (RFC ec_tell_frac) */
static int EC_UNUSED ec_tell_frac(struct ec_dec *d)
{
    static const unsigned short correction[8] = {
        35733, 38967, 42495, 46340, 50535, 55109, 60097,
        65535
    };
    ec_u32 r = d->rng;
    int l, b;
    l = ec_ilog(r);
    r >>= (l - 16);
    b = (int)(r >> 12) - 8;
    b += (r > correction[b]) ? 1 : 0;
    l = (l << 3) + b;
    return (d->nbits_total << 3) - l;
}

#endif /* OPUS_EC_H */
