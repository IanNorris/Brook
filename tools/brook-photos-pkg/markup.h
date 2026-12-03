/* Photos markup: pen strokes, undo/redo history, stroke smoothing and the
 * image <-> window coordinate mapping. Pure C (libc + libm) so it is
 * host-testable without GTK.
 *
 * Strokes live in IMAGE pixel coordinates (of the oriented, decoded image),
 * so they stay put under zoom and pan and flatten 1:1 onto the full-size
 * image when saving. Widths are image px too: the pen width is chosen in
 * window px and divided by the view scale at the moment the stroke starts.
 *
 * Smoothing: a uniform Catmull-Rom spline through the (de-duplicated) input
 * points, emitted as one cubic Bezier per segment (control points
 * p1 + (p2 - p0)/6 and p2 - (p3 - p1)/6), with the end points repeated as
 * phantom neighbours. The curve passes exactly through every input point,
 * keeps collinear input collinear, and needs no division, so repeated
 * points cannot produce NaN. */
#ifndef BROOK_PHOTOS_MARKUP_H
#define BROOK_PHOTOS_MARKUP_H

typedef struct MkPoint {
    double x, y;
} MkPoint;

typedef struct MkStroke {
    MkPoint *pts;
    int n, cap;
    int color;    /* index into the pen palette */
    double width; /* image px */
} MkStroke;

/* Input points closer than this (image px) to the previous kept point are
 * dropped: they add nothing but jitter. */
#define MK_MIN_STEP 0.75

void mk_stroke_init(MkStroke *s, int color, double width);
void mk_stroke_free(MkStroke *s);
/* Appends p unless it is within MK_MIN_STEP of the last point (the first
 * point is always kept). Returns 1 if appended, 0 if skipped, -1 on OOM. */
int mk_stroke_add(MkStroke *s, MkPoint p);

/* History: strokes[0, top) are visible, strokes[top, count) are redoable.
 * Committing a stroke discards the redo tail. At most `limit` undo steps
 * are kept: older strokes are "baked" (base) and can no longer be undone. */
typedef struct MkHistory {
    MkStroke *strokes;
    int count, cap;
    int top;
    int base;
    int limit;
    int saved_top; /* top at the last save, or -1 when unknown */
} MkHistory;

void mk_history_init(MkHistory *h, int limit);
void mk_history_free(MkHistory *h);
void mk_history_clear(MkHistory *h);
/* Takes ownership of *s (it is reset to empty). Returns 0, or -1 on OOM
 * (the stroke is then freed). */
int mk_history_push(MkHistory *h, MkStroke *s);
int mk_can_undo(const MkHistory *h);
int mk_can_redo(const MkHistory *h);
int mk_undo(MkHistory *h); /* 1 if something was undone */
int mk_redo(MkHistory *h);
/* Visible strokes differ from what was last saved (or exist, if never saved). */
int mk_dirty(const MkHistory *h);
void mk_mark_saved(MkHistory *h);

/* Catmull-Rom segment i (from in[i] to in[i+1], 0 <= i < n-1) as a cubic
 * Bezier: in[i], *c1, *c2, in[i+1]. */
void mk_segment_bezier(const MkPoint *in, int n, int i, MkPoint *c1, MkPoint *c2);
/* Samples the smoothed curve: `per_segment` points per segment plus the
 * final point. A single point yields that point. Returns the number of
 * points written (capped at out_cap), or the number needed if out is NULL. */
int mk_smooth(const MkPoint *in, int n, int per_segment, MkPoint *out, int out_cap);

/* The image's placement in the window: window = origin + image * scale. */
typedef struct MkView {
    double x, y, scale;
} MkView;

/* Fit scale never upscales; zoom > 0 replaces it and pan offsets the centre. */
MkView mk_view_compute(double win_w, double win_h, double img_w, double img_h,
                       double zoom, double pan_x, double pan_y);
MkPoint mk_to_image(const MkView *v, double wx, double wy);
MkPoint mk_to_window(const MkView *v, double ix, double iy);

/* "<dir>/<stem> (edited).png" for "<dir>/<stem>.<ext>" (no extension: the
 * whole name is the stem). Caller frees. */
char *mk_edited_path(const char *path);

#endif
