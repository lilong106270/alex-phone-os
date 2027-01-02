/* houdini.h - HOUDINI-S1 bridge between ui.c (integer
 * cascade/layout/paint), anim.c (animation engine) and
 * houdini.c (float group: CSS.registerProperty registry,
 * Typed OM, Paint Worklet realm).
 *
 * Custom properties ride the cascade as (name, value)
 * text pairs: ui.c collects --* declarations from rules
 * and inline styles into struct web_cstyle, substitutes
 * var() before declaration parsing, and hands the final
 * map to the painter / dom_computed.  houdini.c owns the
 * registered-property registry (syntax/inherits/initial)
 * and answers validation + computed-value questions;
 * anim.c interpolates registered custom properties and
 * returns them through struct anim_vals' custom slots.
 */
#ifndef HOUDINI_H
#define HOUDINI_H

#define HOUD_MAX_CUSTOM 16 /* per element map */
#define HOUD_NAME_MAX 32
#define HOUD_VAL_MAX 96

struct houd_custom {
    char name[HOUD_NAME_MAX]; /* "--x" */
    char val[HOUD_VAL_MAX];   /* specified/computed text */
    int spec;                 /* cascade specificity */
};

/* houdini.c entry points used by ui.c / anim.c / jsrun.c */
/* registry query: 1 if name is registered; fills
   inherits (0/1) and initial value text when non-NULL */
int houd_registered(const char *name, int *inherits,
                    char *initial, int icap);
/* validate a value against the registered syntax;
   unregistered properties accept anything (1) */
int houd_value_valid(const char *name, const char *val);
/* syntax kind for interpolation: 0 none/unregistered,
   1 length, 2 number, 3 percentage, 4 angle, 5 color,
   6 time, 7 length-percentage, 8 universal/other */
int houd_syntax_kind(const char *name);
/* add registered properties missing from map with
   their initial values; returns new count */
int houd_fill_initials(struct houd_custom *map, int n,
                       int cap);
/* @property rule registration (ui.c sheet parser);
   invalid/duplicate registrations are ignored */
void houd_register_css(const char *name, const char *syntax,
                       int inherits, const char *initial);
/* paint worklet: draw painter `name` into the tile
   rect (page/screen coords as fill_rect_op takes),
   clipped to the clip rect (CSSBG-S3: the layer's
   background-clip box; the tile may extend past
   it), with the element's custom-property map and
   paint() arguments text.  Returns 1 if a painter
   ran. */
int houd_paint(const char *name, const char *args,
               int x, int y, int w, int h, int op,
               const struct houd_custom *props, int nprops,
               int cx, int cy, int cw, int ch);
/* page lifecycle + JS surface (houdini_install,
   houdini_computed_map, houdini_attribute_map) are
   declared by jsrun.c itself, like the other float
   engines; only the plain-C entries live here. */
void houdini_end_page(void);
void *houdini_live_table(int *size);
/* ui.c host services used by houdini.c */
void houd_host_fill(int x, int y, int w, int h,
                    unsigned int color, int op);
int houd_host_clip_top(void);
int houd_host_clip_bot(void);

#endif /* HOUDINI_H */
