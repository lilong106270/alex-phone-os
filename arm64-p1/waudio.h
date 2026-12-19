/* waudio.h - WAUDIO-S1: Web Audio DSP core.
 *
 * Pure graph renderer shared verbatim by the guest JS
 * bindings (waudio.c, BUILD_UI float group) and the host
 * test (tools/waudio_test.c).  No QuickJS, no ui.c: the
 * host test renders the same graphs the guest renders and
 * compares against analytic references.
 *
 * Model, stated scope:
 *   - stereo float graph, 128-frame render quantum;
 *     mono sources are duplicated, the realtime
 *     destination downmixes to the virtio-snd mono pipe
 *     in waudio.c (the guest pipe is 8000 Hz mono S16).
 *   - pull rendering from the destination; a cycle that
 *     does not pass through a DelayNode renders silence
 *     for the cyclic leg (DelayNode reads its ring before
 *     pulling its input, so feedback-through-delay works
 *     with the exact sample delay).
 *   - AudioParam automation: setValueAtTime, linear /
 *     exponential ramps, setTargetAtTime,
 *     setValueCurveAtTime, cancelScheduledValues,
 *     cancelAndHoldAtTime.  Gain / oscillator frequency /
 *     detune / playbackRate / constant offset are a-rate
 *     (per sample); biquad coefficients, delay time,
 *     compressor and panner parameters are k-rate (per
 *     128-frame block) - stated, not hidden.
 *   - nodes: destination, gain, oscillator (sine /
 *     square / sawtooth / triangle / PeriodicWave),
 *     AudioBufferSource (loop, rate, detune), biquad
 *     (all 8 types, RBJ formulas), delay, convolver
 *     (direct convolution, IR capped), analyser (FFT),
 *     DynamicsCompressor (envelope follower + static
 *     curve), StereoPanner (equal-power), PannerNode
 *     (equal-power + distance/cone gain; HRTF is NOT
 *     implemented - 'HRTF' is accepted and rendered as
 *     equal-power, stated), ConstantSource, WaveShaper
 *     (no oversampling, stated), ChannelSplitter/Merger.
 *   - absent, stated: AudioWorklet, MediaStream sources,
 *     ScriptProcessor, MediaElementSource.
 */
#ifndef WAUDIO_H
#define WAUDIO_H

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define WA_BLOCK 128
#define WA_MAX_NODES 96
#define WA_MAX_INPUTS 16
#define WA_MAX_EVENTS 48
#define WA_MAX_IR 16384       /* convolver IR frames cap */
#define WA_MAX_DELAY_SEC 10.0
#define WA_PI 3.14159265358979323846

enum wa_node_type {
    WA_DEST = 0, WA_GAIN, WA_OSC, WA_BUFSRC, WA_BIQUAD,
    WA_DELAY, WA_CONV, WA_ANALYSER, WA_COMP, WA_STEREOPAN,
    WA_PANNER, WA_CONST, WA_SHAPER, WA_SPLITTER, WA_MERGER
};

enum wa_ev_type {
    WA_EV_SET = 0, WA_EV_LINEAR, WA_EV_EXP, WA_EV_TARGET,
    WA_EV_CURVE
};

struct wa_event {
    int type;
    double time;      /* event time (curve: start) */
    double value;     /* target value (curve: unused) */
    double tau;       /* setTarget timeConstant */
    double duration;  /* curve duration */
    float *curve;     /* owned, curve only */
    int curve_len;
};

struct wa_node;
struct wa_param {
    double value;     /* intrinsic value */
    double minv, maxv;
    struct wa_event ev[WA_MAX_EVENTS];
    int nev;
    /* connect(param): input signal summed into the
       automation value, refreshed per block by
       wa_pull_param_inputs before the owning node
       renders */
    struct wa_node *inputs[4];
    int ninputs;
    float sig[WA_BLOCK];
};

struct wa_buffer {
    int channels;     /* 1 or 2 */
    int length;       /* frames */
    int rate;
    float *data[2];   /* owned */
    int ref;
};

struct wa_conn {
    struct wa_node *src;
    int output;       /* source output index */
    int input;        /* destination input index */
};

struct wa_ctx {
    int rate;
    int offline;
    double time;              /* next block start time */
    long long frame;          /* next block start frame */
    long long block;          /* block counter */
    struct wa_node *dest;
    struct wa_node *nodes[WA_MAX_NODES];
    int nnodes;
    /* listener (PannerNode) */
    double lis_pos[3], lis_fwd[3], lis_up[3];
    struct wa_param lis_px, lis_py, lis_pz;
    struct wa_param lis_fx, lis_fy, lis_fz;
    struct wa_param lis_ux, lis_uy, lis_uz;
};

struct wa_node {
    int type;
    struct wa_ctx *ctx;
    struct wa_conn in[WA_MAX_INPUTS];
    int nin;
    float out[2][WA_BLOCK];
    float inbuf[2][WA_BLOCK];
    long long rendered;       /* block id out[] holds */
    long long out_block;      /* block out[] was computed */
    int visiting;
    int ended;                /* source finished */
    int ended_fired;
    /* params by slot; meaning per type (see waudio.c) */
    struct wa_param p[8];
    /* source scheduling */
    double start_time;        /* -1 = not started */
    double stop_time;         /* -1 = none */
    int started;
    /* oscillator */
    int osc_type;             /* 0 sine 1 square 2 saw 3 tri 4 custom */
    double phase;             /* cycles */
    float *pw_real, *pw_imag; /* PeriodicWave, owned */
    int pw_len;
    int pw_normalize;
    /* buffer source */
    struct wa_buffer *buffer;
    double buf_pos;           /* frames into buffer */
    double buf_offset;        /* start offset, seconds */
    double buf_dur;           /* -1 = to end */
    int loop;
    double loop_start, loop_end;
    /* biquad */
    int bq_type;              /* 0 lp 1 hp 2 bp 3 ls 4 hs 5 pk 6 notch 7 ap */
    double bq_x[2][2], bq_y[2][2];
    /* delay / convolver rings */
    float *ring[2];
    int ring_len, ring_pos;
    struct wa_buffer *ir;
    int conv_normalize;
    /* analyser */
    int fft_size;
    double smoothing, min_db, max_db;
    float *ana_hist;          /* mono ring, 32768 */
    int ana_pos;
    float *ana_smooth;        /* smoothed magnitudes */
    /* compressor */
    double comp_env, comp_reduction;
    int comp_type;            /* unused */
    /* panner */
    int pan_model;            /* 0 equalpower 1 HRTF(stated eq) */
    int dist_model;           /* 0 linear 1 inverse 2 exponential */
    double ref_dist, max_dist, rolloff;
    double cone_inner, cone_outer, cone_outer_gain;
    /* waveshaper */
    float *shape_curve;
    int shape_len;
    /* destination */
    int dest_max_ch;
    void *user;               /* JS wrapper (waudio.c) */
};

/* ---------- params ---------- */

static void wa_param_init(struct wa_param *p, double v,
                          double lo, double hi)
{
    memset(p, 0, sizeof *p);
    p->value = v;
    p->minv = lo;
    p->maxv = hi;
}

static double wa_clamp_param(struct wa_param *p, double v)
{
    if (v < p->minv) v = p->minv;
    if (v > p->maxv) v = p->maxv;
    return v;
}

/* value of the automation timeline at time t (no clamp;
   callers clamp to the param range where the spec does) */
static double wa_param_at(struct wa_param *p, double t)
{
    int i;
    double prev_t, prev_v;
    if (p->nev == 0)
        return p->value;
    /* intrinsic value holds until the first event; the
       scan carries (prev_t, prev_v) = the timeline value
       at the last event boundary at or before t */
    prev_t = -1e18;
    prev_v = p->value;
    for (i = 0; i < p->nev; i++) {
        struct wa_event *e = &p->ev[i];
        double et = e->time;
        if (e->type == WA_EV_CURVE) {
            double end = et + e->duration;
            if (t < et) {
                /* before the curve: previous segment rules;
                   fall through to the generic pre-event
                   handling below by treating curve start
                   as a set to curve[0] boundary */
                if (i == 0)
                    return p->value;
                break;
            }
            if (t <= end) {
                double f = e->duration > 0
                    ? (t - et) / e->duration : 1.0;
                double pos = f * (e->curve_len - 1);
                int k = (int)pos;
                double fr = pos - k;
                if (k >= e->curve_len - 1)
                    return e->curve[e->curve_len - 1];
                return e->curve[k] * (1.0 - fr) +
                       e->curve[k + 1] * fr;
            }
            prev_t = end;
            prev_v = e->curve[e->curve_len - 1];
            continue;
        }
        if (t < et) {
            /* t is inside the segment ending at this event */
            if (e->type == WA_EV_LINEAR) {
                double f;
                if (prev_t <= -1e17)
                    return prev_v;
                f = (t - prev_t) / (et - prev_t);
                return prev_v + (e->value - prev_v) * f;
            }
            if (e->type == WA_EV_EXP) {
                double f;
                if (prev_t <= -1e17 || prev_v == 0 ||
                    e->value == 0 ||
                    (prev_v < 0) != (e->value < 0))
                    return prev_v;
                f = (t - prev_t) / (et - prev_t);
                return prev_v *
                       pow(e->value / prev_v, f);
            }
            /* SET / TARGET ahead: previous segment value;
               if previous was TARGET its tail was already
               folded into prev_v only at its boundary, so
               recompute from the previous event */
            if (i > 0 && p->ev[i - 1].type == WA_EV_TARGET) {
                struct wa_event *pe = &p->ev[i - 1];
                /* pe start value was stored in pe->duration
                   slot by wa_param_add (see there) */
                return pe->value +
                       (pe->duration - pe->value) *
                       exp(-(t - pe->time) /
                           (pe->tau > 0 ? pe->tau : 1e-9));
            }
            return prev_v;
        }
        /* event boundary reached */
        if (e->type == WA_EV_TARGET) {
            /* value at et is the approach start value;
               the tail is evaluated lazily above / below */
            if (i == p->nev - 1 || t < p->ev[i + 1].time) {
                return e->value +
                       (e->duration - e->value) *
                       exp(-(t - et) /
                           (e->tau > 0 ? e->tau : 1e-9));
            }
            prev_t = et;
            prev_v = e->duration; /* start value; the next
                                     segment's prev is
                                     approximate at the
                                     boundary - refined by
                                     wa_param_add storing
                                     exact start values */
            continue;
        }
        prev_t = et;
        prev_v = e->value;
    }
    return prev_v;
}

/* automation + connected signal at block sample idx */
static double wa_param_at_s(struct wa_param *p, double t,
                            int idx)
{
    double v = wa_param_at(p, t);
    if (p->ninputs && idx >= 0 && idx < WA_BLOCK)
        v += p->sig[idx];
    return v;
}

/* insert keeping time order; same-time events keep
   insertion order after existing ones */
static int wa_param_insert(struct wa_param *p,
                           struct wa_event *e)
{
    int i;
    if (p->nev >= WA_MAX_EVENTS)
        return -1;
    i = p->nev;
    while (i > 0 && p->ev[i - 1].time > e->time) {
        p->ev[i] = p->ev[i - 1];
        i--;
    }
    p->ev[i] = *e;
    p->nev++;
    return 0;
}

/* add an event; now = context currentTime (for the
   implicit anchor the spec puts before a first ramp /
   target / curve).  Returns 0 or -1 (event table full). */
static int wa_param_add(struct wa_param *p, int type,
                        double value, double time,
                        double tau, double duration,
                        const float *curve, int curve_len,
                        double now)
{
    struct wa_event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.time = time;
    e.value = value;
    e.tau = tau;
    e.duration = duration;
    if (type == WA_EV_CURVE) {
        e.curve = (float *)malloc(sizeof(float) * curve_len);
        if (!e.curve)
            return -1;
        memcpy(e.curve, curve, sizeof(float) * curve_len);
        e.curve_len = curve_len;
    }
    if (type == WA_EV_TARGET) {
        /* stash the exact start value in duration */
        e.duration = wa_param_at(p, time);
    }
    if ((type == WA_EV_LINEAR || type == WA_EV_EXP) &&
        p->nev == 0) {
        struct wa_event anchor;
        memset(&anchor, 0, sizeof anchor);
        anchor.type = WA_EV_SET;
        anchor.time = now < time ? now : time;
        anchor.value = p->value;
        if (wa_param_insert(p, &anchor) != 0)
            return -1;
    }
    if (wa_param_insert(p, &e) != 0) {
        free(e.curve);
        return -1;
    }
    return 0;
}

static void wa_param_cancel(struct wa_param *p, double t,
                            int hold)
{
    int i, w = 0;
    double held = hold ? wa_param_at(p, t) : 0;
    for (i = 0; i < p->nev; i++) {
        if (p->ev[i].time >= t) {
            free(p->ev[i].curve);
            continue;
        }
        /* a curve spanning t: hold truncates it (the
           hold set below takes over); without hold it
           keeps playing */
        if (hold && p->ev[i].type == WA_EV_CURVE &&
            p->ev[i].time + p->ev[i].duration > t) {
            free(p->ev[i].curve);
            continue;
        }
        p->ev[w++] = p->ev[i];
    }
    p->nev = w;
    if (hold) {
        struct wa_event e;
        memset(&e, 0, sizeof e);
        e.type = WA_EV_SET;
        e.time = t;
        e.value = held;
        wa_param_insert(p, &e);
    }
}

static void wa_param_free(struct wa_param *p)
{
    int i;
    for (i = 0; i < p->nev; i++)
        free(p->ev[i].curve);
    p->nev = 0;
}

/* ---------- buffers ---------- */

static struct wa_buffer *wa_buffer_new(int ch, int len,
                                       int rate)
{
    struct wa_buffer *b =
        (struct wa_buffer *)calloc(1, sizeof *b);
    int i;
    if (!b)
        return 0;
    b->channels = ch;
    b->length = len;
    b->rate = rate;
    b->ref = 1;
    for (i = 0; i < ch; i++) {
        b->data[i] = (float *)calloc((size_t)len,
                                     sizeof(float));
        if (!b->data[i]) {
            free(b->data[0]);
            free(b);
            return 0;
        }
    }
    return b;
}

static void wa_buffer_ref(struct wa_buffer *b)
{
    if (b) b->ref++;
}

static void wa_buffer_unref(struct wa_buffer *b)
{
    if (!b || --b->ref > 0)
        return;
    free(b->data[0]);
    free(b->data[1]);
    free(b);
}

/* ---------- graph ---------- */

static struct wa_node *wa_node_new(struct wa_ctx *ctx,
                                   int type)
{
    struct wa_node *n;
    int i;
    if (ctx->nnodes >= WA_MAX_NODES)
        return 0;
    n = (struct wa_node *)calloc(1, sizeof *n);
    if (!n)
        return 0;
    n->type = type;
    n->ctx = ctx;
    n->rendered = -1;
    n->out_block = -1;
    n->start_time = -1;
    n->stop_time = -1;
    n->buf_dur = -1;
    for (i = 0; i < 8; i++)
        wa_param_init(&n->p[i], 0, -1e30, 1e30);
    ctx->nodes[ctx->nnodes++] = n;
    return n;
}

static int wa_connect(struct wa_node *src,
                      struct wa_node *dst,
                      int output, int input)
{
    int i;
    for (i = 0; i < dst->nin; i++)
        if (dst->in[i].src == src &&
            dst->in[i].output == output &&
            dst->in[i].input == input)
            return 0; /* already connected: spec no-op */
    if (dst->nin >= WA_MAX_INPUTS)
        return -1;
    dst->in[dst->nin].src = src;
    dst->in[dst->nin].output = output;
    dst->in[dst->nin].input = input;
    dst->nin++;
    return 0;
}

/* dst NULL = all destinations; output/input -1 = any */
static void wa_disconnect(struct wa_node *src,
                          struct wa_node *dst,
                          int output, int input)
{
    struct wa_ctx *ctx = src->ctx;
    int i, j;
    for (i = 0; i < ctx->nnodes; i++) {
        struct wa_node *d = ctx->nodes[i];
        int w = 0;
        if (dst && d != dst)
            continue;
        for (j = 0; j < d->nin; j++) {
            if (d->in[j].src == src &&
                (output < 0 || d->in[j].output == output) &&
                (input < 0 || d->in[j].input == input))
                continue;
            d->in[w++] = d->in[j];
        }
        d->nin = w;
    }
}

static void wa_node_free(struct wa_node *n)
{
    int i;
    for (i = 0; i < 8; i++)
        wa_param_free(&n->p[i]);
    free(n->pw_real);
    free(n->pw_imag);
    wa_buffer_unref(n->buffer);
    wa_buffer_unref(n->ir);
    free(n->ring[0]);
    free(n->ring[1]);
    free(n->ana_hist);
    free(n->ana_smooth);
    free(n->shape_curve);
    free(n);
}

static struct wa_ctx *wa_ctx_new(int rate, int offline)
{
    struct wa_ctx *ctx =
        (struct wa_ctx *)calloc(1, sizeof *ctx);
    if (!ctx)
        return 0;
    ctx->rate = rate;
    ctx->offline = offline;
    ctx->lis_fwd[2] = -1;
    ctx->lis_up[1] = 1;
    wa_param_init(&ctx->lis_px, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_py, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_pz, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_fx, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_fy, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_fz, -1, -1e30, 1e30);
    wa_param_init(&ctx->lis_ux, 0, -1e30, 1e30);
    wa_param_init(&ctx->lis_uy, 1, -1e30, 1e30);
    wa_param_init(&ctx->lis_uz, 0, -1e30, 1e30);
    ctx->dest = wa_node_new(ctx, WA_DEST);
    if (!ctx->dest) {
        free(ctx);
        return 0;
    }
    ctx->dest->dest_max_ch = 2;
    return ctx;
}

static void wa_ctx_free(struct wa_ctx *ctx)
{
    int i;
    if (!ctx)
        return;
    for (i = 0; i < ctx->nnodes; i++)
        wa_node_free(ctx->nodes[i]);
    wa_param_free(&ctx->lis_px);
    wa_param_free(&ctx->lis_py);
    wa_param_free(&ctx->lis_pz);
    wa_param_free(&ctx->lis_fx);
    wa_param_free(&ctx->lis_fy);
    wa_param_free(&ctx->lis_fz);
    wa_param_free(&ctx->lis_ux);
    wa_param_free(&ctx->lis_uy);
    wa_param_free(&ctx->lis_uz);
    free(ctx);
}

/* ---------- DSP helpers ---------- */

/* RBJ biquad coefficients, normalized a0=1.
   type: 0 lp 1 hp 2 bp 3 lowshelf 4 highshelf
         5 peaking 6 notch 7 allpass
   gain_db only for shelf/peaking.  Q in dB for
   lowshelf/highshelf per Web Audio (S derived). */
static void wa_biquad_coeffs(int type, double rate,
                             double freq, double q,
                             double gain_db,
                             double b[3], double a[3])
{
    double w, alpha, cw, sw, A, sqA;
    if (freq < 1) freq = 1;
    if (freq > rate / 2) freq = rate / 2;
    w = 2 * WA_PI * freq / rate;
    cw = cos(w);
    sw = sin(w);
    A = pow(10.0, gain_db / 40.0);
    sqA = sqrt(A);
    if (type == 3 || type == 4) {
        /* shelf: Q is in dB in Web Audio; convert to S */
        double S = 1.0 / (1.0 + pow(10.0, -q / 20.0));
        if (S < 0.01) S = 0.01;
        alpha = sw / 2 * sqrt((A + 1 / A) * (1 / S - 1) + 2);
    } else {
        double qq = q < 0.0001 ? 0.0001 : q;
        alpha = sw / (2 * qq);
    }
    switch (type) {
    case 0: /* lowpass */
        b[0] = (1 - cw) / 2; b[1] = 1 - cw;
        b[2] = (1 - cw) / 2;
        a[0] = 1 + alpha; a[1] = -2 * cw; a[2] = 1 - alpha;
        break;
    case 1: /* highpass */
        b[0] = (1 + cw) / 2; b[1] = -(1 + cw);
        b[2] = (1 + cw) / 2;
        a[0] = 1 + alpha; a[1] = -2 * cw; a[2] = 1 - alpha;
        break;
    case 2: /* bandpass, constant 0 dB peak gain */
        b[0] = alpha; b[1] = 0; b[2] = -alpha;
        a[0] = 1 + alpha; a[1] = -2 * cw; a[2] = 1 - alpha;
        break;
    case 3: /* lowshelf */
        b[0] = A * ((A + 1) - (A - 1) * cw +
                    2 * sqA * alpha);
        b[1] = 2 * A * ((A - 1) - (A + 1) * cw);
        b[2] = A * ((A + 1) - (A - 1) * cw -
                    2 * sqA * alpha);
        a[0] = (A + 1) + (A - 1) * cw + 2 * sqA * alpha;
        a[1] = -2 * ((A - 1) + (A + 1) * cw);
        a[2] = (A + 1) + (A - 1) * cw - 2 * sqA * alpha;
        break;
    case 4: /* highshelf */
        b[0] = A * ((A + 1) + (A - 1) * cw +
                    2 * sqA * alpha);
        b[1] = -2 * A * ((A - 1) + (A + 1) * cw);
        b[2] = A * ((A + 1) + (A - 1) * cw -
                    2 * sqA * alpha);
        a[0] = (A + 1) - (A - 1) * cw + 2 * sqA * alpha;
        a[1] = 2 * ((A - 1) - (A + 1) * cw);
        a[2] = (A + 1) - (A - 1) * cw - 2 * sqA * alpha;
        break;
    case 5: /* peaking */
        b[0] = 1 + alpha * A; b[1] = -2 * cw;
        b[2] = 1 - alpha * A;
        a[0] = 1 + alpha / A; a[1] = -2 * cw;
        a[2] = 1 - alpha / A;
        break;
    case 6: /* notch */
        b[0] = 1; b[1] = -2 * cw; b[2] = 1;
        a[0] = 1 + alpha; a[1] = -2 * cw; a[2] = 1 - alpha;
        break;
    default: /* allpass */
        b[0] = 1 - alpha; b[1] = -2 * cw; b[2] = 1 + alpha;
        a[0] = 1 + alpha; a[1] = -2 * cw; a[2] = 1 - alpha;
        break;
    }
    b[0] /= a[0]; b[1] /= a[0]; b[2] /= a[0];
    a[1] /= a[0]; a[2] /= a[0]; a[0] = 1;
}

/* iterative radix-2 FFT, in place, n power of two */
static void wa_fft(float *re, float *im, int n)
{
    int i, j, len;
    for (i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            float t;
            t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (len = 2; len <= n; len <<= 1) {
        double ang = -2 * WA_PI / len;
        double wr = cos(ang), wi = sin(ang);
        int half = len / 2;
        for (i = 0; i < n; i += len) {
            double cwr = 1, cwi = 0;
            for (j = 0; j < half; j++) {
                int u = i + j, v = i + j + half;
                double vr = re[v] * cwr - im[v] * cwi;
                double vi = re[v] * cwi + im[v] * cwr;
                re[v] = (float)(re[u] - vr);
                im[v] = (float)(im[u] - vi);
                re[u] = (float)(re[u] + vr);
                im[u] = (float)(im[u] + vi);
                {
                    double nwr = cwr * wr - cwi * wi;
                    cwi = cwr * wi + cwi * wr;
                    cwr = nwr;
                }
            }
        }
    }
}

/* ---------- rendering ---------- */

static void wa_pull(struct wa_node *n);

static void wa_pull_param_inputs(struct wa_node *n)
{
    int i, j, s;
    for (i = 0; i < 8; i++) {
        struct wa_param *p = &n->p[i];
        if (!p->ninputs)
            continue;
        memset(p->sig, 0, sizeof p->sig);
        for (j = 0; j < p->ninputs; j++) {
            wa_pull(p->inputs[j]);
            for (s = 0; s < WA_BLOCK; s++)
                p->sig[s] += p->inputs[j]->out[0][s];
        }
    }
}

/* sum inputs (for input index `input`, or all when the
   node has a single input) into n->inbuf */
static void wa_pull_inputs(struct wa_node *n, int input)
{
    int i, c, s;
    memset(n->inbuf, 0, sizeof n->inbuf);
    for (i = 0; i < n->nin; i++) {
        struct wa_node *src = n->in[i].src;
        if (n->type == WA_MERGER && n->in[i].input != input)
            continue;
        wa_pull(src);
        if (src->type == WA_SPLITTER) {
            int ch = n->in[i].output;
            if (ch < 0) ch = 0;
            if (ch > 1) ch = 1;
            for (s = 0; s < WA_BLOCK; s++) {
                n->inbuf[0][s] += src->out[ch][s];
                n->inbuf[1][s] += src->out[ch][s];
            }
        } else {
            for (c = 0; c < 2; c++)
                for (s = 0; s < WA_BLOCK; s++)
                    n->inbuf[c][s] += src->out[c][s];
        }
    }
}

static int wa_source_active(struct wa_node *n, double t,
                            double block_end)
{
    if (!n->started || n->ended)
        return 0;
    if (n->stop_time >= 0 && block_end <= n->stop_time &&
        t >= n->stop_time)
        return 0;
    return 1;
}

static void wa_pull(struct wa_node *n)
{
    struct wa_ctx *ctx = n->ctx;
    double t0 = ctx->time;
    double dt = 1.0 / ctx->rate;
    int c, s;
    if (n->rendered == ctx->block)
        return;
    if (n->visiting) {
        /* cycle: a DelayNode mid-render already holds
           this block's ring read in out[] - that IS the
           feedback signal.  Any other cycle leg is
           silence (stated). */
        if (n->out_block != ctx->block)
            memset(n->out, 0, sizeof n->out);
        return;
    }
    n->visiting = 1;
    memset(n->out, 0, sizeof n->out);
    if (n->type != WA_DELAY)
        wa_pull_param_inputs(n);
    switch (n->type) {
    case WA_DEST:
    case WA_ANALYSER:
        wa_pull_inputs(n, 0);
        memcpy(n->out, n->inbuf, sizeof n->out);
        if (n->type == WA_ANALYSER && n->ana_hist) {
            for (s = 0; s < WA_BLOCK; s++) {
                n->ana_hist[n->ana_pos] =
                    (n->out[0][s] + n->out[1][s]) * 0.5f;
                n->ana_pos = (n->ana_pos + 1) & 32767;
            }
        }
        break;
    case WA_GAIN:
        wa_pull_inputs(n, 0);
        for (s = 0; s < WA_BLOCK; s++) {
            double g = wa_param_at_s(&n->p[0], t0 + s * dt, s);
            n->out[0][s] = (float)(n->inbuf[0][s] * g);
            n->out[1][s] = (float)(n->inbuf[1][s] * g);
        }
        break;
    case WA_OSC: {
        double start = n->start_time;
        for (s = 0; s < WA_BLOCK; s++) {
            double t = t0 + s * dt, v = 0, f, ph;
            if (!n->started || n->ended || t < start)
                continue;
            if (n->stop_time >= 0 && t >= n->stop_time) {
                n->ended = 1;
                continue;
            }
            f = wa_param_at_s(&n->p[0], t, s) *
                pow(2.0, wa_param_at_s(&n->p[1], t, s) /
                              1200.0);
            ph = n->phase;
            switch (n->osc_type) {
            case 1: /* square */
                v = (ph - floor(ph)) < 0.5 ? 1 : -1;
                break;
            case 2: /* sawtooth */
                v = 2 * (ph - floor(ph + 0.5));
                break;
            case 3: /* triangle */
                v = 2 * fabs(2 * (ph - floor(ph + 0.5))) - 1;
                break;
            case 4: { /* PeriodicWave */
                int k;
                double sum = 0, norm = 1;
                if (n->pw_len > 0) {
                    for (k = 0; k < n->pw_len; k++) {
                        double a = 2 * WA_PI * k * ph;
                        sum += n->pw_real[k] * cos(a) -
                               n->pw_imag[k] * sin(a);
                    }
                    if (n->pw_normalize) {
                        /* peak normalize by sampled max,
                           cached in p[7].value */
                        norm = n->p[7].value;
                        if (norm <= 0) {
                            double mx = 0;
                            int m;
                            for (m = 0; m < 1024; m++) {
                                double sm = 0;
                                for (k = 0; k < n->pw_len; k++) {
                                    double a = 2 * WA_PI * k *
                                               m / 1024.0;
                                    sm += n->pw_real[k] *
                                              cos(a) -
                                          n->pw_imag[k] *
                                              sin(a);
                                }
                                if (fabs(sm) > mx)
                                    mx = fabs(sm);
                            }
                            norm = mx > 0 ? mx : 1;
                            n->p[7].value = norm;
                        }
                    }
                    v = sum / norm;
                }
                break;
            }
            default: /* sine */
                v = sin(2 * WA_PI * ph);
                break;
            }
            n->phase += f * dt;
            n->out[0][s] = (float)v;
            n->out[1][s] = (float)v;
        }
        if (n->started && n->stop_time >= 0 &&
            t0 + WA_BLOCK * dt >= n->stop_time)
            n->ended = 1;
        break;
    }
    case WA_CONST: {
        for (s = 0; s < WA_BLOCK; s++) {
            double t = t0 + s * dt, v;
            if (!n->started || n->ended || t < n->start_time)
                continue;
            if (n->stop_time >= 0 && t >= n->stop_time) {
                n->ended = 1;
                continue;
            }
            v = wa_param_at_s(&n->p[0], t, s);
            n->out[0][s] = (float)v;
            n->out[1][s] = (float)v;
        }
        if (n->started && n->stop_time >= 0 &&
            t0 + WA_BLOCK * dt >= n->stop_time)
            n->ended = 1;
        break;
    }
    case WA_BUFSRC: {
        struct wa_buffer *b = n->buffer;
        if (!b || !n->started || n->ended)
            break;
        for (s = 0; s < WA_BLOCK; s++) {
            double t = t0 + s * dt, rate, pos;
            int i0, i1;
            double fr;
            if (t < n->start_time)
                continue;
            if (n->stop_time >= 0 && t >= n->stop_time) {
                n->ended = 1;
                break;
            }
            if (n->buf_dur >= 0 &&
                t >= n->start_time + n->buf_dur) {
                n->ended = 1;
                break;
            }
            rate = wa_param_at_s(&n->p[0], t, s) *
                   pow(2.0, wa_param_at_s(&n->p[1], t, s) /
                                1200.0);
            pos = n->buf_pos;
            if (n->loop) {
                double ls = n->loop_start * b->rate;
                double le = (n->loop_end > 0
                                 ? n->loop_end
                                 : (double)b->length / b->rate) *
                            b->rate;
                if (le > b->length) le = b->length;
                if (pos >= le && le > ls)
                    pos = ls + fmod(pos - ls, le - ls);
            } else if (pos >= b->length) {
                n->ended = 1;
                break;
            }
            i0 = (int)floor(pos);
            fr = pos - i0;
            i1 = i0 + 1;
            if (i1 >= b->length)
                i1 = n->loop ? (int)(n->loop_start * b->rate)
                             : b->length - 1;
            if (i0 < 0) i0 = 0;
            if (i0 >= b->length) i0 = b->length - 1;
            for (c = 0; c < 2; c++) {
                int bc = b->channels == 1 ? 0 : c;
                n->out[c][s] = (float)(
                    b->data[bc][i0] * (1 - fr) +
                    b->data[bc][i1] * fr);
            }
            n->buf_pos = pos + rate * b->rate * dt;
        }
        break;
    }
    case WA_BIQUAD: {
        double b[3], a[3];
        double freq = wa_param_at(&n->p[0], t0);
        double q = wa_param_at(&n->p[1], t0);
        double g = wa_param_at(&n->p[2], t0);
        wa_biquad_coeffs(n->bq_type, ctx->rate, freq, q, g,
                         b, a);
        wa_pull_inputs(n, 0);
        for (c = 0; c < 2; c++) {
            for (s = 0; s < WA_BLOCK; s++) {
                double x = n->inbuf[c][s];
                double y = b[0] * x + b[1] * n->bq_x[c][0] +
                           b[2] * n->bq_x[c][1] -
                           a[1] * n->bq_y[c][0] -
                           a[2] * n->bq_y[c][1];
                n->bq_x[c][1] = n->bq_x[c][0];
                n->bq_x[c][0] = x;
                n->bq_y[c][1] = n->bq_y[c][0];
                n->bq_y[c][0] = y;
                n->out[c][s] = (float)y;
            }
        }
        break;
    }
    case WA_DELAY: {
        /* read the ring BEFORE pulling input: feedback
           through this node sees the exact delay */
        double dsec = wa_param_at(&n->p[0], t0);
        int d;
        if (dsec < 0) dsec = 0;
        if (dsec > WA_MAX_DELAY_SEC) dsec = WA_MAX_DELAY_SEC;
        d = (int)(dsec * ctx->rate + 0.5);
        if (n->ring[0] && d <= n->ring_len) {
            for (c = 0; c < 2; c++)
                for (s = 0; s < WA_BLOCK; s++) {
                    int idx = n->ring_pos + s - d;
                    idx %= n->ring_len;
                    if (idx < 0) idx += n->ring_len;
                    n->out[c][s] = n->ring[c][idx];
                }
        }
        n->out_block = ctx->block;
        wa_pull_inputs(n, 0);
        if (n->ring[0]) {
            for (c = 0; c < 2; c++)
                for (s = 0; s < WA_BLOCK; s++) {
                    int idx = (n->ring_pos + s) % n->ring_len;
                    n->ring[c][idx] = n->inbuf[c][s];
                }
            n->ring_pos = (n->ring_pos + WA_BLOCK) %
                          n->ring_len;
        }
        break;
    }
    case WA_CONV: {
        struct wa_buffer *ir = n->ir;
        wa_pull_inputs(n, 0);
        if (!ir || !n->ring[0])
            break;
        /* write input into history ring, then direct
           convolution (IR capped WA_MAX_IR, stated) */
        for (c = 0; c < 2; c++)
            for (s = 0; s < WA_BLOCK; s++) {
                int idx = (n->ring_pos + s) % n->ring_len;
                n->ring[c][idx] = n->inbuf[c][s];
            }
        {
            int irlen = ir->length;
            double scale = 1.0;
            if (irlen > WA_MAX_IR) irlen = WA_MAX_IR;
            if (n->conv_normalize) {
                double e = 0;
                int i;
                for (i = 0; i < irlen; i++) {
                    double v = ir->data[0][i];
                    e += v * v;
                }
                if (e > 0)
                    scale = 1.0 / sqrt(e);
            }
            for (c = 0; c < 2; c++) {
                int ic = ir->channels == 1 ? 0 : c;
                for (s = 0; s < WA_BLOCK; s++) {
                    double acc = 0;
                    int k;
                    int base = n->ring_pos + s;
                    for (k = 0; k < irlen; k++) {
                        int idx = (base - k) % n->ring_len;
                        if (idx < 0) idx += n->ring_len;
                        acc += (double)n->ring[c][idx] *
                               ir->data[ic][k];
                    }
                    n->out[c][s] = (float)(acc * scale);
                }
            }
        }
        n->ring_pos = (n->ring_pos + WA_BLOCK) % n->ring_len;
        break;
    }
    case WA_COMP: {
        double thr = wa_param_at(&n->p[0], t0);
        double knee = wa_param_at(&n->p[1], t0);
        double ratio = wa_param_at(&n->p[2], t0);
        double att = wa_param_at(&n->p[3], t0);
        double rel = wa_param_at(&n->p[4], t0);
        double ca = exp(-1.0 / (att * ctx->rate));
        double cr = exp(-1.0 / (rel * ctx->rate));
        wa_pull_inputs(n, 0);
        for (s = 0; s < WA_BLOCK; s++) {
            double x = fabs(n->inbuf[0][s]) >
                               fabs(n->inbuf[1][s])
                           ? fabs(n->inbuf[0][s])
                           : fabs(n->inbuf[1][s]);
            double coef = x > n->comp_env ? ca : cr;
            double db, over, gr_db, g;
            n->comp_env = coef * n->comp_env +
                          (1 - coef) * x;
            db = 20 * log10(n->comp_env + 1e-12);
            over = db - thr;
            if (over <= -knee / 2)
                gr_db = 0;
            else if (over >= knee / 2)
                gr_db = over * (1.0 / ratio - 1.0);
            else
                gr_db = (1.0 / ratio - 1.0) *
                        (over + knee / 2) * (over + knee / 2) /
                        (2 * knee > 0 ? 2 * knee : 1);
            n->comp_reduction = gr_db;
            g = pow(10.0, gr_db / 20.0);
            n->out[0][s] = (float)(n->inbuf[0][s] * g);
            n->out[1][s] = (float)(n->inbuf[1][s] * g);
        }
        break;
    }
    case WA_STEREOPAN: {
        double pan = wa_param_at(&n->p[0], t0);
        double ang, gl, gr;
        if (pan < -1) pan = -1;
        if (pan > 1) pan = 1;
        ang = (pan + 1) * WA_PI / 4;
        gl = cos(ang);
        gr = sin(ang);
        wa_pull_inputs(n, 0);
        for (s = 0; s < WA_BLOCK; s++) {
            n->out[0][s] = (float)(n->inbuf[0][s] * gl);
            n->out[1][s] = (float)(n->inbuf[1][s] * gr);
        }
        break;
    }
    case WA_PANNER: {
        double px = wa_param_at(&n->p[0], t0);
        double py = wa_param_at(&n->p[1], t0);
        double pz = wa_param_at(&n->p[2], t0);
        double ox = wa_param_at(&n->p[3], t0);
        double oy = wa_param_at(&n->p[4], t0);
        double oz = wa_param_at(&n->p[5], t0);
        double lx = wa_param_at(&ctx->lis_px, t0);
        double ly = wa_param_at(&ctx->lis_py, t0);
        double lz = wa_param_at(&ctx->lis_pz, t0);
        double fx = wa_param_at(&ctx->lis_fx, t0);
        double fy = wa_param_at(&ctx->lis_fy, t0);
        double fz = wa_param_at(&ctx->lis_fz, t0);
        double ux = wa_param_at(&ctx->lis_ux, t0);
        double uy = wa_param_at(&ctx->lis_uy, t0);
        double uz = wa_param_at(&ctx->lis_uz, t0);
        double dx = px - lx, dy = py - ly, dz = pz - lz;
        double dist = sqrt(dx * dx + dy * dy + dz * dz);
        double dgain = 1, cone = 1, pan = 0, gl, gr, ang;
        /* distance gain */
        if (n->dist_model == 0) { /* linear */
            double d = dist;
            if (d > n->max_dist) d = n->max_dist;
            dgain = 1 - n->rolloff *
                            (d - n->ref_dist) /
                            (n->max_dist - n->ref_dist > 0
                                 ? n->max_dist - n->ref_dist
                                 : 1);
        } else if (n->dist_model == 2) { /* exponential */
            dgain = pow(dist / n->ref_dist, -n->rolloff);
        } else { /* inverse */
            dgain = n->ref_dist /
                    (n->ref_dist +
                     n->rolloff *
                         ((dist > n->ref_dist ? dist
                                              : n->ref_dist) -
                          n->ref_dist));
        }
        if (dgain < 0) dgain = 0;
        if (dgain > 1) dgain = 1;
        /* cone gain */
        {
            double olen = sqrt(ox * ox + oy * oy + oz * oz);
            if (olen > 0 && dist > 0) {
                double cosang = -(ox * dx + oy * dy +
                                  oz * dz) /
                                (olen * dist);
                double angdeg;
                if (cosang > 1) cosang = 1;
                if (cosang < -1) cosang = -1;
                angdeg = acos(cosang) * 180 / WA_PI;
                if (angdeg <= n->cone_inner / 2)
                    cone = 1;
                else if (angdeg >= n->cone_outer / 2)
                    cone = n->cone_outer_gain;
                else {
                    double f = (angdeg - n->cone_inner / 2) /
                               ((n->cone_outer -
                                 n->cone_inner) /
                                2);
                    cone = 1 + f * (n->cone_outer_gain - 1);
                }
            }
        }
        /* azimuth pan: right = forward x up */
        {
            double rx = fy * uz - fz * uy;
            double ry = fz * ux - fx * uz;
            double rz = fx * uy - fy * ux;
            double rl = sqrt(rx * rx + ry * ry + rz * rz);
            if (rl > 0 && dist > 0) {
                pan = (dx * rx + dy * ry + dz * rz) /
                      (dist * rl);
                if (pan < -1) pan = -1;
                if (pan > 1) pan = 1;
            }
        }
        ang = (pan + 1) * WA_PI / 4;
        gl = cos(ang) * dgain * cone;
        gr = sin(ang) * dgain * cone;
        wa_pull_inputs(n, 0);
        for (s = 0; s < WA_BLOCK; s++) {
            double mono = (n->inbuf[0][s] +
                           n->inbuf[1][s]) * 0.5;
            n->out[0][s] = (float)(mono * gl * 1.41421356);
            n->out[1][s] = (float)(mono * gr * 1.41421356);
        }
        break;
    }
    case WA_SHAPER:
        wa_pull_inputs(n, 0);
        for (c = 0; c < 2; c++)
            for (s = 0; s < WA_BLOCK; s++) {
                double x = n->inbuf[c][s], y = x;
                if (n->shape_curve && n->shape_len > 1) {
                    double pos = (x + 1) / 2 *
                                 (n->shape_len - 1);
                    int k;
                    double fr;
                    if (pos < 0) pos = 0;
                    if (pos > n->shape_len - 1)
                        pos = n->shape_len - 1;
                    k = (int)pos;
                    fr = pos - k;
                    if (k >= n->shape_len - 1)
                        y = n->shape_curve[n->shape_len - 1];
                    else
                        y = n->shape_curve[k] * (1 - fr) +
                            n->shape_curve[k + 1] * fr;
                }
                n->out[c][s] = (float)y;
            }
        break;
    case WA_SPLITTER:
        wa_pull_inputs(n, 0);
        memcpy(n->out, n->inbuf, sizeof n->out);
        break;
    case WA_MERGER:
        for (c = 0; c < 2; c++) {
            wa_pull_inputs(n, c);
            for (s = 0; s < WA_BLOCK; s++)
                n->out[c][s] = n->inbuf[0][s];
        }
        break;
    default:
        break;
    }
    n->visiting = 0;
    n->rendered = ctx->block;
    n->out_block = ctx->block;
}

/* render one 128-frame block from the destination */
static void wa_render_block(struct wa_ctx *ctx,
                            float *out_l, float *out_r)
{
    wa_pull(ctx->dest);
    memcpy(out_l, ctx->dest->out[0],
           sizeof(float) * WA_BLOCK);
    memcpy(out_r, ctx->dest->out[1],
           sizeof(float) * WA_BLOCK);
    ctx->block++;
    ctx->frame += WA_BLOCK;
    ctx->time = (double)ctx->frame / ctx->rate;
}

/* analyser frequency magnitudes (smoothed, linear),
   nbins = fft_size/2 written to mag[] */
static void wa_analyser_mags(struct wa_node *n, float *mag)
{
    int N = n->fft_size, i;
    float *re = (float *)malloc(sizeof(float) * N);
    float *im = (float *)calloc((size_t)N, sizeof(float));
    if (!re || !im) {
        free(re);
        free(im);
        return;
    }
    for (i = 0; i < N; i++) {
        int idx = (n->ana_pos - N + i) & 32767;
        double w = 0.5 - 0.5 * cos(2 * WA_PI * i / N);
        re[i] = (float)(n->ana_hist[idx] * w);
    }
    wa_fft(re, im, N);
    for (i = 0; i < N / 2; i++) {
        double m = sqrt((double)re[i] * re[i] +
                        (double)im[i] * im[i]) /
                   N;
        if (n->ana_smooth)
            n->ana_smooth[i] =
                (float)(n->smoothing * n->ana_smooth[i] +
                        (1 - n->smoothing) * m);
        mag[i] = n->ana_smooth ? n->ana_smooth[i]
                               : (float)m;
    }
    free(re);
    free(im);
}

#endif /* WAUDIO_H */
