/* anim.h - ANIMAPI-S1 bridge between ui.c (integer
 * cascade/layout) and anim.c (float group: Web
 * Animations API + CSS Animations/Transitions engine).
 *
 * ui.c hands anim.c the element's underlying computed
 * values (anim_vals with every bit set) plus the raw
 * animation/transition declaration text the cascade
 * selected; anim.c hands back the animated values as
 * an overlay (only the bits an in-effect animation
 * actually drives).  All lengths are layout px (the
 * engine's CSS px), opacity percent, colors PX()
 * 0xRRGGBB or -1 transparent, font-size px*1000,
 * letter-spacing px*100, transform translate px (+pct
 * of the element's own box, resolved at paint),
 * scale x1000, rotate millidegrees. */
#ifndef ANIM_H
#define ANIM_H

#define ANV_OP     (1 << 0)
#define ANV_COLOR  (1 << 1)
#define ANV_BG     (1 << 2)
#define ANV_W      (1 << 3)
#define ANV_H      (1 << 4)
#define ANV_OT     (1 << 5)
#define ANV_OB     (1 << 6)
#define ANV_OL     (1 << 7)
#define ANV_OR     (1 << 8)
#define ANV_FS     (1 << 9)
#define ANV_MT     (1 << 10)
#define ANV_MR     (1 << 11)
#define ANV_MB     (1 << 12)
#define ANV_ML     (1 << 13)
#define ANV_PT     (1 << 14)
#define ANV_PR     (1 << 15)
#define ANV_PB     (1 << 16)
#define ANV_PL     (1 << 17)
#define ANV_LS     (1 << 18)
#define ANV_VIS    (1 << 19)
#define ANV_BC     (1 << 20)
#define ANV_BW     (1 << 21)
#define ANV_Z      (1 << 22)
#define ANV_TF     (1 << 23)
#define ANV_CUST   (1 << 24) /* HOUDINI-S1 */

struct anim_vals {
    int has;
    int op;             /* percent 0..100 */
    int color, bg;      /* PX() or -1 */
    int wpx, wpct;      /* width: pct >= 0 wins, -1 auto */
    int hpx, hpct;
    int ohas;           /* 1 top 2 bottom 4 left 8 right */
    int otpx, otpct, obpx, obpct;
    int olpx, olpct, orpx, orpct;
    int fs1000;
    int mt, mr, mb, ml;
    int pt, pr, pb, pl;
    int ls100;
    int vis;            /* 0 visible 1 hidden */
    int bc, bw;         /* border color PX()/-1, width px */
    int z, zhas;
    int thas;           /* transform present (not none) */
    int tdx, tdy;       /* translate px */
    int tdxpct, tdypct; /* translate pct of own box */
    int tsx, tsy;       /* scale x1000 */
    int trot;           /* rotate millidegrees */
    /* HOUDINI-S1: registered custom properties being
       animated (name/value text, up to 4) */
    int ncust;
    struct {
        char name[32];
        char val[96];
    } cust[4];
};

/* anim.c entry points used by ui.c / jsrun.c */
void anim_css_begin(void);   /* a page parse starts */
void anim_css_end(void);     /* parse done: sweep stale */
void anim_css_declare(int node, const char *anim_spec,
                      const char *trans_spec,
                      const struct anim_vals *under);
void anim_overlay(int node, const struct anim_vals *under,
                  struct anim_vals *out);
int anim_any_running(void);
int anim_tick(void);
void anim_end_page(void);
void *anim_live_table(int *size);
void anim_live_shift(unsigned long long elapsed_ms);

/* ui.c host services used by anim.c */
int dom_keyframes(const char *name, char *buf, int cap);
void anim_host_relayout(void);

#endif /* ANIM_H */
