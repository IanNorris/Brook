#include "loader.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "strip_layout.h"

/* Thumbnails farther than this from the focus are not worth decoding now. */
#define THUMB_DROP_DISTANCE 96
/* Above this a full decode goes through the scaled loader (cairo's image
 * surfaces stop at 32767 px and memory matters more than the pixels). */
#define FULL_MAX_SIDE 16384

typedef struct Job {
    LoadKind kind;
    int index;
    unsigned gen;
    int w, h;
    char *path;
} Job;

struct Loader {
    GMutex lock;
    GCond wake;
    GPtrArray *jobs; /* Job* */
    GThread **threads;
    int thread_count;
    int stopping;
    int focus, count;
    unsigned gen;
    LoadDone done;
    void *user;
};

typedef struct Delivery {
    Loader *loader;
    LoadResult *result;
} Delivery;

void load_result_free(LoadResult *r)
{
    if (!r) return;
    if (r->surface) cairo_surface_destroy(r->surface);
    if (r->screen) cairo_surface_destroy(r->screen);
    g_free(r->error);
    g_free(r);
}

cairo_surface_t *photos_surface_from_pixbuf(const GdkPixbuf *pb)
{
    const int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    const int channels = gdk_pixbuf_get_n_channels(pb), alpha = gdk_pixbuf_get_has_alpha(pb);
    const int src_stride = gdk_pixbuf_get_rowstride(pb);
    if (gdk_pixbuf_get_bits_per_sample(pb) != 8 || channels < 3) return NULL;
    const guint8 *src = gdk_pixbuf_read_pixels(pb);
    cairo_surface_t *s = cairo_image_surface_create(alpha ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24, w, h);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(s);
        return NULL;
    }
    cairo_surface_flush(s);
    uint8_t *dst = cairo_image_surface_get_data(s);
    const int dst_stride = cairo_image_surface_get_stride(s);
    for (int y = 0; y < h; ++y) {
        const guint8 *p = src + (size_t)y * src_stride;
        uint32_t *q = (uint32_t *)(dst + (size_t)y * dst_stride);
        for (int x = 0; x < w; ++x, p += channels) {
            uint32_t r = p[0], g = p[1], b = p[2], a = 255;
            if (alpha) {
                a = p[3];
                r = (r * a + 127) / 255;
                g = (g * a + 127) / 255;
                b = (b * a + 127) / 255;
            }
            q[x] = a << 24 | r << 16 | g << 8 | b;
        }
    }
    cairo_surface_mark_dirty(s);
    return s;
}

/* Scale src (sw x sh source rect at sx,sy) into a new w x h surface. */
static cairo_surface_t *scaled_copy(cairo_surface_t *src, double sx, double sy, double sw, double sh,
                                    int w, int h, cairo_format_t format)
{
    cairo_surface_t *out = cairo_image_surface_create(format, w, h);
    if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(out);
        return NULL;
    }
    cairo_t *cr = cairo_create(out);
    cairo_scale(cr, w / sw, h / sh);
    cairo_translate(cr, -sx, -sy);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    return out;
}

static GdkPixbuf *oriented(GdkPixbuf *pb)
{
    if (!pb) return NULL;
    GdkPixbuf *o = gdk_pixbuf_apply_embedded_orientation(pb);
    g_object_unref(pb);
    return o;
}

static void decode_thumb(const Job *j, LoadResult *r)
{
    int iw = 0, ih = 0;
    GError *err = NULL;
    if (!gdk_pixbuf_get_file_info(j->path, &iw, &ih) || iw <= 0 || ih <= 0) {
        r->error = g_strdup("unrecognised image");
        return;
    }
    /* Decode so the short side covers the tile's long side in either
     * orientation (EXIF rotation is unknown until the decode). */
    const int need = j->w > j->h ? j->w : j->h;
    double s = (double)need / (iw < ih ? iw : ih);
    if (s > 1.0) s = 1.0;
    const int dw = (int)ceil(iw * s), dh = (int)ceil(ih * s);
    GdkPixbuf *pb = oriented(gdk_pixbuf_new_from_file_at_scale(j->path, dw, dh, FALSE, &err));
    if (!pb) {
        r->error = g_strdup(err ? err->message : "decode failed");
        g_clear_error(&err);
        return;
    }
    cairo_surface_t *src = photos_surface_from_pixbuf(pb);
    const int pw = gdk_pixbuf_get_width(pb), ph = gdk_pixbuf_get_height(pb);
    g_object_unref(pb);
    if (!src) {
        r->error = g_strdup("unsupported pixel format");
        return;
    }
    /* Cover crop, centred. */
    const double ta = (double)j->w / j->h, pa = (double)pw / ph;
    double cw = pw, ch = ph;
    if (pa > ta) cw = ph * ta; else ch = pw / ta;
    r->surface = scaled_copy(src, (pw - cw) / 2, (ph - ch) / 2, cw, ch, j->w, j->h, CAIRO_FORMAT_ARGB32);
    cairo_surface_destroy(src);
    if (!r->surface) r->error = g_strdup("out of memory");
}

static void decode_full(const Job *j, LoadResult *r)
{
    int iw = 0, ih = 0;
    GError *err = NULL;
    if (!gdk_pixbuf_get_file_info(j->path, &iw, &ih)) {
        r->error = g_strdup("unrecognised image");
        return;
    }
    GdkPixbuf *pb;
    if (iw > FULL_MAX_SIDE || ih > FULL_MAX_SIDE)
        pb = gdk_pixbuf_new_from_file_at_size(j->path, FULL_MAX_SIDE, FULL_MAX_SIDE, &err);
    else
        pb = gdk_pixbuf_new_from_file(j->path, &err);
    pb = oriented(pb);
    if (!pb) {
        r->error = g_strdup(err ? err->message : "decode failed");
        g_clear_error(&err);
        return;
    }
    r->width = gdk_pixbuf_get_width(pb);
    r->height = gdk_pixbuf_get_height(pb);
    r->surface = photos_surface_from_pixbuf(pb);
    const int alpha = gdk_pixbuf_get_has_alpha(pb);
    g_object_unref(pb);
    if (!r->surface) {
        r->error = g_strdup("out of memory");
        return;
    }
    /* A screen-sized copy so fitting never downsamples the full image per frame. */
    const double s = fmin((double)j->w / r->width, (double)j->h / r->height);
    if (j->w > 0 && j->h > 0 && s < 0.75) {
        const int sw = (int)lround(r->width * s), sh = (int)lround(r->height * s);
        if (sw > 0 && sh > 0)
            r->screen = scaled_copy(r->surface, 0, 0, r->width, r->height, sw, sh,
                                    alpha ? CAIRO_FORMAT_ARGB32 : CAIRO_FORMAT_RGB24);
    }
}

static gboolean deliver(gpointer data)
{
    Delivery *d = data;
    d->loader->done(d->result, d->loader->user);
    g_free(d);
    return G_SOURCE_REMOVE;
}

static void post(Loader *l, LoadResult *r)
{
    Delivery *d = g_new0(Delivery, 1);
    d->loader = l;
    d->result = r;
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, deliver, d, NULL);
}

static void job_free(Job *j)
{
    g_free(j->path);
    g_free(j);
}

static LoadResult *result_for(const Job *j)
{
    LoadResult *r = g_new0(LoadResult, 1);
    r->kind = j->kind;
    r->index = j->index;
    r->gen = j->gen;
    return r;
}

/* Under lock: pick the most urgent job, dropping stale thumbnails. */
static Job *take(Loader *l)
{
    int best = -1;
    double best_score = 0;
    for (guint i = 0; i < l->jobs->len;) {
        Job *j = g_ptr_array_index(l->jobs, i);
        double dist = l->count > 0 ? fabs(strip_wrap_distance(j->index, l->focus, l->count)) : 0;
        if (j->kind == LOAD_THUMB && (j->gen != l->gen || dist > THUMB_DROP_DISTANCE)) {
            LoadResult *r = result_for(j);
            r->dropped = 1;
            post(l, r);
            job_free(g_ptr_array_steal_index_fast(l->jobs, i));
            continue;
        }
        const double score = (j->kind == LOAD_FULL ? 0 : 1e6) + dist;
        if (best < 0 || score < best_score) { best = (int)i; best_score = score; }
        ++i;
    }
    return best < 0 ? NULL : g_ptr_array_steal_index_fast(l->jobs, (guint)best);
}

static gpointer worker(gpointer data)
{
    Loader *l = data;
    g_mutex_lock(&l->lock);
    for (;;) {
        Job *j = NULL;
        while (!l->stopping && !(j = take(l))) g_cond_wait(&l->wake, &l->lock);
        if (l->stopping) {
            if (j) job_free(j);
            break;
        }
        g_mutex_unlock(&l->lock);
        LoadResult *r = result_for(j);
        if (j->kind == LOAD_THUMB) decode_thumb(j, r); else decode_full(j, r);
        job_free(j);
        post(l, r);
        g_mutex_lock(&l->lock);
    }
    g_mutex_unlock(&l->lock);
    return NULL;
}

Loader *loader_new(int threads, LoadDone done, void *user)
{
    Loader *l = g_new0(Loader, 1);
    g_mutex_init(&l->lock);
    g_cond_init(&l->wake);
    l->jobs = g_ptr_array_new();
    l->done = done;
    l->user = user;
    l->thread_count = threads < 1 ? 1 : threads;
    l->threads = g_new0(GThread *, l->thread_count);
    for (int i = 0; i < l->thread_count; ++i) l->threads[i] = g_thread_new("photos-decode", worker, l);
    return l;
}

void loader_request(Loader *l, LoadKind kind, int index, const char *path, unsigned gen, int w, int h)
{
    Job *j = g_new0(Job, 1);
    j->kind = kind;
    j->index = index;
    j->gen = gen;
    j->w = w;
    j->h = h;
    j->path = g_strdup(path);
    g_mutex_lock(&l->lock);
    g_ptr_array_add(l->jobs, j);
    g_cond_signal(&l->wake);
    g_mutex_unlock(&l->lock);
}

void loader_set_focus(Loader *l, int focus, int count, unsigned gen)
{
    g_mutex_lock(&l->lock);
    l->focus = focus;
    l->count = count;
    l->gen = gen;
    g_mutex_unlock(&l->lock);
}

void loader_free(Loader *l)
{
    g_mutex_lock(&l->lock);
    l->stopping = 1;
    g_cond_broadcast(&l->wake);
    g_mutex_unlock(&l->lock);
    for (int i = 0; i < l->thread_count; ++i) g_thread_join(l->threads[i]);
    for (guint i = 0; i < l->jobs->len; ++i) job_free(g_ptr_array_index(l->jobs, i));
    g_ptr_array_free(l->jobs, TRUE);
    g_free(l->threads);
    g_cond_clear(&l->wake);
    g_mutex_clear(&l->lock);
    /* Results already posted reference l: the caller frees the loader only
     * when the main loop has finished (app exit). */
    g_free(l);
}
