/* animcore_test.c - ANIMAPI-S1 host oracle for
 * animcore.h.  Bezier references computed independently
 * (Python bisection); steps/linear()/timing from spec
 * formulas. */
#include <stdio.h>
#include <math.h>
#include "../arm64-p1/animcore.h"
static int fails, total;
static void chk(const char *name, double got, double want, double tol)
{
    total++;
    if (fabs(got - want) > tol) {
        fails++;
        printf("FAIL %s got %.9f want %.9f\n", name, got, want);
    }
}
static void chki(const char *name, long got, long want)
{
    total++;
    if (got != want) {
        fails++;
        printf("FAIL %s got %ld want %ld\n", name, got, want);
    }
}
static double ev(const char *s, double x)
{
    struct an_easing e;
    if (!an_ease_parse(s, &e)) {
        printf("FAIL parse %s\n", s); fails++; total++;
        return -99;
    }
    return an_ease_eval(&e, x);
}
int main(void)
{
    struct an_timing t; int ph; double pr, it, si;
    chk("ease .5", ev("ease", 0.5), 0.802403, 1e-5);
    chk("ease .25", ev("ease", 0.25), 0.408511, 1e-5);
    chk("ease-in .5", ev("ease-in", 0.5), 0.315357, 1e-5);
    chk("ease-out .5", ev("ease-out", 0.5), 0.684643, 1e-5);
    chk("ease-in-out .5", ev("ease-in-out", 0.5), 0.5, 1e-9);
    chk("ease-in-out .25", ev("ease-in-out", 0.25), 0.129162, 1e-5);
    chk("cb identity", ev("cubic-bezier(0,0,1,1)", 0.37), 0.37, 1e-9);
    chk("cb overshoot", ev("cubic-bezier(0.34,1.56,0.64,1)", 0.5), 1.087401, 1e-5);
    chk("cb ends0", ev("cubic-bezier(0.9,0,0.1,1)", 0), 0, 0);
    chk("cb ends1", ev("cubic-bezier(0.9,0,0.1,1)", 1), 1, 0);
    { struct an_easing e;
      chki("cb bad x", an_ease_parse("cubic-bezier(1.5,0,0,1)", &e), 0);
      chki("bad kw", an_ease_parse("bounce", &e), 0); }
    chk("steps end .24", ev("steps(4)", 0.24), 0, 0);
    chk("steps end .25", ev("steps(4)", 0.25), 0.25, 0);
    chk("steps end .99", ev("steps(4)", 0.99), 0.75, 0);
    chk("steps end 1", ev("steps(4)", 1), 1, 0);
    chk("steps start 0", ev("steps(4,jump-start)", 0), 0.25, 0);
    chk("steps start .99", ev("steps(4,start)", 0.99), 1, 0);
    chk("steps none 0", ev("steps(4,jump-none)", 0), 0, 0);
    chk("steps none .5", ev("steps(4,jump-none)", 0.5), 2.0/3, 1e-12);
    chk("steps none .99", ev("steps(4,jump-none)", 0.99), 1, 0);
    chk("steps both 0", ev("steps(4,jump-both)", 0), 0.2, 0);
    chk("steps both .99", ev("steps(4,jump-both)", 0.99), 0.8, 1e-12);
    chk("step-start 0", ev("step-start", 0), 1, 0);
    chk("step-end .99", ev("step-end", 0.99), 0, 0);
    chk("step-end 1", ev("step-end", 1), 1, 0);
    chk("lin plain", ev("linear(0, 1)", 0.3), 0.3, 1e-12);
    chk("lin mid", ev("linear(0, 0.25 25%, 1)", 0.125), 0.125, 1e-12);
    chk("lin seg2", ev("linear(0, 0.25 25%, 1)", 0.625), 0.625, 1e-12);
    chk("lin distribute", ev("linear(0, 0.5, 0.6, 1)", 0.5), 0.55, 1e-12);
    chk("lin dbl", ev("linear(0 0% 20%, 1 100%)", 0.1), 0, 0);
    chk("lin dbl2", ev("linear(0 0% 20%, 1 100%)", 0.6), 0.5, 1e-12);
    chk("lin over", ev("linear(0, 1.5 50%, 1)", 0.5), 1.5, 0);
    chk("lin fixup", ev("linear(0 80%, 0.5 20%, 1)", 0.8), 0.5, 1e-12);
    t.delay = 100; t.end_delay = 0; t.duration = 1000;
    t.iterations = 2; t.iteration_start = 0;
    t.direction = AN_DIR_NORMAL; t.fill = AN_FILL_NONE;
    chki("before not in effect", an_timing_eval(&t, 50, &ph, &pr, &it, &si), 0);
    chki("before phase", ph, AN_PHASE_BEFORE);
    chk("before progress", pr, 0, 0);
    chki("active", an_timing_eval(&t, 600, &ph, &pr, &it, &si), 1);
    chk("active progress", pr, 0.5, 1e-12);
    chk("active iter", it, 0, 0);
    an_timing_eval(&t, 1600, &ph, &pr, &it, &si);
    chk("iter1 progress", pr, 0.5, 1e-12);
    chk("iter1 index", it, 1, 0);
    chki("after no fill", an_timing_eval(&t, 2100, &ph, &pr, &it, &si), 0);
    chki("after phase", ph, AN_PHASE_AFTER);
    chk("after progress", pr, 1, 0);
    chk("after iter", it, 1, 0);
    t.fill = AN_FILL_BOTH;
    chki("fill both before", an_timing_eval(&t, 0, &ph, &pr, &it, &si), 1);
    chki("fill both after", an_timing_eval(&t, 9999, &ph, &pr, &it, &si), 1);
    t.direction = AN_DIR_REVERSE;
    an_timing_eval(&t, 350, &ph, &pr, &it, &si);
    chk("reverse progress", pr, 0.75, 1e-12);
    t.direction = AN_DIR_ALTERNATE;
    an_timing_eval(&t, 1350, &ph, &pr, &it, &si);
    chk("alternate odd", pr, 0.75, 1e-12);
    an_timing_eval(&t, 350, &ph, &pr, &it, &si);
    chk("alternate even", pr, 0.25, 1e-12);
    t.direction = AN_DIR_ALTERNATE_REVERSE;
    an_timing_eval(&t, 350, &ph, &pr, &it, &si);
    chk("alt-rev even", pr, 0.75, 1e-12);
    t.delay = -500; t.direction = AN_DIR_NORMAL; t.iterations = 1;
    an_timing_eval(&t, 0, &ph, &pr, &it, &si);
    chki("neg delay active", ph, AN_PHASE_ACTIVE);
    chk("neg delay progress", pr, 0.5, 1e-12);
    t.delay = 0; t.iterations = 2.5;
    an_timing_eval(&t, 9999, &ph, &pr, &it, &si);
    chk("frac iter index", it, 2, 0);
    chk("frac iter progress", pr, 0.5, 1e-12);
    t.iterations = 1; t.iteration_start = 0.5;
    an_timing_eval(&t, 0, &ph, &pr, &it, &si);
    chk("iterstart progress", pr, 0.5, 1e-12);
    an_timing_eval(&t, 9999, &ph, &pr, &it, &si);
    chk("iterstart end iter", it, 1, 0);
    chk("iterstart end progress", pr, 0.5, 1e-12);
    t.iteration_start = 0; t.iterations = -1;
    chki("infinite active", an_timing_eval(&t, 100000, &ph, &pr, &it, &si), 1);
    chk("infinite iter", it, 100, 0);
    chk("infinite end", an_end_time(&t), -1, 0);
    t.iterations = 1; t.duration = 0; t.delay = 100; t.fill = AN_FILL_BOTH;
    an_timing_eval(&t, 50, &ph, &pr, &it, &si);
    chki("zero dur before", ph, AN_PHASE_BEFORE);
    chk("zero dur before progress", pr, 0, 0);
    an_timing_eval(&t, 100, &ph, &pr, &it, &si);
    chki("zero dur after", ph, AN_PHASE_AFTER);
    chk("zero dur progress", pr, 1, 0);
    t.duration = 1000; t.delay = 0; t.end_delay = 500; t.fill = AN_FILL_NONE;
    chki("enddelay holds", an_timing_eval(&t, 1200, &ph, &pr, &it, &si), 1);
    chki("enddelay phase", ph, AN_PHASE_ACTIVE);
    chk("enddelay progress", pr, 1, 0);
    chk("end time", an_end_time(&t), 1500, 0);
    printf("ANIM-CORE %d/%d %s\n", total - fails, total, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
