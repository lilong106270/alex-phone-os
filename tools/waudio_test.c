/* waudio_test.c - WAUDIO-S1 host test: renders graphs
 * through arm64-p1/waudio.h (the exact core the guest
 * ships) and compares against analytic references.
 * Build: cc -O2 -I arm64-p1 tools/waudio_test.c -lm */
#include <stdio.h>
#include "../arm64-p1/waudio.h"

static int fails, checks;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { fails++; \
        printf("FAIL %s:%d ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static void render(struct wa_ctx *ctx, float *L, float *R,
                   int frames)
{
    int done = 0;
    while (done < frames) {
        float bl[WA_BLOCK], br[WA_BLOCK];
        int n = frames - done, i;
        if (n > WA_BLOCK) n = WA_BLOCK;
        wa_render_block(ctx, bl, br);
        for (i = 0; i < n; i++) {
            L[done + i] = bl[i];
            R[done + i] = br[i];
        }
        done += n;
    }
}

static double rms(const float *x, int n)
{
    double a = 0;
    int i;
    for (i = 0; i < n; i++) a += (double)x[i] * x[i];
    return sqrt(a / n);
}

/* Goertzel amplitude at freq */
static double goertzel(const float *x, int n, double rate,
                       double freq)
{
    double w = 2 * WA_PI * freq / rate;
    double cw = cos(w), coeff = 2 * cw;
    double s0 = 0, s1 = 0, s2 = 0;
    int i;
    for (i = 0; i < n; i++) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1; s1 = s0;
    }
    return 2.0 / n *
           sqrt(s1 * s1 + s2 * s2 - coeff * s1 * s2);
}

int main(void)
{
    /* 1. sine osc 440 Hz at 8000, gain 0.5 */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *osc = wa_node_new(ctx, WA_OSC);
        struct wa_node *g = wa_node_new(ctx, WA_GAIN);
        static float L[8000], R[8000];
        osc->p[0].value = 440;
        g->p[0].value = 0.5;
        osc->started = 1; osc->start_time = 0;
        wa_connect(osc, g, 0, 0);
        wa_connect(g, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        CHECK(fabs(rms(L, 8000) - 0.5 / sqrt(2)) < 0.002,
              "sine rms %f", rms(L, 8000));
        CHECK(fabs(goertzel(L, 8000, 8000, 440) - 0.5) <
                  0.01,
              "sine goertzel440 %f",
              goertzel(L, 8000, 8000, 440));
        CHECK(goertzel(L, 8000, 8000, 880) < 0.01,
              "sine harmonic %f",
              goertzel(L, 8000, 8000, 880));
        wa_ctx_free(ctx);
    }
    /* 2. gain automation: setValue 0 at 0, linear to 1
       at 0.5 s, constant source 1 -> envelope ramp */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *g = wa_node_new(ctx, WA_GAIN);
        static float L[8000], R[8000];
        cs->p[0].value = 1;
        cs->started = 1; cs->start_time = 0;
        g->p[0].value = 0;
        wa_param_add(&g->p[0], WA_EV_SET, 0, 0, 0, 0,
                     0, 0, 0);
        wa_param_add(&g->p[0], WA_EV_LINEAR, 1, 0.5, 0, 0,
                     0, 0, 0);
        wa_connect(cs, g, 0, 0);
        wa_connect(g, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        CHECK(fabs(L[0]) < 0.01, "ramp start %f", L[0]);
        CHECK(fabs(L[2000] - 0.5) < 0.01,
              "ramp mid %f", L[2000]);
        CHECK(fabs(L[4000] - 1.0) < 0.01,
              "ramp end %f", L[4000]);
        CHECK(fabs(L[7999] - 1.0) < 0.01,
              "ramp hold %f", L[7999]);
        wa_ctx_free(ctx);
    }
    /* 3. exponential ramp + setTarget + curve + cancel */
    {
        struct wa_param p;
        float curve[3] = {0, 1, 0};
        wa_param_init(&p, 0.01, 0, 10);
        wa_param_add(&p, WA_EV_SET, 0.01, 0, 0, 0, 0, 0, 0);
        wa_param_add(&p, WA_EV_EXP, 1.0, 1.0, 0, 0, 0, 0,
                     0);
        CHECK(fabs(wa_param_at(&p, 0.5) - 0.1) < 0.001,
              "exp mid %f", wa_param_at(&p, 0.5));
        wa_param_free(&p);
        wa_param_init(&p, 0, 0, 10);
        wa_param_add(&p, WA_EV_TARGET, 1.0, 0, 0.1, 0,
                     0, 0, 0);
        CHECK(fabs(wa_param_at(&p, 0.1) -
                   (1 - exp(-1.0))) < 0.001,
              "target %f", wa_param_at(&p, 0.1));
        wa_param_free(&p);
        wa_param_init(&p, 0, 0, 10);
        wa_param_add(&p, WA_EV_CURVE, 0, 0, 0, 1.0,
                     curve, 3, 0);
        CHECK(fabs(wa_param_at(&p, 0.5) - 1) < 0.001,
              "curve mid %f", wa_param_at(&p, 0.5));
        CHECK(fabs(wa_param_at(&p, 0.25) - 0.5) < 0.001,
              "curve q %f", wa_param_at(&p, 0.25));
        wa_param_cancel(&p, 0.5, 1);
        CHECK(fabs(wa_param_at(&p, 0.75) - 1) < 0.001,
              "cancelHold %f", wa_param_at(&p, 0.75));
        wa_param_free(&p);
    }
    /* 4. biquad lowpass 500 Hz: 440 passes, 3000 cut */
    {
        int f;
        for (f = 0; f < 2; f++) {
            struct wa_ctx *ctx = wa_ctx_new(8000, 1);
            struct wa_node *osc = wa_node_new(ctx, WA_OSC);
            struct wa_node *bq =
                wa_node_new(ctx, WA_BIQUAD);
            static float L[8000], R[8000];
            double amp;
            osc->p[0].value = f ? 3000 : 440;
            osc->started = 1; osc->start_time = 0;
            bq->bq_type = 0;
            bq->p[0].value = 500;
            bq->p[1].value = 0.7071;
            wa_connect(osc, bq, 0, 0);
            wa_connect(bq, ctx->dest, 0, 0);
            render(ctx, L, R, 8000);
            amp = goertzel(L + 4000, 4000, 8000,
                           f ? 3000 : 440);
            if (!f)
                CHECK(fabs(amp - 0.792) < 0.03, "lp pass %f", amp);
            else
                CHECK(amp < 0.05, "lp stop %f", amp);
            wa_ctx_free(ctx);
        }
    }
    /* 5. delay 0.25 s impulse + feedback echo decay */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *src = wa_node_new(ctx, WA_BUFSRC);
        struct wa_node *dly = wa_node_new(ctx, WA_DELAY);
        struct wa_node *fb = wa_node_new(ctx, WA_GAIN);
        static float L[8000], R[8000];
        struct wa_buffer *b = wa_buffer_new(1, 8000, 8000);
        b->data[0][0] = 1;
        src->buffer = b;
        src->p[0].value = 1;
        src->started = 1; src->start_time = 0;
        dly->p[0].value = 0.25;
        dly->ring_len = 80000;
        dly->ring[0] = calloc(80000, sizeof(float));
        dly->ring[1] = calloc(80000, sizeof(float));
        fb->p[0].value = 0.5;
        wa_connect(src, dly, 0, 0);
        wa_connect(dly, ctx->dest, 0, 0);
        wa_connect(dly, fb, 0, 0);
        wa_connect(fb, dly, 0, 0);
        render(ctx, L, R, 8000);
        CHECK(fabs(L[2000] - 1) < 0.01,
              "echo1 %f", L[2000]);
        CHECK(fabs(L[4000] - 0.5) < 0.01,
              "echo2 %f", L[4000]);
        CHECK(fabs(L[6000] - 0.25) < 0.01,
              "echo3 %f", L[6000]);
        wa_ctx_free(ctx);
    }
    /* 6. convolver: IR = [0.5, 0.5] moving average of
       constant 1 -> 1 after first sample */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *cv = wa_node_new(ctx, WA_CONV);
        static float L[1024], R[1024];
        struct wa_buffer *ir = wa_buffer_new(1, 2, 8000);
        ir->data[0][0] = 0.5f;
        ir->data[0][1] = 0.5f;
        cs->p[0].value = 1;
        cs->started = 1; cs->start_time = 0;
        cv->ir = ir;
        cv->ring_len = WA_MAX_IR;
        cv->ring[0] = calloc(WA_MAX_IR, sizeof(float));
        cv->ring[1] = calloc(WA_MAX_IR, sizeof(float));
        wa_connect(cs, cv, 0, 0);
        wa_connect(cv, ctx->dest, 0, 0);
        render(ctx, L, R, 1024);
        CHECK(fabs(L[0] - 0.5) < 0.001, "conv0 %f", L[0]);
        CHECK(fabs(L[100] - 1) < 0.001,
              "conv100 %f", L[100]);
        wa_ctx_free(ctx);
    }
    /* 7. analyser: 440 Hz sine peaks at bin 440/8000*2048
       = 112.64 -> bin 113 (fft 2048) */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *osc = wa_node_new(ctx, WA_OSC);
        struct wa_node *an = wa_node_new(ctx, WA_ANALYSER);
        static float L[8000], R[8000];
        static float mag[1024];
        int i, peak = 0;
        osc->p[0].value = 440;
        osc->started = 1; osc->start_time = 0;
        an->fft_size = 2048;
        an->smoothing = 0;
        an->ana_hist = calloc(32768, sizeof(float));
        an->ana_smooth = calloc(16384, sizeof(float));
        wa_connect(osc, an, 0, 0);
        wa_connect(an, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        wa_analyser_mags(an, mag);
        for (i = 1; i < 1024; i++)
            if (mag[i] > mag[peak]) peak = i;
        CHECK(peak >= 111 && peak <= 114,
              "analyser peak bin %d", peak);
        wa_ctx_free(ctx);
    }
    /* 8. compressor: loud sine -6 dBFS, threshold -24,
       ratio 4 -> steady reduction about -13.5 dB */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *osc = wa_node_new(ctx, WA_OSC);
        struct wa_node *cp = wa_node_new(ctx, WA_COMP);
        static float L[16000], R[16000];
        double amp;
        osc->p[0].value = 440;
        osc->started = 1; osc->start_time = 0;
        /* scale osc via gain 0.5 first */
        {
            struct wa_node *g = wa_node_new(ctx, WA_GAIN);
            g->p[0].value = 0.5;
            wa_connect(osc, g, 0, 0);
            wa_connect(g, cp, 0, 0);
        }
        cp->p[0].value = -24;
        cp->p[1].value = 0;      /* knee */
        cp->p[2].value = 4;      /* ratio */
        cp->p[3].value = 0.003;  /* attack */
        cp->p[4].value = 0.25;   /* release */
        wa_connect(cp, ctx->dest, 0, 0);
        render(ctx, L, R, 16000);
        amp = goertzel(L + 8000, 8000, 8000, 440);
        /* in -6.02 dB, over=17.98, out=-24+17.98/4
           =-19.5 dB -> amp 0.1057 */
        CHECK(amp > 0.08 && amp < 0.14,
              "comp amp %f", amp);
        CHECK(cp->comp_reduction < -10,
              "comp reduction %f", cp->comp_reduction);
        wa_ctx_free(ctx);
    }
    /* 9. stereo panner full left; panner distance */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *sp = wa_node_new(ctx, WA_STEREOPAN);
        static float L[256], R[256];
        cs->p[0].value = 1;
        cs->started = 1; cs->start_time = 0;
        sp->p[0].value = -1;
        wa_connect(cs, sp, 0, 0);
        wa_connect(sp, ctx->dest, 0, 0);
        render(ctx, L, R, 256);
        CHECK(fabs(L[10] - 1) < 0.001, "panL %f", L[10]);
        CHECK(fabs(R[10]) < 0.001, "panR %f", R[10]);
        wa_ctx_free(ctx);
    }
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *pn = wa_node_new(ctx, WA_PANNER);
        static float L[256], R[256];
        cs->p[0].value = 1;
        cs->started = 1; cs->start_time = 0;
        pn->p[0].value = 0; pn->p[1].value = 0;
        pn->p[2].value = -10; /* 10 m ahead */
        pn->dist_model = 1;   /* inverse */
        pn->ref_dist = 1; pn->max_dist = 10000;
        pn->rolloff = 1;
        pn->cone_inner = 360; pn->cone_outer = 0;
        pn->cone_outer_gain = 0;
        wa_connect(cs, pn, 0, 0);
        wa_connect(pn, ctx->dest, 0, 0);
        render(ctx, L, R, 256);
        /* dgain=0.1, centre pan gl=gr=0.707*0.1, mono*1.414
           -> 0.1 each */
        CHECK(fabs(L[10] - 0.1) < 0.005,
              "panner dist L %f", L[10]);
        CHECK(fabs(R[10] - 0.1) < 0.005,
              "panner dist R %f", R[10]);
        wa_ctx_free(ctx);
    }
    /* 10. buffer source loop + playbackRate 2 */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *src = wa_node_new(ctx, WA_BUFSRC);
        static float L[8000], R[8000];
        struct wa_buffer *b = wa_buffer_new(1, 8000, 8000);
        int i;
        for (i = 0; i < 8000; i++)
            b->data[0][i] =
                (float)sin(2 * WA_PI * 440 * i / 8000);
        src->buffer = b;
        src->p[0].value = 2; /* rate -> 880 Hz */
        src->loop = 1;
        src->started = 1; src->start_time = 0;
        wa_connect(src, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        CHECK(fabs(goertzel(L, 8000, 8000, 880) - 1) <
                  0.02,
              "bufsrc rate %f",
              goertzel(L, 8000, 8000, 880));
        CHECK(!src->ended, "bufsrc loop ended");
        wa_ctx_free(ctx);
    }
    /* 11. square wave harmonics + stop/onended flag */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *osc = wa_node_new(ctx, WA_OSC);
        static float L[8000], R[8000];
        osc->osc_type = 1;
        osc->p[0].value = 440;
        osc->started = 1; osc->start_time = 0;
        osc->stop_time = 0.5;
        wa_connect(osc, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        CHECK(osc->ended, "osc ended flag");
        CHECK(fabs(L[6000]) < 0.001,
              "osc silent after stop %f", L[6000]);
        CHECK(goertzel(L, 4000, 8000, 1320) > 0.2,
              "square 3rd harmonic %f",
              goertzel(L, 4000, 8000, 1320));
        wa_ctx_free(ctx);
    }
    /* 12. waveshaper tanh-ish curve + splitter/merger */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *sh = wa_node_new(ctx, WA_SHAPER);
        static float L[256], R[256];
        int i;
        cs->p[0].value = 0.5;
        cs->started = 1; cs->start_time = 0;
        sh->shape_len = 257;
        sh->shape_curve = malloc(sizeof(float) * 257);
        for (i = 0; i < 257; i++) {
            double x = i / 128.0 - 1;
            sh->shape_curve[i] = (float)tanh(2 * x);
        }
        wa_connect(cs, sh, 0, 0);
        wa_connect(sh, ctx->dest, 0, 0);
        render(ctx, L, R, 256);
        CHECK(fabs(L[10] - tanh(1.0)) < 0.01,
              "shaper %f want %f", L[10], tanh(1.0));
        wa_ctx_free(ctx);
    }
    /* 13. LFO -> gain.gain (connect to AudioParam) */
    {
        struct wa_ctx *ctx = wa_ctx_new(8000, 1);
        struct wa_node *cs = wa_node_new(ctx, WA_CONST);
        struct wa_node *lfo = wa_node_new(ctx, WA_OSC);
        struct wa_node *lg = wa_node_new(ctx, WA_GAIN);
        struct wa_node *g = wa_node_new(ctx, WA_GAIN);
        static float L[8000], R[8000];
        cs->p[0].value = 1;
        cs->started = 1; cs->start_time = 0;
        lfo->p[0].value = 2; /* 2 Hz */
        lfo->started = 1; lfo->start_time = 0;
        lg->p[0].value = 0.5;
        g->p[0].value = 0.5;
        g->p[0].inputs[0] = lg;
        g->p[0].ninputs = 1;
        wa_connect(lfo, lg, 0, 0);
        wa_connect(cs, g, 0, 0);
        wa_connect(g, ctx->dest, 0, 0);
        render(ctx, L, R, 8000);
        /* gain = 0.5 + 0.5*sin(2Hz): at t=0.125 peak 1,
           t=0.375 trough 0 */
        CHECK(fabs(L[1000] - 1) < 0.02, "lfo peak %f",
              L[1000]);
        CHECK(fabs(L[3000]) < 0.02, "lfo trough %f",
              L[3000]);
        wa_ctx_free(ctx);
    }
    printf("waudio_test: %d checks, %d fails\n",
           checks, fails);
    return fails ? 1 : 0;
}
