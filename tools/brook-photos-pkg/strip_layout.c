#include "strip_layout.h"

#include <math.h>
#include <string.h>

StripParams strip_default_params(void)
{
    StripParams p = {
        .tile_w = 128.0, .tile_h = 96.0, .gap = 10.0,
        .scale_floor = 0.40, .scale_sigma = 2.4,
        .alpha_min = 0.35, .alpha_step = 0.12,
    };
    return p;
}

double strip_scale(const StripParams *p, double d)
{
    const double u = d / p->scale_sigma;
    return p->scale_floor + (1.0 - p->scale_floor) * exp(-u * u);
}

double strip_alpha(const StripParams *p, double d)
{
    const double a = 1.0 - p->alpha_step * fabs(d);
    return a > p->alpha_min ? a : p->alpha_min;
}

/* Integral of the bell scale over [0, t], t >= 0 (closed form via erf). */
static double scale_integral(const StripParams *p, double t)
{
    const double f = p->scale_floor, s = p->scale_sigma;
    return f * t + (1.0 - f) * s * 0.886226925452758 /* sqrt(pi)/2 */ * erf(t / s);
}

double strip_edge_alpha(double x, double half_width, double edge)
{
    const double ramp = 2.0 * half_width * edge;
    if (ramp <= 0.0) return 1.0;
    double t = (half_width - fabs(x)) / ramp;
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    return t * t * (3.0 - 2.0 * t);
}

double strip_offset(const StripParams *p, double d)
{
    const double v = (p->tile_w + p->gap) * scale_integral(p, fabs(d));
    return d < 0 ? -v : v;
}

double strip_wrap(double x, int n)
{
    if (n <= 0) return 0.0;
    double r = fmod(x, (double)n);
    if (r < 0) r += n;
    if (r >= n) r = 0.0; /* fmod rounding at -tiny */
    return r;
}

double strip_wrap_distance(int i, double f, int n)
{
    if (n <= 0) return 0.0;
    double d = strip_wrap((double)i - f, n);
    if (d >= n * 0.5) d -= n;
    return d;
}

/* Smallest distance k whose tile lies fully outside half_width. */
static int reach(const StripParams *p, double half_width)
{
    int k = 0;
    while (k < 4096) {
        const double edge = strip_offset(p, k) - 0.5 * p->tile_w * strip_scale(p, k);
        if (edge >= half_width) return k;
        ++k;
    }
    return k;
}

int strip_is_circular(const StripParams *p, int n, double half_width)
{
    /* Each side shows up to reach-1 items; keep one more on each side for
     * the in-flight slide, so the seam never becomes visible. */
    return n >= 2 * reach(p, half_width) + 2;
}

double strip_target(double from, int index, int n, int circular, int direction)
{
    if (n <= 0) return 0.0;
    if (!circular) return (double)index;
    double delta = (double)index - strip_wrap(from, n);
    delta = strip_wrap(delta, n);
    if (delta >= n * 0.5) delta -= n;
    if (direction > 0 && delta < -0.5) delta += n;
    if (direction < 0 && delta > 0.5) delta -= n;
    return from + delta;
}

int strip_layout(const StripParams *p, int n, double f, int circular,
                 double half_width, StripItem *out, int max)
{
    if (n <= 0 || max <= 0) return 0;
    const int k = reach(p, half_width) + 1;
    const int centre = (int)floor(f + 0.5);
    int count = 0;
    int lo = centre - k, hi = centre + k;
    if (circular) {
        /* At most n distinct indices: a window of n consecutive values. */
        if (hi - lo + 1 > n) { lo = centre - (n - 1) / 2; hi = lo + n - 1; }
    } else {
        if (lo < 0) lo = 0;
        if (hi > n - 1) hi = n - 1;
    }
    for (int j = lo; j <= hi && count < max; ++j) {
        const int index = circular ? (int)strip_wrap(j, n) : j;
        const double d = circular ? strip_wrap_distance(index, f, n) : (double)index - f;
        const double s = strip_scale(p, d);
        StripItem it = {
            .index = index, .d = d, .cx = strip_offset(p, d),
            .w = p->tile_w * s, .h = p->tile_h * s,
            .scale = s, .alpha = strip_alpha(p, d),
        };
        if (fabs(it.cx) - 0.5 * it.w >= half_width) continue;
        out[count++] = it;
    }
    /* Farthest first (insertion sort; a strip holds a few dozen tiles). */
    for (int i = 1; i < count; ++i) {
        StripItem it = out[i];
        int j = i - 1;
        while (j >= 0 && fabs(out[j].d) < fabs(it.d)) { out[j + 1] = out[j]; --j; }
        out[j + 1] = it;
    }
    return count;
}

int strip_hit(const StripItem *items, int count, double x, double y)
{
    /* Topmost (nearest the focus) wins: walk in reverse draw order. */
    for (int i = count - 1; i >= 0; --i) {
        const StripItem *it = &items[i];
        if (fabs(x - it->cx) <= 0.5 * it->w && fabs(y) <= 0.5 * it->h) return it->index;
    }
    return -1;
}

double ease_out_cubic(double t)
{
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    const double u = 1.0 - t;
    return 1.0 - u * u * u;
}

void tween_start(Tween *t, double from, double to, double now, double duration)
{
    t->from = from;
    t->to = to;
    t->start = now;
    t->duration = duration;
}

double tween_value(const Tween *t, double now)
{
    if (t->duration <= 0.0) return t->to;
    const double e = ease_out_cubic((now - t->start) / t->duration);
    return t->from + (t->to - t->from) * e;
}

int tween_done(const Tween *t, double now)
{
    return t->duration <= 0.0 || now - t->start >= t->duration;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; }
static int digit(int c) { return c >= '0' && c <= '9'; }

int photos_natural_cmp(const char *a, const char *b)
{
    const char *x = a, *y = b;
    while (*x && *y) {
        if (digit((unsigned char)*x) && digit((unsigned char)*y)) {
            while (*x == '0' && digit((unsigned char)x[1])) ++x;
            while (*y == '0' && digit((unsigned char)y[1])) ++y;
            const char *xe = x, *ye = y;
            while (digit((unsigned char)*xe)) ++xe;
            while (digit((unsigned char)*ye)) ++ye;
            if (xe - x != ye - y) return (xe - x) < (ye - y) ? -1 : 1;
            for (; x < xe; ++x, ++y)
                if (*x != *y) return *x < *y ? -1 : 1;
            continue;
        }
        const int cx = lower((unsigned char)*x), cy = lower((unsigned char)*y);
        if (cx != cy) return cx < cy ? -1 : 1;
        ++x;
        ++y;
    }
    if (*x || *y) return *x ? 1 : -1;
    const int r = strcmp(a, b);
    return r < 0 ? -1 : r > 0;
}

int photos_is_image_name(const char *name)
{
    static const char *const ext[] = {
        "png", "jpg", "jpeg", "jpe", "webp", "gif", "bmp", "tif", "tiff", "ico", "tga",
    };
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || name[0] == '.') return 0;
    ++dot;
    for (unsigned i = 0; i < sizeof ext / sizeof ext[0]; ++i) {
        const char *e = ext[i], *s = dot;
        while (*e && *s && lower((unsigned char)*s) == *e) { ++e; ++s; }
        if (!*e && !*s) return 1;
    }
    return 0;
}
