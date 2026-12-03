#include "markup.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int near(double a, double b, double eps) { return fabs(a - b) < eps; }

static void push_dot(MkHistory *h, double x, int color)
{
    MkStroke s;
    mk_stroke_init(&s, color, 4);
    assert(mk_stroke_add(&s, (MkPoint){x, x}) == 1);
    assert(mk_history_push(h, &s) == 0);
    assert(s.pts == NULL && s.n == 0); /* ownership moved */
}

static void test_history(void)
{
    MkHistory h;
    mk_history_init(&h, 4);
    assert(!mk_can_undo(&h) && !mk_can_redo(&h) && !mk_dirty(&h));
    assert(!mk_undo(&h) && !mk_redo(&h));

    push_dot(&h, 1, 0);
    push_dot(&h, 2, 1);
    push_dot(&h, 3, 2);
    assert(h.top == 3 && h.count == 3 && mk_dirty(&h));
    assert(mk_undo(&h) && h.top == 2 && mk_can_redo(&h));
    assert(mk_undo(&h) && h.top == 1);
    assert(mk_redo(&h) && h.top == 2 && h.strokes[1].color == 1);
    /* A new stroke clears the redo tail. */
    push_dot(&h, 9, 4);
    assert(h.top == 3 && h.count == 3 && !mk_can_redo(&h) && h.strokes[2].color == 4);
    assert(!mk_redo(&h));

    /* Limit: only the last 4 strokes can be undone; older ones are baked. */
    for (int i = 0; i < 10; ++i) push_dot(&h, 20 + i, i % 5);
    assert(h.top == 13 && h.base == 9);
    int undone = 0;
    while (mk_undo(&h)) ++undone;
    assert(undone == 4 && h.top == 9 && !mk_can_undo(&h));
    assert(mk_redo(&h) && mk_redo(&h) && h.top == 11);

    /* Save tracking. */
    mk_mark_saved(&h);
    assert(!mk_dirty(&h));
    assert(mk_undo(&h) && mk_dirty(&h));
    assert(mk_redo(&h) && !mk_dirty(&h));
    assert(mk_undo(&h));
    push_dot(&h, 50, 0); /* the saved state is gone from history now */
    assert(mk_dirty(&h));

    mk_history_clear(&h);
    assert(h.top == 0 && h.count == 0 && !mk_dirty(&h) && !mk_can_undo(&h));
    push_dot(&h, 1, 0);
    assert(h.top == 1 && mk_can_undo(&h));
    mk_history_free(&h);
}

static void test_stroke_add(void)
{
    MkStroke s;
    mk_stroke_init(&s, 2, 6);
    assert(mk_stroke_add(&s, (MkPoint){10, 10}) == 1);
    assert(mk_stroke_add(&s, (MkPoint){10, 10}) == 0); /* duplicate */
    assert(mk_stroke_add(&s, (MkPoint){10.3, 10.2}) == 0); /* jitter */
    assert(mk_stroke_add(&s, (MkPoint){NAN, 3}) == 0);
    assert(mk_stroke_add(&s, (MkPoint){12, 10}) == 1);
    for (int i = 0; i < 500; ++i) assert(mk_stroke_add(&s, (MkPoint){13 + i, 10}) == 1);
    assert(s.n == 502 && s.color == 2 && s.width == 6);
    mk_stroke_free(&s);
    assert(s.n == 0 && s.pts == NULL);
}

static double dist_to_polyline(MkPoint p, const MkPoint *q, int n)
{
    double best = INFINITY;
    for (int i = 0; i + 1 < n; ++i) {
        const double dx = q[i + 1].x - q[i].x, dy = q[i + 1].y - q[i].y;
        const double l2 = dx * dx + dy * dy;
        double t = l2 > 0 ? ((p.x - q[i].x) * dx + (p.y - q[i].y) * dy) / l2 : 0;
        t = fmax(0, fmin(1, t));
        best = fmin(best, hypot(p.x - q[i].x - t * dx, p.y - q[i].y - t * dy));
    }
    if (n == 1) best = hypot(p.x - q[0].x, p.y - q[0].y);
    return best;
}

static void test_smooth(void)
{
    MkPoint out[512];
    /* A single point is a dot. */
    const MkPoint one[] = {{5, 7}};
    assert(mk_smooth(one, 1, 8, NULL, 0) == 1);
    assert(mk_smooth(one, 1, 8, out, 512) == 1 && out[0].x == 5 && out[0].y == 7);
    assert(mk_smooth(one, 0, 8, out, 512) == 0);

    /* Endpoints preserved and the curve passes through every input point. */
    const MkPoint zig[] = {{0, 0}, {10, 8}, {20, -3}, {31, 12}, {40, 0}, {45, 30}};
    const int n = 6, per = 8;
    const int m = mk_smooth(zig, n, per, out, 512);
    assert(m == (n - 1) * per + 1);
    assert(out[0].x == 0 && out[0].y == 0 && out[m - 1].x == 45 && out[m - 1].y == 30);
    for (int i = 0; i < n; ++i) assert(near(out[i * per].x, zig[i].x, 1e-9) && near(out[i * per].y, zig[i].y, 1e-9));
    /* Between the inputs it stays close to the control polygon. */
    for (int k = 0; k < m; ++k) assert(dist_to_polyline(out[k], zig, n) < 4);
    /* The output is capped. */
    assert(mk_smooth(zig, n, per, out, 10) == 10);

    /* A straight line stays straight (and monotonic for evenly spaced input). */
    MkPoint line[12];
    for (int i = 0; i < 12; ++i) line[i] = (MkPoint){3 + 2.0 * i, 1 + 1.0 * i};
    const int ml = mk_smooth(line, 12, 6, out, 512);
    for (int k = 0; k < ml; ++k) {
        assert(near(out[k].y - 1, (out[k].x - 3) / 2, 1e-9));
        if (k) assert(out[k].x >= out[k - 1].x - 1e-12);
    }
    /* Uneven spacing along a line: still on the line. */
    const MkPoint uneven[] = {{0, 0}, {1, 1}, {1.5, 1.5}, {9, 9}, {9.2, 9.2}, {20, 20}};
    const int mu = mk_smooth(uneven, 6, 10, out, 512);
    for (int k = 0; k < mu; ++k) assert(near(out[k].x, out[k].y, 1e-9));

    /* Duplicate points (even all of them) never produce NaN. */
    const MkPoint dup[] = {{4, 4}, {4, 4}, {4, 4}, {8, 2}, {8, 2}, {8, 2}};
    const int md = mk_smooth(dup, 6, 8, out, 512);
    for (int k = 0; k < md; ++k) assert(isfinite(out[k].x) && isfinite(out[k].y));
    const MkPoint same[] = {{1, 1}, {1, 1}};
    const int ms = mk_smooth(same, 2, 8, out, 512);
    for (int k = 0; k < ms; ++k) assert(out[k].x == 1 && out[k].y == 1);

    /* Bezier controls for a two-point stroke lie on the segment. */
    MkPoint c1, c2;
    const MkPoint two[] = {{0, 0}, {6, 0}};
    mk_segment_bezier(two, 2, 0, &c1, &c2);
    assert(near(c1.x, 1, 1e-12) && near(c2.x, 5, 1e-12) && c1.y == 0 && c2.y == 0);
}

static void test_view(void)
{
    /* Fit: a 4000x2000 image in a 1000x800 window is scaled 0.25, centred. */
    MkView v = mk_view_compute(1000, 800, 4000, 2000, 0, 123, 456);
    assert(near(v.scale, 0.25, 1e-12) && near(v.x, 0, 1e-12) && near(v.y, 150, 1e-12));
    /* Fit never upscales. */
    v = mk_view_compute(1000, 800, 200, 100, 0, 0, 0);
    assert(v.scale == 1 && near(v.x, 400, 1e-12) && near(v.y, 350, 1e-12));
    /* Degenerate image size does not divide by zero. */
    v = mk_view_compute(1000, 800, 0, 0, 0, 0, 0);
    assert(v.scale == 1);

    const double zooms[] = {0, 0.1, 0.5, 1, 2.75, 16};
    const double pans[][2] = {{0, 0}, {-300, 120}, {512.5, -77.25}};
    for (unsigned z = 0; z < sizeof zooms / sizeof *zooms; ++z)
        for (unsigned p = 0; p < 3; ++p) {
            v = mk_view_compute(1180, 760, 2560, 1440, zooms[z], pans[p][0], pans[p][1]);
            for (double ix = -10; ix < 2600; ix += 97.3)
                for (double iy = 0; iy < 1500; iy += 113.1) {
                    const MkPoint w = mk_to_window(&v, ix, iy);
                    const MkPoint back = mk_to_image(&v, w.x, w.y);
                    assert(near(back.x, ix, 1e-9) && near(back.y, iy, 1e-9));
                }
            /* Image centre sits at the window centre plus pan when zoomed. */
            const MkPoint c = mk_to_window(&v, 1280, 720);
            const double px = zooms[z] > 0 ? pans[p][0] : 0, py = zooms[z] > 0 ? pans[p][1] : 0;
            assert(near(c.x, 590 + px, 1e-9) && near(c.y, 380 + py, 1e-9));
        }
    /* A point fixed in image space moves with zoom by exactly the scale. */
    const MkView a = mk_view_compute(1000, 1000, 500, 500, 1, 0, 0);
    const MkView b = mk_view_compute(1000, 1000, 500, 500, 2, 0, 0);
    const MkPoint pa = mk_to_window(&a, 100, 100), pb = mk_to_window(&b, 100, 100);
    assert(near(pa.x, 350, 1e-12) && near(pb.x, 200, 1e-12));
}

static void test_edited_path(void)
{
    const char *cases[][2] = {
        {"/home/u/Pictures/Screenshots/Screenshot 2026-12-03 10-00-00.png",
         "/home/u/Pictures/Screenshots/Screenshot 2026-12-03 10-00-00 (edited).png"},
        {"/a/photo.jpeg", "/a/photo (edited).png"},
        {"/a.b/photo", "/a.b/photo (edited).png"},
        {"/a/.hidden", "/a/.hidden (edited).png"},
        {"rel.tar.webp", "rel.tar (edited).png"},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        char *p = mk_edited_path(cases[i][0]);
        if (strcmp(p, cases[i][1])) {
            fprintf(stderr, "edited path: %s -> %s (want %s)\n", cases[i][0], p, cases[i][1]);
            abort();
        }
        free(p);
    }
}

int main(void)
{
    test_history();
    test_stroke_add();
    test_smooth();
    test_view();
    test_edited_path();
    puts("PHOTOS_MARKUP_PASS");
    return 0;
}
