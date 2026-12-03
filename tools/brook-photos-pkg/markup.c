#include "markup.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void mk_stroke_init(MkStroke *s, int color, double width)
{
    memset(s, 0, sizeof *s);
    s->color = color;
    s->width = width;
}

void mk_stroke_free(MkStroke *s)
{
    free(s->pts);
    s->pts = NULL;
    s->n = s->cap = 0;
}

int mk_stroke_add(MkStroke *s, MkPoint p)
{
    if (!isfinite(p.x) || !isfinite(p.y)) return 0;
    if (s->n > 0 && hypot(p.x - s->pts[s->n - 1].x, p.y - s->pts[s->n - 1].y) < MK_MIN_STEP) return 0;
    if (s->n == s->cap) {
        const int cap = s->cap ? s->cap * 2 : 64;
        MkPoint *pts = realloc(s->pts, (size_t)cap * sizeof *pts);
        if (!pts) return -1;
        s->pts = pts;
        s->cap = cap;
    }
    s->pts[s->n++] = p;
    return 1;
}

void mk_history_init(MkHistory *h, int limit)
{
    memset(h, 0, sizeof *h);
    h->limit = limit > 0 ? limit : 1;
    h->saved_top = -1;
}

static void drop_tail(MkHistory *h, int from)
{
    for (int i = from; i < h->count; ++i) mk_stroke_free(&h->strokes[i]);
    h->count = from;
}

void mk_history_clear(MkHistory *h)
{
    drop_tail(h, 0);
    h->top = h->base = 0;
    h->saved_top = -1;
}

void mk_history_free(MkHistory *h)
{
    mk_history_clear(h);
    free(h->strokes);
    h->strokes = NULL;
    h->cap = 0;
}

int mk_history_push(MkHistory *h, MkStroke *s)
{
    /* A save point inside the discarded redo tail can never come back. */
    if (h->saved_top > h->top) h->saved_top = -1;
    drop_tail(h, h->top);
    if (h->count == h->cap) {
        const int cap = h->cap ? h->cap * 2 : 32;
        MkStroke *strokes = realloc(h->strokes, (size_t)cap * sizeof *strokes);
        if (!strokes) {
            mk_stroke_free(s);
            return -1;
        }
        h->strokes = strokes;
        h->cap = cap;
    }
    h->strokes[h->count++] = *s;
    memset(s, 0, sizeof *s);
    h->top = h->count;
    if (h->top - h->base > h->limit) h->base = h->top - h->limit;
    return 0;
}

int mk_can_undo(const MkHistory *h) { return h->top > h->base; }
int mk_can_redo(const MkHistory *h) { return h->top < h->count; }

int mk_undo(MkHistory *h)
{
    if (!mk_can_undo(h)) return 0;
    --h->top;
    return 1;
}

int mk_redo(MkHistory *h)
{
    if (!mk_can_redo(h)) return 0;
    ++h->top;
    return 1;
}

int mk_dirty(const MkHistory *h) { return h->saved_top < 0 ? h->top > 0 : h->top != h->saved_top; }

void mk_mark_saved(MkHistory *h) { h->saved_top = h->top; }

void mk_segment_bezier(const MkPoint *in, int n, int i, MkPoint *c1, MkPoint *c2)
{
    const MkPoint p0 = in[i > 0 ? i - 1 : 0];
    const MkPoint p1 = in[i];
    const MkPoint p2 = in[i + 1 < n ? i + 1 : n - 1];
    const MkPoint p3 = in[i + 2 < n ? i + 2 : n - 1];
    c1->x = p1.x + (p2.x - p0.x) / 6;
    c1->y = p1.y + (p2.y - p0.y) / 6;
    c2->x = p2.x - (p3.x - p1.x) / 6;
    c2->y = p2.y - (p3.y - p1.y) / 6;
}

int mk_smooth(const MkPoint *in, int n, int per_segment, MkPoint *out, int out_cap)
{
    if (n <= 0) return 0;
    if (per_segment < 1) per_segment = 1;
    const int need = (n - 1) * per_segment + 1;
    if (!out) return need;
    int k = 0;
    for (int i = 0; i + 1 < n; ++i) {
        MkPoint c1, c2;
        mk_segment_bezier(in, n, i, &c1, &c2);
        const MkPoint a = in[i], b = in[i + 1];
        for (int j = 0; j < per_segment && k < out_cap; ++j) {
            const double t = (double)j / per_segment, u = 1 - t;
            const double w0 = u * u * u, w1 = 3 * u * u * t, w2 = 3 * u * t * t, w3 = t * t * t;
            out[k].x = w0 * a.x + w1 * c1.x + w2 * c2.x + w3 * b.x;
            out[k].y = w0 * a.y + w1 * c1.y + w2 * c2.y + w3 * b.y;
            ++k;
        }
    }
    if (k < out_cap) out[k++] = in[n - 1];
    return k;
}

MkView mk_view_compute(double win_w, double win_h, double img_w, double img_h,
                       double zoom, double pan_x, double pan_y)
{
    MkView v = {0, 0, 1};
    if (img_w <= 0 || img_h <= 0) return v;
    double s = zoom;
    if (s <= 0) {
        s = fmin(win_w / img_w, win_h / img_h);
        if (s > 1) s = 1;
        pan_x = pan_y = 0;
    }
    if (!(s > 0)) s = 1;
    v.scale = s;
    v.x = (win_w - img_w * s) / 2 + pan_x;
    v.y = (win_h - img_h * s) / 2 + pan_y;
    return v;
}

MkPoint mk_to_image(const MkView *v, double wx, double wy)
{
    MkPoint p = {(wx - v->x) / v->scale, (wy - v->y) / v->scale};
    return p;
}

MkPoint mk_to_window(const MkView *v, double ix, double iy)
{
    MkPoint p = {v->x + ix * v->scale, v->y + iy * v->scale};
    return p;
}

char *mk_edited_path(const char *path)
{
    static const char suffix[] = " (edited).png";
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    const size_t stem = dot && dot > base ? (size_t)(dot - path) : strlen(path);
    char *out = malloc(stem + sizeof suffix);
    if (!out) return NULL;
    memcpy(out, path, stem);
    memcpy(out + stem, suffix, sizeof suffix);
    return out;
}
