/* Photos film strip: fisheye geometry, circular wrap and easing.
 * Pure C (libm only) so the layout is host-testable without GTK.
 *
 * Positions are in "item units": the strip's focus f is a real number that
 * animates between integer image indices. In circular mode f is kept
 * unwrapped (it may run past n or below 0) and every item appears exactly
 * once at its wrapped distance from f. In linear mode (too few images to
 * fill the strip) f stays within [0, n-1] and nothing is duplicated. */
#ifndef BROOK_PHOTOS_STRIP_LAYOUT_H
#define BROOK_PHOTOS_STRIP_LAYOUT_H

typedef struct StripParams {
    double tile_w, tile_h; /* focused tile size (px) */
    double gap;            /* focused gap (px); scales with the items */
    double scale_floor, scale_sigma; /* bell: floor + (1-floor)*exp(-(d/sigma)^2) */
    double alpha_min, alpha_step; /* alpha = max(alpha_min, 1 - alpha_step*|d|) */
} StripParams;

typedef struct StripItem {
    int index;     /* image index in [0, n) */
    double d;      /* signed distance from the focus, in items */
    double cx;     /* centre x relative to the strip centre (px) */
    double w, h;   /* tile size (px) */
    double scale, alpha;
} StripItem;

/* 96 px focus, scale 0.40 + 0.60*exp(-(d/2.4)^2), alpha max(0.35, 1-0.12|d|). */
StripParams strip_default_params(void);

double strip_scale(const StripParams *p, double d);
double strip_alpha(const StripParams *p, double d);
/* Centre offset of an item at signed distance d: the integral of
 * (tile_w + gap) * scale(s) from 0 to |d|, so tiles and gaps shrink together
 * and the motion is continuous for fractional d. */
double strip_offset(const StripParams *p, double d);
/* Opacity ramp towards the strip ends: 0 at |x| >= half, 1 inside the inner
 * (1 - 2*edge) of the width, smoothstep between (edge = 0.15 of the width). */
double strip_edge_alpha(double x, double half_width, double edge);

/* Wrap x into [0, n). */
double strip_wrap(double x, int n);
/* Signed circular distance i - f, wrapped into [-n/2, n/2). */
double strip_wrap_distance(int i, double f, int n);

/* Circular when n items more than cover the strip, so the wrap seam (at
 * distance n/2) is always off-screen. half_width is half the strip width. */
int strip_is_circular(const StripParams *p, int n, double half_width);

/* The focus value to animate towards when selecting `index` while the focus
 * currently sits at (unwrapped) `from`. Circular: the nearest unwrapped
 * equivalent of index, so next/prev at the ends slide one step. Linear: index
 * itself. `direction` (+1/-1, or 0 for "nearest") forces the travel sense in
 * circular mode, so next from the last image always moves forward. */
double strip_target(double from, int index, int n, int circular, int direction);

/* Fill out[] with the visible items (|cx| - w/2 < half_width), sorted so the
 * farthest items come first (draw order: the focused tile is drawn last, on
 * top). Returns the count (at most max). */
int strip_layout(const StripParams *p, int n, double f, int circular,
                 double half_width, StripItem *out, int max);

/* Index of the tile under x (relative to the strip centre) and y offset from
 * the tile row's centre line, or -1. Uses a laid-out item list. */
int strip_hit(const StripItem *items, int count, double x, double y);

/* Easing and animation helpers. */
double ease_out_cubic(double t);
typedef struct Tween {
    double from, to;
    double start, duration; /* seconds */
} Tween;
void tween_start(Tween *t, double from, double to, double now, double duration);
double tween_value(const Tween *t, double now);
int tween_done(const Tween *t, double now);

/* Natural ("human") filename order: digit runs compare numerically, the rest
 * case-insensitively (ASCII); ties fall back to plain strcmp. */
int photos_natural_cmp(const char *a, const char *b);
/* Image extensions Photos opens (case-insensitive). */
int photos_is_image_name(const char *name);

#endif
