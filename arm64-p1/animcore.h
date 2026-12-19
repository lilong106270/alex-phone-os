/* animcore.h - ANIMAPI-S1 pure animation timing core.
 *
 * Easing functions (CSS Easing 1/2 subset: linear,
 * ease/ease-in/ease-out/ease-in-out, step-start/step-end,
 * cubic-bezier(), steps() with all jump terms, linear()
 * stop lists) and the Web Animations timing model
 * (before/active/after phase, fill modes, direction,
 * iteration count incl. fractional and infinite,
 * iterationStart, negative delay).  Shared verbatim by
 * anim.c (guest, float group) and tools/anim_test.c
 * (host oracle cross-check).  No libc beyond string
 * scans done by hand; math is local so the header works
 * in the freestanding guest build.
 */
#ifndef ANIMCORE_H
#define ANIMCORE_H

static double an_fabs(double x) { return x < 0 ? -x : x; }
static double an_floor(double x)
{
    long long i = (long long)x;
    if (x < 0 && (double)i != x)
        i--;
    return (double)i;
}
static double an_clamp01(double x)
{
    return x < 0 ? 0 : x > 1 ? 1 : x;
}

/* ---------- easing ---------- */
#define AN_EASE_LINEAR 0
#define AN_EASE_BEZIER 1
#define AN_EASE_STEPS 2
#define AN_EASE_LINEAR_STOPS 3
#define AN_JUMP_END 0
#define AN_JUMP_START 1
#define AN_JUMP_NONE 2
#define AN_JUMP_BOTH 3
#define AN_EASE_MAX_STOPS 16

struct an_easing {
    int kind;
    double x1, y1, x2, y2;      /* cubic-bezier */
    int steps, jump;            /* steps() */
    int nstops;                 /* linear() */
    double stop_in[AN_EASE_MAX_STOPS];
    double stop_out[AN_EASE_MAX_STOPS];
};

static void an_ease_linear(struct an_easing *e)
{
    int i;
    e->kind = AN_EASE_LINEAR;
    e->x1 = e->y1 = e->x2 = e->y2 = 0;
    e->steps = 1;
    e->jump = AN_JUMP_END;
    e->nstops = 0;
    for (i = 0; i < AN_EASE_MAX_STOPS; i++)
        e->stop_in[i] = e->stop_out[i] = 0;
}

static double an_bezier_axis(double t, double a, double b)
{
    double u = 1 - t;
    return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
}
static double an_bezier_deriv(double t, double a, double b)
{
    double u = 1 - t;
    return 3 * u * u * a + 6 * u * t * (b - a) +
           3 * t * t * (1 - b);
}
/* y(x) for cubic-bezier(x1,y1,x2,y2): Newton with a
   bisection bracket kept, 32 rounds - exact to ~1e-9 */
static double an_bezier_eval(double x, double x1, double y1,
                             double x2, double y2)
{
    double lo = 0, hi = 1, t = x;
    int i;
    if (x <= 0)
        return 0;
    if (x >= 1)
        return 1;
    for (i = 0; i < 32; i++) {
        double cx = an_bezier_axis(t, x1, x2) - x;
        double d;
        if (an_fabs(cx) < 1e-9)
            break;
        if (cx > 0)
            hi = t;
        else
            lo = t;
        d = an_bezier_deriv(t, x1, x2);
        if (an_fabs(d) > 1e-6) {
            double nt = t - cx / d;
            t = (nt > lo && nt < hi) ? nt : (lo + hi) / 2;
        } else {
            t = (lo + hi) / 2;
        }
    }
    return an_bezier_axis(t, y1, y2);
}

static double an_ease_eval(const struct an_easing *e, double x)
{
    int i;
    x = an_clamp01(x);
    switch (e->kind) {
    case AN_EASE_BEZIER:
        return an_bezier_eval(x, e->x1, e->y1, e->x2, e->y2);
    case AN_EASE_STEPS: {
        double n = e->steps < 1 ? 1 : e->steps;
        double cur = an_floor(x * n);
        if (x >= 1)
            return 1;
        switch (e->jump) {
        case AN_JUMP_START:
            return an_clamp01((cur + 1) / n);
        case AN_JUMP_NONE:
            if (n < 2)
                return x < 1 ? 0 : 1;
            return an_clamp01(cur / (n - 1));
        case AN_JUMP_BOTH:
            return an_clamp01((cur + 1) / (n + 1));
        default: /* jump-end */
            return an_clamp01(cur / n);
        }
    }
    case AN_EASE_LINEAR_STOPS: {
        if (e->nstops < 1)
            return x;
        if (x < e->stop_in[0]) {
            /* extrapolate on the first segment */
            if (e->nstops > 1 &&
                e->stop_in[1] > e->stop_in[0])
                return e->stop_out[0] +
                    (e->stop_out[1] - e->stop_out[0]) *
                    (x - e->stop_in[0]) /
                    (e->stop_in[1] - e->stop_in[0]);
            return e->stop_out[0];
        }
        for (i = 1; i < e->nstops; i++) {
            double x0 = e->stop_in[i - 1];
            double x1 = e->stop_in[i];
            if (x < x1 || (x == x1 && x1 > x0 &&
                            i == e->nstops - 1)) {
                if (x1 <= x0)
                    continue;
                return e->stop_out[i - 1] +
                    (e->stop_out[i] - e->stop_out[i - 1]) *
                    (x - x0) / (x1 - x0);
            }
            if (x == x1 && x1 == x0)
                continue; /* later duplicate wins */
            if (x == x1)
                return e->stop_out[i];
        }
        if (x > e->stop_in[e->nstops - 1] &&
            e->nstops > 1 &&
            e->stop_in[e->nstops - 1] >
                e->stop_in[e->nstops - 2]) {
            int n = e->nstops;
            return e->stop_out[n - 1] +
                (e->stop_out[n - 1] - e->stop_out[n - 2]) *
                (x - e->stop_in[n - 1]) /
                (e->stop_in[n - 1] - e->stop_in[n - 2]);
        }
        return e->stop_out[e->nstops - 1];
    }
    default:
        return x;
    }
}

/* small scanners (no libc) */
static int an_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}
static const char *an_skip_ws(const char *s)
{
    while (*s && an_is_space(*s))
        s++;
    return s;
}
static int an_starts(const char *s, const char *kw)
{
    int i;
    for (i = 0; kw[i]; i++)
        if (s[i] != kw[i])
            return 0;
    return 1;
}
static int an_word_eq(const char *s, int len, const char *kw)
{
    int i;
    for (i = 0; i < len; i++)
        if (s[i] != kw[i])
            return 0;
    return kw[len] == 0;
}
/* parse a CSS number; returns chars consumed (0 = none) */
static int an_parse_num(const char *s, double *out)
{
    const char *p = s;
    double v = 0, frac = 0.1;
    int neg = 0, any = 0;
    if (*p == '+' || *p == '-') {
        neg = *p == '-';
        p++;
    }
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
        any = 1;
    }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            v += (*p - '0') * frac;
            frac /= 10;
            p++;
            any = 1;
        }
    }
    if (*p == 'e' || *p == 'E') {
        const char *q = p + 1;
        int eneg = 0, ev = 0, eany = 0, i;
        if (*q == '+' || *q == '-') {
            eneg = *q == '-';
            q++;
        }
        while (*q >= '0' && *q <= '9') {
            ev = ev * 10 + (*q - '0');
            q++;
            eany = 1;
        }
        if (eany) {
            for (i = 0; i < ev && i < 308; i++)
                v = eneg ? v / 10 : v * 10;
            p = q;
        }
    }
    if (!any)
        return 0;
    *out = neg ? -v : v;
    return (int)(p - s);
}

/* parse an easing string; 1 = ok.  Accepts the CSS
   keywords, cubic-bezier(), steps(), linear().
   linear() stops: "linear(0, 0.25 25%, 1)" with the
   double-position form "linear(0 0% 20%, 1 100%)"
   expanded to two stops.  Missing positions are
   distributed evenly per spec. */
static int an_ease_parse(const char *s, struct an_easing *e)
{
    int len = 0;
    an_ease_linear(e);
    s = an_skip_ws(s);
    while (s[len] && !an_is_space(s[len]) && s[len] != '(')
        len++;
    if (an_word_eq(s, len, "linear") && s[len] != '(')
        return 1;
    if (an_word_eq(s, len, "ease")) {
        e->kind = AN_EASE_BEZIER;
        e->x1 = 0.25; e->y1 = 0.1; e->x2 = 0.25; e->y2 = 1;
        return 1;
    }
    if (an_word_eq(s, len, "ease-in")) {
        e->kind = AN_EASE_BEZIER;
        e->x1 = 0.42; e->y1 = 0; e->x2 = 1; e->y2 = 1;
        return 1;
    }
    if (an_word_eq(s, len, "ease-out")) {
        e->kind = AN_EASE_BEZIER;
        e->x1 = 0; e->y1 = 0; e->x2 = 0.58; e->y2 = 1;
        return 1;
    }
    if (an_word_eq(s, len, "ease-in-out")) {
        e->kind = AN_EASE_BEZIER;
        e->x1 = 0.42; e->y1 = 0; e->x2 = 0.58; e->y2 = 1;
        return 1;
    }
    if (an_word_eq(s, len, "step-start")) {
        e->kind = AN_EASE_STEPS;
        e->steps = 1;
        e->jump = AN_JUMP_START;
        return 1;
    }
    if (an_word_eq(s, len, "step-end")) {
        e->kind = AN_EASE_STEPS;
        e->steps = 1;
        e->jump = AN_JUMP_END;
        return 1;
    }
    if (an_starts(s, "cubic-bezier(")) {
        double v[4];
        const char *p = s + 13;
        int i, n;
        for (i = 0; i < 4; i++) {
            p = an_skip_ws(p);
            n = an_parse_num(p, &v[i]);
            if (!n)
                return 0;
            p += n;
            p = an_skip_ws(p);
            if (i < 3) {
                if (*p != ',')
                    return 0;
                p++;
            }
        }
        if (v[0] < 0 || v[0] > 1 || v[2] < 0 || v[2] > 1)
            return 0; /* x outside [0,1] is invalid */
        e->kind = AN_EASE_BEZIER;
        e->x1 = v[0]; e->y1 = v[1]; e->x2 = v[2]; e->y2 = v[3];
        return 1;
    }
    if (an_starts(s, "steps(")) {
        double v;
        const char *p = s + 6;
        int n;
        p = an_skip_ws(p);
        n = an_parse_num(p, &v);
        if (!n || v < 1)
            return 0;
        p += n;
        e->kind = AN_EASE_STEPS;
        e->steps = (int)v;
        e->jump = AN_JUMP_END;
        p = an_skip_ws(p);
        if (*p == ',') {
            char w[16];
            int wi = 0;
            p = an_skip_ws(p + 1);
            while (p[wi] && !an_is_space(p[wi]) &&
                   p[wi] != ')' && wi < 15) {
                w[wi] = p[wi];
                wi++;
            }
            w[wi] = 0;
            if (an_word_eq(w, wi, "jump-start") ||
                an_word_eq(w, wi, "start"))
                e->jump = AN_JUMP_START;
            else if (an_word_eq(w, wi, "jump-end") ||
                     an_word_eq(w, wi, "end"))
                e->jump = AN_JUMP_END;
            else if (an_word_eq(w, wi, "jump-none"))
                e->jump = AN_JUMP_NONE;
            else if (an_word_eq(w, wi, "jump-both"))
                e->jump = AN_JUMP_BOTH;
            else
                return 0;
            if (e->jump == AN_JUMP_NONE && e->steps < 2)
                return 0;
        }
        return 1;
    }
    if (an_starts(s, "linear(")) {
        const char *p = s + 7;
        double pos[AN_EASE_MAX_STOPS];
        int haspos[AN_EASE_MAX_STOPS];
        int i;
        e->kind = AN_EASE_LINEAR_STOPS;
        e->nstops = 0;
        for (;;) {
            double out, in1 = -1, in2 = -1;
            int n, np = 0;
            p = an_skip_ws(p);
            n = an_parse_num(p, &out);
            if (!n)
                return 0;
            p += n;
            for (;;) {
                const char *q = an_skip_ws(p);
                double pv;
                int m = an_parse_num(q, &pv);
                if (!m)
                    break;
                q += m;
                if (*q != '%')
                    break;
                q++;
                if (np == 0)
                    in1 = pv / 100;
                else if (np == 1)
                    in2 = pv / 100;
                else
                    return 0;
                np++;
                p = q;
            }
            if (e->nstops >= AN_EASE_MAX_STOPS)
                return 0;
            e->stop_out[e->nstops] = out;
            pos[e->nstops] = in1;
            haspos[e->nstops] = np > 0;
            e->nstops++;
            if (np == 2) {
                if (e->nstops >= AN_EASE_MAX_STOPS)
                    return 0;
                e->stop_out[e->nstops] = out;
                pos[e->nstops] = in2;
                haspos[e->nstops] = 1;
                e->nstops++;
            }
            p = an_skip_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == ')')
                break;
            return 0;
        }
        if (e->nstops < 1)
            return 0;
        if (!haspos[0]) {
            pos[0] = 0;
            haspos[0] = 1;
        }
        if (!haspos[e->nstops - 1]) {
            pos[e->nstops - 1] = 1;
            haspos[e->nstops - 1] = 1;
        }
        /* distribute runs without positions evenly, then
           clamp to non-decreasing (spec fixup) */
        i = 0;
        while (i < e->nstops) {
            int j;
            if (haspos[i]) {
                i++;
                continue;
            }
            j = i;
            while (j < e->nstops && !haspos[j])
                j++;
            /* i..j-1 sit between pos[i-1] and pos[j] */
            {
                double a = pos[i - 1], b = pos[j];
                int k, cnt = j - i;
                for (k = 0; k < cnt; k++)
                    pos[i + k] = a + (b - a) * (k + 1) /
                                         (cnt + 1);
            }
            i = j;
        }
        for (i = 0; i < e->nstops; i++) {
            if (i > 0 && pos[i] < pos[i - 1])
                pos[i] = pos[i - 1];
            e->stop_in[i] = pos[i];
        }
        return 1;
    }
    return 0;
}

/* ---------- timing model ---------- */
#define AN_DIR_NORMAL 0
#define AN_DIR_REVERSE 1
#define AN_DIR_ALTERNATE 2
#define AN_DIR_ALTERNATE_REVERSE 3
#define AN_FILL_NONE 0
#define AN_FILL_FORWARDS 1
#define AN_FILL_BACKWARDS 2
#define AN_FILL_BOTH 3
#define AN_PHASE_BEFORE 0
#define AN_PHASE_ACTIVE 1
#define AN_PHASE_AFTER 2

struct an_timing {
    double delay;           /* ms, may be negative */
    double end_delay;       /* ms */
    double duration;        /* ms >= 0 */
    double iterations;      /* <0 = infinite */
    double iteration_start; /* >= 0 */
    int direction;
    int fill;
};

static double an_active_duration(const struct an_timing *t)
{
    if (t->iterations < 0)
        return -1; /* infinite */
    return t->duration * t->iterations;
}
/* end time of the whole effect (delay+active+endDelay);
   -1 = infinite */
static double an_end_time(const struct an_timing *t)
{
    double a = an_active_duration(t);
    if (a < 0)
        return -1;
    return t->delay + a + t->end_delay;
}

/* Directed progress for a given iteration index and
   simple iteration progress, per direction. */
static double an_directed(int direction, double iteration,
                          double simple)
{
    int odd = ((long long)an_floor(iteration)) & 1;
    switch (direction) {
    case AN_DIR_REVERSE:
        return 1 - simple;
    case AN_DIR_ALTERNATE:
        return odd ? 1 - simple : simple;
    case AN_DIR_ALTERNATE_REVERSE:
        return odd ? simple : 1 - simple;
    default:
        return simple;
    }
}

/* Evaluate the timing model at local time (ms).
   Returns 1 when the effect is in effect (active, or
   filling); *phase, *progress (directed, before the
   effect easing), *iteration (current iteration index)
   and *simple (undirected iteration progress) are set
   when non-NULL.  When not in effect, *phase is still
   set and progress is the boundary value. */
static int an_timing_eval(const struct an_timing *t, double local,
                          int *phase, double *progress,
                          double *iteration, double *simple)
{
    double active = an_active_duration(t);
    double at; /* active time */
    int ph;
    if (local < t->delay) {
        ph = AN_PHASE_BEFORE;
        at = 0;
    } else if (active >= 0 &&
               local >= t->delay + active + t->end_delay) {
        /* after phase from the end time; a zero active
           duration at local == delay is already after.
           Inside endDelay the phase is still active and
           the final value holds (active time clamps). */
        ph = AN_PHASE_AFTER;
        at = active;
    } else {
        ph = AN_PHASE_ACTIVE;
        at = local - t->delay;
        if (at < 0)
            at = 0;
        if (active >= 0 && at > active)
            at = active;
    }
    if (phase)
        *phase = ph;
    /* iteration time */
    {
        double itime, iter, simp;
        if (t->duration <= 0) {
            /* zero duration: at the end of the final
               iteration (or its start when filling
               backwards before the delay) */
            if (ph == AN_PHASE_BEFORE) {
                iter = an_floor(t->iteration_start);
                simp = t->iteration_start - iter;
            } else if (t->iterations < 0) {
                iter = 0;
                simp = 1;
            } else {
                double total = t->iteration_start +
                               t->iterations;
                if (total <= 0) {
                    iter = 0;
                    simp = 0;
                } else if (total == an_floor(total)) {
                    iter = total - 1;
                    simp = 1;
                } else {
                    iter = an_floor(total);
                    simp = total - iter;
                }
            }
        } else {
            itime = at / t->duration + t->iteration_start;
            if (ph != AN_PHASE_BEFORE &&
                t->iterations >= 0 &&
                at >= active && active >= 0) {
                double total = t->iteration_start +
                               t->iterations;
                if (total > 0 &&
                    total == an_floor(total)) {
                    iter = total - 1;
                    simp = 1;
                } else {
                    iter = an_floor(itime);
                    simp = itime - iter;
                    if (simp == 0 && itime > 0) {
                        iter -= 1;
                        simp = 1;
                    }
                }
            } else {
                iter = an_floor(itime);
                simp = itime - iter;
            }
        }
        if (iteration)
            *iteration = iter;
        if (simple)
            *simple = simp;
        if (progress)
            *progress = an_directed(t->direction, iter, simp);
    }
    if (ph == AN_PHASE_ACTIVE)
        return 1;
    if (ph == AN_PHASE_BEFORE)
        return t->fill == AN_FILL_BACKWARDS ||
               t->fill == AN_FILL_BOTH;
    return t->fill == AN_FILL_FORWARDS ||
           t->fill == AN_FILL_BOTH;
}

#endif /* ANIMCORE_H */
