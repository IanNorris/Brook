#include "strip_layout.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int near(double a, double b) { return fabs(a - b) < 1e-9; }

static void test_curves(void)
{
    const StripParams p = strip_default_params();
    assert(near(strip_scale(&p, 0), 1.0));
    assert(fabs(strip_scale(&p, 1) - (0.40 + 0.60 * exp(-1 / 5.76))) < 1e-12);
    assert(near(strip_scale(&p, -2), strip_scale(&p, 2)));
    assert(strip_scale(&p, 10) > 0.40 && strip_scale(&p, 10) < 0.4001);
    /* Smooth falloff: no two outer steps collapse to the same size before d=6. */
    for (int d = 0; d < 6; ++d) assert(strip_scale(&p, d) - strip_scale(&p, d + 1) > 0.005);
    assert(near(strip_edge_alpha(0, 500, 0.15), 1));
    assert(near(strip_edge_alpha(500, 500, 0.15), 0) && near(strip_edge_alpha(-600, 500, 0.15), 0));
    assert(near(strip_edge_alpha(350, 500, 0.15), 1) && near(strip_edge_alpha(-425, 500, 0.15), 0.5));
    assert(near(strip_alpha(&p, 0), 1.0));
    assert(near(strip_alpha(&p, 3), 0.64));
    assert(near(strip_alpha(&p, -50), 0.35));
    /* The offset is odd, monotonic and continuous across the scale knee. */
    assert(near(strip_offset(&p, 0), 0));
    double prev = 0;
    for (double d = 0.01; d < 20; d += 0.01) {
        const double o = strip_offset(&p, d);
        assert(near(o, -strip_offset(&p, -d)));
        assert(o > prev);
        assert(o - prev <= (p.tile_w + p.gap) * 0.01 + 1e-9);
        prev = o;
    }
    /* The offset is the integral of the pitch: check it numerically, and
     * that neighbouring pitches track the mean of the two tile sizes. */
    double sum = 0;
    for (int k = 0; k < 40000; ++k) sum += strip_scale(&p, (k + 0.5) * 1e-4) * 1e-4;
    assert(fabs(strip_offset(&p, 4) - (p.tile_w + p.gap) * sum) < 1e-6);
    for (int d = 0; d < 10; ++d) {
        const double pitch = strip_offset(&p, d + 1) - strip_offset(&p, d);
        const double mean = (p.tile_w + p.gap) * 0.5 * (strip_scale(&p, d) + strip_scale(&p, d + 1));
        assert(fabs(pitch - mean) < 0.05 * mean);
        if (d) assert(pitch < strip_offset(&p, d) - strip_offset(&p, d - 1) + 1e-9); /* tightens outward */
    }
    /* Far out every step has the floor pitch. */
    assert(fabs(strip_offset(&p, 12) - strip_offset(&p, 11) - (p.tile_w + p.gap) * p.scale_floor) < 1e-6);
}

static void test_wrap(void)
{
    assert(near(strip_wrap(-1, 10), 9));
    assert(near(strip_wrap(10, 10), 0));
    assert(near(strip_wrap(23.5, 10), 3.5));
    assert(near(strip_wrap_distance(0, 9, 10), 1));
    assert(near(strip_wrap_distance(9, 0, 10), -1));
    assert(near(strip_wrap_distance(5, 0, 10), -5)); /* [-n/2, n/2) */
    assert(near(strip_wrap_distance(3, 12.5, 10), 0.5));
}

static void test_targets(void)
{
    /* Circular: next from the last slides forward one step. */
    assert(near(strip_target(29, 0, 30, 1, +1), 30));
    assert(near(strip_target(0, 29, 30, 1, -1), -1));
    assert(near(strip_target(60, 3, 30, 1, 0), 63));
    assert(near(strip_target(4.7, 6, 30, 1, +1), 6));
    /* Forcing a direction across more than half the ring. */
    assert(near(strip_target(0, 20, 30, 1, +1), 20));
    assert(near(strip_target(0, 20, 30, 1, 0), -10));
    /* Linear: plain indices, so wrap-around slides back across. */
    assert(near(strip_target(1, 0, 2, 0, +1), 0));
}

static void check_unique(const StripItem *it, int count, int n)
{
    char *seen = calloc((size_t)n, 1);
    for (int i = 0; i < count; ++i) {
        assert(it[i].index >= 0 && it[i].index < n);
        assert(!seen[it[i].index]);
        seen[it[i].index] = 1;
        if (i) assert(fabs(it[i - 1].d) >= fabs(it[i].d)); /* far first */
    }
    free(seen);
}

static void test_layout(void)
{
    const StripParams p = strip_default_params();
    const double half = 500;
    StripItem items[256];

    /* Few images: linear, every one shown once, focus centred and on top. */
    assert(!strip_is_circular(&p, 2, half));
    int c = strip_layout(&p, 2, 0, 0, half, items, 256);
    assert(c == 2);
    check_unique(items, c, 2);
    assert(items[1].index == 0 && near(items[1].cx, 0) && near(items[1].scale, 1));
    assert(items[0].index == 1 && items[0].cx > 0);
    c = strip_layout(&p, 2, 1, 0, half, items, 256);
    assert(c == 2 && items[1].index == 1 && items[0].index == 0 && items[0].cx < 0);
    c = strip_layout(&p, 1, 0, 0, half, items, 256);
    assert(c == 1 && items[0].index == 0);
    assert(strip_layout(&p, 0, 0, 0, half, items, 256) == 0);

    /* Many images: circular, both sides filled at the ends of the list. */
    assert(strip_is_circular(&p, 30, half));
    c = strip_layout(&p, 30, 0, 1, half, items, 256);
    check_unique(items, c, 30);
    int left = 0, right = 0;
    for (int i = 0; i < c; ++i) {
        if (items[i].cx < 0) ++left;
        if (items[i].cx > 0) ++right;
        if (items[i].index == 29) assert(items[i].cx < 0);
    }
    assert(left == right && left >= 5);
    /* The visible span reaches the strip edges. */
    double extent = 0;
    for (int i = 0; i < c; ++i) {
        const double e = fabs(items[i].cx) + items[i].w / 2;
        if (e > extent) extent = e;
    }
    assert(extent >= half);
    /* Every drawn tile intersects the strip. */
    for (int i = 0; i < c; ++i) assert(fabs(items[i].cx) - items[i].w / 2 < half);

    /* Mid-slide across the seam (29 -> 30 == 0): still unique, still full,
     * and the wrap seam (distance n/2) is not on screen. */
    c = strip_layout(&p, 30, 29.5, 1, half, items, 256);
    check_unique(items, c, 30);
    for (int i = 0; i < c; ++i) assert(fabs(items[i].d) < 14.5);

    /* 2000 images: the strip only touches the visible window. */
    c = strip_layout(&p, 2000, 1234.25, 1, half, items, 256);
    assert(c > 8 && c < 64);
    check_unique(items, c, 2000);

    /* Continuity: a tile's position moves smoothly as the focus slides. */
    double last = 0;
    for (int s = 0; s <= 100; ++s) {
        const double f = 10 + s / 100.0;
        c = strip_layout(&p, 30, f, 1, half, items, 256);
        double cx = NAN;
        for (int i = 0; i < c; ++i) if (items[i].index == 12) cx = items[i].cx;
        assert(!isnan(cx));
        if (s) assert(cx < last && last - cx < 2.0);
        last = cx;
    }

    /* Hit testing returns the topmost tile. */
    c = strip_layout(&p, 30, 5, 1, half, items, 256);
    assert(strip_hit(items, c, 0, 0) == 5);
    assert(strip_hit(items, c, strip_offset(&p, 1), 0) == 6);
    assert(strip_hit(items, c, strip_offset(&p, -2), 10) == 3);
    assert(strip_hit(items, c, 0, 60) == -1);
    assert(strip_hit(items, c, half + 200, 0) == -1);
}

static void test_tween(void)
{
    Tween t;
    tween_start(&t, 0, 10, 1.0, 0.22);
    assert(near(tween_value(&t, 1.0), 0));
    assert(tween_value(&t, 1.11) > 5); /* ease-out: past halfway at half time */
    assert(near(tween_value(&t, 1.2201), 10) && tween_done(&t, 1.2201));
    assert(near(tween_value(&t, 5), 10));
    assert(near(ease_out_cubic(-1), 0) && near(ease_out_cubic(2), 1));
}

static int cmp(const void *a, const void *b)
{
    return photos_natural_cmp(*(const char *const *)a, *(const char *const *)b);
}

static void test_natural(void)
{
    const char *names[] = {"img10.png", "IMG2.png", "img1.png", "img02.png", "a.png", "img1b.png",
                           "Screenshot 2026-12-03 10-00-09.png", "Screenshot 2026-12-03 9-59-59.png"};
    const char *want[] = {"a.png", "img1.png", "img1b.png", "IMG2.png", "img02.png", "img10.png",
                          "Screenshot 2026-12-03 9-59-59.png", "Screenshot 2026-12-03 10-00-09.png"};
    qsort(names, 8, sizeof names[0], cmp);
    for (int i = 0; i < 8; ++i) {
        if (strcmp(names[i], want[i])) { fprintf(stderr, "%d: %s != %s\n", i, names[i], want[i]); abort(); }
    }
    assert(photos_natural_cmp("x", "x") == 0);
    assert(photos_natural_cmp("x", "x1") < 0);
    assert(photos_is_image_name("a.JPG") && photos_is_image_name("b.webp") && photos_is_image_name("c.jpeg"));
    assert(!photos_is_image_name("a.txt") && !photos_is_image_name(".png") && !photos_is_image_name("png"));
    assert(!photos_is_image_name("a.pngx"));
}

int main(void)
{
    test_curves();
    test_wrap();
    test_targets();
    test_layout();
    test_tween();
    test_natural();
    puts("PHOTOS_STRIP_LAYOUT_PASS");
    return 0;
}
