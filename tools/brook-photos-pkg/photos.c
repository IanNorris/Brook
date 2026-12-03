/* Photos: Brook's image viewer.
 *
 * One GtkDrawingArea draws everything with cairo: the image (fit, centred,
 * never upscaled unless zoomed), a top bar, circular prev/next buttons, a
 * play pill and a fisheye film strip that wraps around. Controls fade in on
 * pointer motion and out after 2 s idle. Animations run on the frame clock
 * only while something moves; decoding happens on loader.c's worker pool. */
#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "brook_appearance.h"
#include "brook_theme.h"
#include "loader.h"
#include "strip_layout.h"

#define APP_ID "org.brook.Photos"

/* Geometry (logical px). */
#define TOPBAR_H 52.0
#define TOP_SCRIM 72.0     /* neutral black, 55% -> 0 */
#define BOTTOM_SCRIM 150.0 /* neutral black, 0 -> 65%, behind strip and pill */
#define STRIP_BOTTOM 15.0  /* window bottom to the focused tile (ring at 12) */
#define STRIP_EDGE 0.15    /* tiles dissolve over the outer 15% each side */
#define NAV_R 24.0
#define NAV_MARGIN 20.0
#define PILL_H 36.0
#define PILL_GAP 12.0 /* between the pill and the focused tile's ring */

/* Motion (seconds). */
#define CONTROLS_FADE 0.18
#define CONTROLS_IDLE_MS 2000
#define STRIP_SLIDE 0.22
#define IMAGE_FADE 0.15
#define SLIDE_FADE 0.40
#define SLIDE_INTERVAL_MS 4000

#define FULL_CACHE 4
#define THUMB_CAPACITY 640
#define MAX_STRIP_ITEMS 256

typedef struct Photo {
    char *path;
    char *name;
    gint64 mtime;
} Photo;

typedef struct FullImage {
    int index; /* -1 when empty */
    unsigned gen;
    int pending, failed;
    cairo_surface_t *full, *screen;
    cairo_surface_t *fit; /* device-pixel copy for the current fit size */
    int fit_w, fit_h;
    int width, height;
    gint64 used;
} FullImage;

typedef enum { THUMB_PENDING = 1, THUMB_READY, THUMB_FAILED } ThumbState;
typedef struct Thumb {
    ThumbState state;
    cairo_surface_t *surface;
} Thumb;

typedef enum { HIT_NONE, HIT_PREV, HIT_NEXT, HIT_PLAY, HIT_STRIP, HIT_TOPBAR } HitKind;

typedef struct Colors {
    double accent[3], ink[3], muted[3], backing[3], halo[3];
    double backing_alpha; /* Glass reads through more than Opaque */
} Colors;

typedef struct App {
    GtkWidget *window, *area;
    GPtrArray *photos; /* Photo* */
    char *folder;
    int sort_by_date;
    unsigned gen;
    int current;

    Loader *loader;
    FullImage full[FULL_CACHE];
    GHashTable *thumbs; /* index -> Thumb* */
    int thumb_w, thumb_h; /* device px */
    int screen_w, screen_h;

    /* Display: the image on screen and the one fading out. */
    int shown;                 /* index whose image is drawn (may lag current) */
    cairo_surface_t *from_img; /* fading-out image (full-size or screen copy) */
    double from_x, from_y, from_w, from_h;
    Tween xfade;
    int xfading;
    double xfade_hold; /* debug: freeze the crossfade at this t (<0 = off) */

    /* Strip. */
    StripParams sp;
    double strip_f;
    double strip_target;
    Tween strip_tween;
    int strip_moving;
    StripItem items[MAX_STRIP_ITEMS];
    int item_count;
    double strip_half;

    /* Controls. */
    double ctl;
    Tween ctl_tween;
    int ctl_moving;
    int ctl_target;
    guint idle_timer;
    HitKind hover;
    int hover_thumb;
    int pointer_in;
    int force_hidden; /* debug */

    /* Zoom and pan. zoom == 0 means fit. */
    double zoom;
    double pan_x, pan_y; /* image centre offset from the window centre (px) */
    int dragging;
    double drag_x, drag_y, drag_pan_x, drag_pan_y;

    int playing;
    guint slide_timer;
    int fullscreen;
    guint tick_id;
    double now;

    /* Draw-time statistics, printed when a debug script quits. */
    gint64 draws, draw_us, draw_max_us;

    Colors c;
    PangoFontDescription *font_title, *font_meta;
} App;

static App app;

/* ------------------------------------------------------------------ utils */

static double now_s(void) { return g_get_monotonic_time() / 1e6; }

static int count(void) { return (int)app.photos->len; }
static Photo *photo(int i) { return g_ptr_array_index(app.photos, i); }

static void rgb_of(uint32_t c, double out[3])
{
    out[0] = ((c >> 16) & 255) / 255.0;
    out[1] = ((c >> 8) & 255) / 255.0;
    out[2] = (c & 255) / 255.0;
}

static void set_rgba(cairo_t *cr, const double c[3], double a) { cairo_set_source_rgba(cr, c[0], c[1], c[2], a); }

static void load_colors(void)
{
    uint64_t selection = BROOK_THEME_SELECTION_DEFAULT;
    long glass_status = -1;
    const long sel = syscall(0xB02L, (long)BROOK_THEME_OP_MATERIAL_QUERY, 0L);
    if (sel >= 0 && brook_selection_valid((uint64_t)sel)) selection = (uint64_t)sel;
    glass_status = syscall(0xB02L, (long)BROOK_THEME_OP_STATUS, 0L);
    const int glass_available = glass_status < 0 ? 1 : (glass_status & BROOK_THEME_STATUS_GLASS_AVAILABLE) != 0;
    const unsigned resolved = brook_theme_resolve(brook_selection_theme(selection), glass_available);
    BrookHueTokens hue;
    brook_hue_derive_selection(selection, &hue);
    /* A photo viewer is dark chrome whatever the mode. */
    BrookThemePalette p;
    brook_theme_build_palette(&hue, resolved, 1, &p);
    const BrookChromeTokens *t = &hue.chrome[1];
    const int glass = resolved == BROOK_THEME_GLASS;
    rgb_of(p.accent, app.c.accent);
    rgb_of(p.text, app.c.ink);
    rgb_of(p.mutedText, app.c.muted);
    rgb_of(p.halo, app.c.halo);
    /* Backing: the chrome material, deepened towards the shade tint so it
     * sits quietly over photographs. */
    rgb_of(brook_mix(BROOK_CHROME_SHADE, glass ? t->glass : t->flat, 45), app.c.backing);
    app.c.backing_alpha = glass ? 0.68 : 0.88;
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r)
{
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

static int width(void) { return gtk_widget_get_allocated_width(app.area); }
static int height(void) { return gtk_widget_get_allocated_height(app.area); }
static int scale_factor(void) { return gtk_widget_get_scale_factor(app.area); }

/* -------------------------------------------------------------- animation */

static gboolean tick(GtkWidget *w, GdkFrameClock *clock, gpointer data);

static void animate(void)
{
    if (!app.tick_id) app.tick_id = gtk_widget_add_tick_callback(app.area, tick, NULL, NULL);
    gtk_widget_queue_draw(app.area);
}

static void set_cursor(void);

static void controls_to(int visible)
{
    if (app.force_hidden) visible = 0;
    if (app.ctl_target == visible && (app.ctl_moving || app.ctl == (double)visible)) return;
    app.ctl_target = visible;
    tween_start(&app.ctl_tween, app.ctl, visible, now_s(), CONTROLS_FADE * fabs(visible - app.ctl));
    app.ctl_moving = 1;
    set_cursor();
    animate();
}

static gboolean idle_hide(gpointer data)
{
    (void)data;
    app.idle_timer = 0;
    /* Stay visible while a control is under the pointer. */
    if (app.hover == HIT_NONE) controls_to(0);
    return G_SOURCE_REMOVE;
}

static void poke_controls(void)
{
    controls_to(1);
    if (app.idle_timer) g_source_remove(app.idle_timer);
    app.idle_timer = g_timeout_add(CONTROLS_IDLE_MS, idle_hide, NULL);
}

/* ---------------------------------------------------------- image caching */

static void full_clear(FullImage *f)
{
    if (f->full) cairo_surface_destroy(f->full);
    if (f->screen) cairo_surface_destroy(f->screen);
    if (f->fit) cairo_surface_destroy(f->fit);
    memset(f, 0, sizeof *f);
    f->index = -1;
}

static FullImage *full_find(int index)
{
    for (int i = 0; i < FULL_CACHE; ++i)
        if (app.full[i].index == index && app.full[i].gen == app.gen) return &app.full[i];
    return NULL;
}

static int full_distance(int index)
{
    return count() ? (int)fabs(strip_wrap_distance(index, app.current, count())) : 0;
}

static void full_request(int index)
{
    if (index < 0 || index >= count() || full_find(index)) return;
    /* Evict the slot farthest from the current image. */
    FullImage *slot = NULL;
    for (int i = 0; i < FULL_CACHE; ++i) {
        FullImage *f = &app.full[i];
        if (f->index < 0 || f->gen != app.gen) { slot = f; break; }
        if (f->index == app.shown || f->index == app.current) continue;
        if (!slot || full_distance(f->index) > full_distance(slot->index)) slot = f;
    }
    if (!slot) return;
    full_clear(slot);
    slot->index = index;
    slot->gen = app.gen;
    slot->pending = 1;
    loader_request(app.loader, LOAD_FULL, index, photo(index)->path, app.gen, app.screen_w, app.screen_h);
}

static void thumb_free(gpointer p)
{
    Thumb *t = p;
    if (t->surface) cairo_surface_destroy(t->surface);
    g_free(t);
}

static Thumb *thumb_get(int index)
{
    Thumb *t = g_hash_table_lookup(app.thumbs, GINT_TO_POINTER(index));
    if (!t) {
        t = g_new0(Thumb, 1);
        t->state = THUMB_PENDING;
        g_hash_table_insert(app.thumbs, GINT_TO_POINTER(index), t);
        loader_request(app.loader, LOAD_THUMB, index, photo(index)->path, app.gen, app.thumb_w, app.thumb_h);
    }
    return t;
}

static void thumbs_trim(void)
{
    if (g_hash_table_size(app.thumbs) <= THUMB_CAPACITY) return;
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, app.thumbs);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        const Thumb *t = value;
        if (t->state == THUMB_PENDING) continue;
        if (fabs(strip_wrap_distance(GPOINTER_TO_INT(key), app.current, count())) > THUMB_CAPACITY / 4)
            g_hash_table_iter_remove(&it);
    }
}

static void begin_show(int index);

static void on_loaded(LoadResult *r, void *user)
{
    (void)user;
    if (r->gen != app.gen) { /* from a folder that has since been replaced */
        load_result_free(r);
        return;
    }
    if (r->kind == LOAD_THUMB) {
        Thumb *t = g_hash_table_lookup(app.thumbs, GINT_TO_POINTER(r->index));
        if (t) {
            if (r->dropped) {
                g_hash_table_remove(app.thumbs, GINT_TO_POINTER(r->index));
            } else {
                t->state = r->surface ? THUMB_READY : THUMB_FAILED;
                t->surface = r->surface;
                r->surface = NULL;
            }
            thumbs_trim();
            if (app.ctl > 0) gtk_widget_queue_draw(app.area);
        }
    } else {
        FullImage *f = full_find(r->index);
        if (f) {
            f->pending = 0;
            f->failed = r->surface == NULL;
            f->full = r->surface;
            f->screen = r->screen;
            f->width = r->width;
            f->height = r->height;
            r->surface = r->screen = NULL;
            if (r->error) g_printerr("brook-photos: %s: %s\n", photo(r->index)->name, r->error);
            if (r->index == app.current && app.shown != app.current) begin_show(app.current);
        }
    }
    load_result_free(r);
}

/* ----------------------------------------------------------- image layout */

/* Fit scale (image px -> logical px), never above 1:1. */
static double fit_scale(const FullImage *f)
{
    if (!f || f->width <= 0 || f->height <= 0) return 1;
    const double s = fmin((double)width() / f->width, (double)height() / f->height);
    return s < 1 ? s : 1;
}

static double view_scale(const FullImage *f) { return app.zoom > 0 ? app.zoom : fit_scale(f); }

static void clamp_pan(const FullImage *f)
{
    if (!f) return;
    const double s = view_scale(f);
    const double mx = fmax(0, (f->width * s - width()) / 2), my = fmax(0, (f->height * s - height()) / 2);
    app.pan_x = fmin(mx, fmax(-mx, app.pan_x));
    app.pan_y = fmin(my, fmax(-my, app.pan_y));
}

static void image_rect(const FullImage *f, double *x, double *y, double *w, double *h)
{
    const double s = view_scale(f);
    *w = f->width * s;
    *h = f->height * s;
    *x = (width() - *w) / 2 + (app.zoom > 0 ? app.pan_x : 0);
    *y = (height() - *h) / 2 + (app.zoom > 0 ? app.pan_y : 0);
}

/* Best source for drawing f at w x h logical px; may build the fit copy. */
static cairo_surface_t *image_source(FullImage *f, double w, double h)
{
    const int sf = scale_factor();
    const int dw = (int)lround(w * sf), dh = (int)lround(h * sf);
    if (app.zoom > 0) {
        if (f->screen && dw <= cairo_image_surface_get_width(f->screen)) return f->screen;
        return f->full;
    }
    if (dw >= f->width) return f->full; /* 1:1 or larger: exact pixels */
    if (!f->fit || f->fit_w != dw || f->fit_h != dh) {
        cairo_surface_t *src = f->screen && cairo_image_surface_get_width(f->screen) >= dw ? f->screen : f->full;
        if (f->fit) cairo_surface_destroy(f->fit);
        f->fit = cairo_image_surface_create(cairo_image_surface_get_format(src), dw, dh);
        cairo_t *cr = cairo_create(f->fit);
        cairo_scale(cr, (double)dw / cairo_image_surface_get_width(src), (double)dh / cairo_image_surface_get_height(src));
        cairo_set_source_surface(cr, src, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_paint(cr);
        cairo_destroy(cr);
        f->fit_w = dw;
        f->fit_h = dh;
    }
    return f->fit;
}

static void paint_surface(cairo_t *cr, cairo_surface_t *s, double x, double y, double w, double h, double alpha)
{
    const double sw = cairo_image_surface_get_width(s), sh = cairo_image_surface_get_height(s);
    cairo_save(cr);
    cairo_rectangle(cr, x, y, w, h);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, w / sw, h / sh);
    cairo_set_source_surface(cr, s, 0, 0);
    const double ratio = w * scale_factor() / sw;
    cairo_pattern_set_filter(cairo_get_source(cr),
                             fabs(ratio - 1) < 1e-3 ? CAIRO_FILTER_NEAREST :
                             ratio > 2 ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint_with_alpha(cr, alpha);
    cairo_restore(cr);
}

/* --------------------------------------------------------------- navigation */

static void update_title(void)
{
    if (!count()) {
        gtk_window_set_title(GTK_WINDOW(app.window), "Photos");
        return;
    }
    char *t = g_strdup_printf("%s — Photos", photo(app.current)->name);
    gtk_window_set_title(GTK_WINDOW(app.window), t);
    g_free(t);
}

/* Start showing `index` (its full image is cached and decoded). */
static void begin_show(int index)
{
    FullImage *f = full_find(index);
    if (!f || f->pending) return;
    FullImage *old = full_find(app.shown);
    if (app.from_img) cairo_surface_destroy(app.from_img);
    app.from_img = NULL;
    if (old && old->full && old != f && width() > 0) {
        double x, y, w, h;
        image_rect(old, &x, &y, &w, &h);
        cairo_surface_t *src = image_source(old, w, h);
        app.from_img = cairo_surface_reference(src);
        app.from_x = x;
        app.from_y = y;
        app.from_w = w;
        app.from_h = h;
        tween_start(&app.xfade, 0, 1, now_s(), app.playing ? SLIDE_FADE : IMAGE_FADE);
        app.xfading = 1;
    }
    app.shown = index;
    app.zoom = 0;
    app.pan_x = app.pan_y = 0;
    animate();
}

static void request_around(void)
{
    if (!count()) return;
    loader_set_focus(app.loader, app.current, count(), app.gen);
    full_request(app.current);
    full_request((app.current + 1) % count());
    full_request((app.current + count() - 1) % count());
}

static void restart_slideshow(void);

static void go_to(int index, int direction)
{
    const int n = count();
    if (!n) return;
    index = ((index % n) + n) % n;
    const int circular = strip_is_circular(&app.sp, n, app.strip_half);
    app.strip_target = strip_target(app.strip_target, index, n, circular, direction);
    tween_start(&app.strip_tween, app.strip_f, app.strip_target, now_s(), STRIP_SLIDE);
    app.strip_moving = 1;
    app.current = index;
    update_title();
    request_around();
    if (full_find(index) && !full_find(index)->pending) begin_show(index);
    if (app.playing) restart_slideshow();
    animate();
}

static gboolean slide_next(gpointer data)
{
    (void)data;
    app.slide_timer = 0;
    if (!app.playing) return G_SOURCE_REMOVE;
    go_to(app.current + 1, +1);
    return G_SOURCE_REMOVE;
}

static void restart_slideshow(void)
{
    if (app.slide_timer) g_source_remove(app.slide_timer);
    app.slide_timer = app.playing ? g_timeout_add(SLIDE_INTERVAL_MS, slide_next, NULL) : 0;
}

static void toggle_play(void)
{
    app.playing = !app.playing && count() > 1;
    restart_slideshow();
    poke_controls();
    gtk_widget_queue_draw(app.area);
}

static void toggle_fullscreen(void)
{
    if (app.fullscreen) gtk_window_unfullscreen(GTK_WINDOW(app.window));
    else gtk_window_fullscreen(GTK_WINDOW(app.window));
}

/* Zoom to `z` (0 = fit) keeping the image point under (px, py) fixed. */
static void zoom_to(double z, double px, double py)
{
    FullImage *f = full_find(app.shown);
    if (!f || f->pending || f->failed) return;
    const double fit = fit_scale(f);
    const double old = view_scale(f);
    if (z > 0 && z <= fit * 1.0001) z = 0;
    if (z > 16) z = 16;
    const double ns = z > 0 ? z : fit;
    /* Image coords of the anchor under the old view. */
    double x, y, w, h;
    image_rect(f, &x, &y, &w, &h);
    const double ix = (px - x) / old, iy = (py - y) / old;
    app.zoom = z;
    if (z > 0) {
        app.pan_x = px - ix * ns - (width() - f->width * ns) / 2;
        app.pan_y = py - iy * ns - (height() - f->height * ns) / 2;
        clamp_pan(f);
    } else {
        app.pan_x = app.pan_y = 0;
    }
    set_cursor();
    gtk_widget_queue_draw(app.area);
}

static void zoom_step(double factor, double px, double py)
{
    FullImage *f = full_find(app.shown);
    if (!f || f->pending || f->failed) return;
    zoom_to(view_scale(f) * factor, px, py);
}

static void zoom_toggle(void)
{
    FullImage *f = full_find(app.shown);
    if (!f || f->pending || f->failed) return;
    zoom_to(app.zoom > 0 ? 0 : 1.0, width() / 2.0, height() / 2.0);
}

/* ---------------------------------------------------------------- folders */

static gint photo_cmp(gconstpointer a, gconstpointer b)
{
    const Photo *x = *(Photo *const *)a, *y = *(Photo *const *)b;
    if (app.sort_by_date && x->mtime != y->mtime) return x->mtime < y->mtime ? -1 : 1;
    return photos_natural_cmp(x->name, y->name);
}

static void photo_free(gpointer p)
{
    Photo *ph = p;
    g_free(ph->path);
    g_free(ph->name);
    g_free(ph);
}

static void open_folder(const char *folder, const char *select_name)
{
    g_ptr_array_set_size(app.photos, 0);
    g_free(app.folder);
    app.folder = g_strdup(folder);
    ++app.gen;
    GDir *dir = g_dir_open(folder, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            if (!photos_is_image_name(name)) continue;
            char *path = g_build_filename(folder, name, NULL);
            struct stat st;
            if (stat(path, &st) || !S_ISREG(st.st_mode)) { g_free(path); continue; }
            Photo *p = g_new0(Photo, 1);
            p->path = path;
            p->name = g_strdup(name);
            p->mtime = (gint64)st.st_mtime;
            g_ptr_array_add(app.photos, p);
        }
        g_dir_close(dir);
    }
    g_ptr_array_sort(app.photos, photo_cmp);
    int start = 0;
    for (int i = 0; select_name && i < count(); ++i)
        if (!strcmp(photo(i)->name, select_name)) { start = i; break; }
    g_hash_table_remove_all(app.thumbs);
    for (int i = 0; i < FULL_CACHE; ++i) full_clear(&app.full[i]);
    app.current = app.shown = start;
    app.shown = -1;
    app.strip_f = app.strip_target = start;
    app.strip_moving = 0;
    update_title();
    request_around();
}

/* ------------------------------------------------------------------ hits */

static void nav_centre(int next, double *x, double *y)
{
    *x = next ? width() - NAV_MARGIN - NAV_R : NAV_MARGIN + NAV_R;
    *y = height() / 2.0;
}

/* Centre line of the tile row, and the top of the strip's hit band. */
static double strip_row_y(void) { return height() - STRIP_BOTTOM - app.sp.tile_h / 2; }
static double strip_top(void) { return strip_row_y() - app.sp.tile_h / 2 - 6; }

static void pill_rect(double *x, double *y, double *w, double *h, PangoLayout *layout)
{
    int tw = 0, th = 0;
    if (layout) pango_layout_get_pixel_size(layout, &tw, &th);
    *h = PILL_H;
    *w = 14 + 22 + 10 + tw + 16;
    *x = (width() - *w) / 2;
    *y = strip_row_y() - app.sp.tile_h / 2 - 3 - PILL_GAP - *h;
}

static PangoLayout *counter_layout(cairo_t *cr)
{
    PangoLayout *l = cr ? pango_cairo_create_layout(cr) : gtk_widget_create_pango_layout(app.area, NULL);
    char text[64];
    snprintf(text, sizeof text, "%d / %d", count() ? app.current + 1 : 0, count());
    pango_layout_set_text(l, text, -1);
    pango_layout_set_font_description(l, app.font_meta);
    return l;
}

static HitKind hit(double x, double y, int *thumb)
{
    if (thumb) *thumb = -1;
    if (app.ctl < 0.05 || !count()) return HIT_NONE;
    for (int next = 0; next < 2; ++next) {
        double cx, cy;
        nav_centre(next, &cx, &cy);
        if (hypot(x - cx, y - cy) <= NAV_R + 4) return next ? HIT_NEXT : HIT_PREV;
    }
    PangoLayout *l = counter_layout(NULL);
    double px, py, pw, ph;
    pill_rect(&px, &py, &pw, &ph, l);
    g_object_unref(l);
    if (x >= px && x <= px + pw && y >= py && y <= py + ph) return HIT_PLAY;
    if (y >= strip_top()) {
        const int t = strip_hit(app.items, app.item_count, x - width() / 2.0, y - strip_row_y());
        if (thumb) *thumb = t;
        return HIT_STRIP;
    }
    if (y <= TOPBAR_H) return HIT_TOPBAR;
    return HIT_NONE;
}

static void set_cursor(void)
{
    GdkWindow *w = gtk_widget_get_window(app.area);
    if (!w) return;
    const char *name = NULL;
    if (app.ctl_target == 0 && !app.dragging) name = "none";
    else if (app.zoom > 0 && app.hover == HIT_NONE) name = app.dragging ? "grabbing" : "grab";
    else if (app.hover == HIT_PREV || app.hover == HIT_NEXT || app.hover == HIT_PLAY ||
             (app.hover == HIT_STRIP && app.hover_thumb >= 0)) name = "pointer";
    GdkCursor *c = name ? gdk_cursor_new_from_name(gdk_window_get_display(w), name) : NULL;
    gdk_window_set_cursor(w, c);
    if (c) g_object_unref(c);
}

/* ---------------------------------------------------------------- drawing */

static void draw_text(cairo_t *cr, PangoLayout *l, double x, double y, const double rgb[3], double a)
{
    /* A soft halo keeps pale text legible over bright photographs. */
    cairo_move_to(cr, x, y + 1);
    set_rgba(cr, app.c.halo, 0.55 * a);
    pango_cairo_show_layout(cr, l);
    cairo_move_to(cr, x, y);
    set_rgba(cr, rgb, a);
    pango_cairo_show_layout(cr, l);
}

static void draw_glass_circle(cairo_t *cr, double cx, double cy, double r, double a, int hover, int pressed)
{
    /* Shadow. */
    cairo_pattern_t *sh = cairo_pattern_create_radial(cx, cy + 2, r - 2, cx, cy + 2, r + 8);
    cairo_pattern_add_color_stop_rgba(sh, 0, 0, 0, 0, 0.30 * a);
    cairo_pattern_add_color_stop_rgba(sh, 1, 0, 0, 0, 0);
    cairo_arc(cr, cx, cy + 2, r + 8, 0, 2 * M_PI);
    cairo_set_source(cr, sh);
    cairo_fill(cr);
    cairo_pattern_destroy(sh);
    /* Body. */
    const double body = fmin(1, app.c.backing_alpha + (hover ? 0.16 : 0) + (pressed ? 0.08 : 0));
    cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    set_rgba(cr, app.c.backing, body * a);
    cairo_fill_preserve(cr);
    /* Sheen: a soft highlight on the upper half. */
    cairo_pattern_t *g = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
    cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, (hover ? 0.16 : 0.11) * a);
    cairo_pattern_add_color_stop_rgba(g, 0.5, 1, 1, 1, 0.02 * a);
    cairo_pattern_add_color_stop_rgba(g, 1, 1, 1, 1, 0);
    cairo_set_source(cr, g);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
    /* Rim: brighter at the top. */
    cairo_arc(cr, cx, cy, r - 0.5, 0, 2 * M_PI);
    cairo_pattern_t *rim = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
    cairo_pattern_add_color_stop_rgba(rim, 0, 1, 1, 1, (hover ? 0.34 : 0.24) * a);
    cairo_pattern_add_color_stop_rgba(rim, 1, 1, 1, 1, 0.06 * a);
    cairo_set_source(cr, rim);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    cairo_pattern_destroy(rim);
}

static void draw_nav(cairo_t *cr, int next, double a)
{
    double cx, cy;
    nav_centre(next, &cx, &cy);
    const int hover = app.hover == (next ? HIT_NEXT : HIT_PREV);
    draw_glass_circle(cr, cx, cy, NAV_R, a, hover, 0);
    const double s = next ? 1 : -1, k = 7;
    cairo_move_to(cr, cx - s * k * 0.45, cy - k);
    cairo_line_to(cr, cx + s * k * 0.55, cy);
    cairo_line_to(cr, cx - s * k * 0.45, cy + k);
    cairo_set_line_width(cr, 2.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    set_rgba(cr, app.c.ink, 0.95 * a);
    cairo_stroke(cr);
}

static void draw_pill(cairo_t *cr, double a)
{
    PangoLayout *l = counter_layout(cr);
    double x, y, w, h;
    pill_rect(&x, &y, &w, &h, l);
    const int hover = app.hover == HIT_PLAY;
    rounded_rect(cr, x, y, w, h, h / 2);
    set_rgba(cr, app.c.backing, fmin(1, app.c.backing_alpha + (hover ? 0.14 : 0)) * a);
    cairo_fill_preserve(cr);
    cairo_pattern_t *g = cairo_pattern_create_linear(0, y, 0, y + h);
    cairo_pattern_add_color_stop_rgba(g, 0, 1, 1, 1, 0.10 * a);
    cairo_pattern_add_color_stop_rgba(g, 0.55, 1, 1, 1, 0);
    cairo_set_source(cr, g);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
    rounded_rect(cr, x + 0.5, y + 0.5, w - 1, h - 1, (h - 1) / 2);
    cairo_set_source_rgba(cr, 1, 1, 1, (hover ? 0.28 : 0.18) * a);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    /* Play / pause glyph in an accent disc when playing. */
    const double gx = x + 14 + 11, gy = y + h / 2;
    if (app.playing) {
        cairo_arc(cr, gx, gy, 12, 0, 2 * M_PI);
        set_rgba(cr, app.c.accent, 0.9 * a);
        cairo_fill(cr);
        set_rgba(cr, app.c.ink, a);
        rounded_rect(cr, gx - 5, gy - 6, 3.4, 12, 1);
        rounded_rect(cr, gx + 1.6, gy - 6, 3.4, 12, 1);
        cairo_fill(cr);
    } else {
        cairo_move_to(cr, gx - 4, gy - 6.5);
        cairo_line_to(cr, gx + 7, gy);
        cairo_line_to(cr, gx - 4, gy + 6.5);
        cairo_close_path(cr);
        set_rgba(cr, app.c.ink, 0.95 * a);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(cr, 1.5);
        cairo_fill_preserve(cr);
        cairo_stroke(cr);
    }
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);
    draw_text(cr, l, x + 14 + 22 + 10, y + (h - th) / 2.0, app.c.ink, 0.92 * a);
    g_object_unref(l);
}

/* A neutral black scrim, clear at y_clear and `alpha` dark at y_dark, with
 * an eased ramp so neither end shows an edge. Neutral, so photos aren't
 * colour-cast. */
static void scrim(cairo_t *cr, double y_clear, double y_dark, double alpha)
{
    cairo_pattern_t *g = cairo_pattern_create_linear(0, y_clear, 0, y_dark);
    for (int i = 0; i <= 12; ++i) {
        const double t = i / 12.0;
        cairo_pattern_add_color_stop_rgba(g, t, 0, 0, 0, alpha * t * t * (3 - 2 * t));
    }
    cairo_rectangle(cr, 0, fmin(y_clear, y_dark), width(), fabs(y_dark - y_clear));
    cairo_set_source(cr, g);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
}

static void draw_topbar(cairo_t *cr, double a)
{
    const double w = width();
    scrim(cr, TOP_SCRIM, 0, 0.55 * a);
    if (!count()) return;

    char meta[128] = "";
    FullImage *f = full_find(app.current);
    if (f && !f->pending && !f->failed) {
        FullImage *shown = full_find(app.shown);
        const int pct = (int)lround(100 * view_scale(shown ? shown : f));
        snprintf(meta, sizeof meta, "%d × %d   ·   %d%%", f->width, f->height, pct);
    } else if (f && f->failed) {
        snprintf(meta, sizeof meta, "Can't open this image");
    }
    PangoLayout *m = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(m, app.font_meta);
    pango_layout_set_text(m, meta, -1);
    int mw, mh;
    pango_layout_get_pixel_size(m, &mw, &mh);

    PangoLayout *t = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(t, app.font_title);
    pango_layout_set_text(t, photo(app.current)->name, -1);
    pango_layout_set_ellipsize(t, PANGO_ELLIPSIZE_MIDDLE);
    pango_layout_set_width(t, (int)fmax(40, w - 3 * 20 - mw) * PANGO_SCALE);
    int tw, th;
    pango_layout_get_pixel_size(t, &tw, &th);
    draw_text(cr, t, 20, (TOPBAR_H - th) / 2.0, app.c.ink, a);
    /* Ink at reduced alpha: mutedText is tuned for the chrome fill and
     * disappears over bright photographs. */
    draw_text(cr, m, w - 20 - mw, (TOPBAR_H - mh) / 2.0, app.c.ink, 0.74 * a);
    g_object_unref(t);
    g_object_unref(m);
}

static void draw_strip(cairo_t *cr, double a)
{
    const double w = width(), oy = strip_row_y(), ox = w / 2;
    scrim(cr, height() - BOTTOM_SCRIM, height(), 0.65 * a);
    /* Tiles go into a group masked by a horizontal ramp, so the strip
     * dissolves towards the window edges instead of being cut by them. */
    const double band = app.sp.tile_h / 2 + 8;
    cairo_save(cr);
    cairo_rectangle(cr, 0, oy - band, w, 2 * band);
    cairo_clip(cr);
    cairo_push_group(cr);
    for (int i = 0; i < app.item_count; ++i) {
        const StripItem *it = &app.items[i];
        const double x = ox + it->cx - it->w / 2, y = oy - it->h / 2;
        const double r = 6 * it->scale;
        const double ta = it->alpha * a;
        const Thumb *t = thumb_get(it->index);
        const int hover = app.hover == HIT_STRIP && app.hover_thumb == it->index;
        /* Drop shadow under the nearer tiles. */
        if (fabs(it->d) < 2.5) {
            rounded_rect(cr, x - 1, y + 2, it->w + 2, it->h + 2, r + 1);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.28 * ta * (1 - fabs(it->d) / 2.5));
            cairo_fill(cr);
        }
        rounded_rect(cr, x, y, it->w, it->h, r);
        if (t->state == THUMB_READY) {
            cairo_save(cr);
            cairo_clip_preserve(cr);
            const double sw = cairo_image_surface_get_width(t->surface);
            const double sh = cairo_image_surface_get_height(t->surface);
            cairo_translate(cr, x, y);
            cairo_scale(cr, it->w / sw, it->h / sh);
            cairo_set_source_surface(cr, t->surface, 0, 0);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
            cairo_paint_with_alpha(cr, ta);
            cairo_restore(cr);
            cairo_new_path(cr);
        } else {
            /* Placeholder tile until the decode lands. */
            cairo_set_source_rgba(cr, 1, 1, 1, (t->state == THUMB_FAILED ? 0.04 : 0.08) * ta);
            cairo_fill(cr);
            if (t->state == THUMB_FAILED) {
                const double cx = x + it->w / 2, cy = y + it->h / 2, k = 6 * it->scale;
                cairo_move_to(cr, cx - k, cy - k); cairo_line_to(cr, cx + k, cy + k);
                cairo_move_to(cr, cx + k, cy - k); cairo_line_to(cr, cx - k, cy + k);
                set_rgba(cr, app.c.muted, 0.6 * ta);
                cairo_set_line_width(cr, 1.5);
                cairo_stroke(cr);
            }
        }
        /* Hairline rim; brighter on hover. */
        rounded_rect(cr, x + 0.5, y + 0.5, it->w - 1, it->h - 1, r);
        cairo_set_source_rgba(cr, 1, 1, 1, (hover ? 0.42 : 0.12) * ta);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        /* Accent focus ring: follows the slide, strongest at the centre. */
        const double ring = 1 - fabs(it->d) * 1.6;
        if (ring > 0) {
            rounded_rect(cr, x - 3, y - 3, it->w + 6, it->h + 6, r + 3);
            set_rgba(cr, app.c.accent, ring * a);
            cairo_set_line_width(cr, 2);
            cairo_stroke(cr);
        }
    }
    cairo_pop_group_to_source(cr);
    cairo_pattern_t *mask = cairo_pattern_create_linear(0, 0, w, 0);
    for (int i = 0; i <= 16; ++i) {
        const double x = w * STRIP_EDGE * i / 16.0;
        const double e = strip_edge_alpha(x - ox, ox, STRIP_EDGE);
        cairo_pattern_add_color_stop_rgba(mask, x / w, 0, 0, 0, e);
        cairo_pattern_add_color_stop_rgba(mask, 1 - x / w, 0, 0, 0, e);
    }
    cairo_mask(cr, mask);
    cairo_pattern_destroy(mask);
    cairo_restore(cr);
}

static void layout_strip(void)
{
    app.strip_half = width() / 2.0;
    const int n = count();
    const int circular = strip_is_circular(&app.sp, n, app.strip_half);
    double f = app.strip_f;
    if (!circular) f = fmin(n - 1, fmax(0, strip_wrap(f, n > 0 ? n : 1)));
    app.item_count = strip_layout(&app.sp, n, f, circular, app.strip_half, app.items, MAX_STRIP_ITEMS);
}

static void draw_empty(cairo_t *cr)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l, app.font_title);
    char *home_rel = app.folder ? g_strdup(app.folder) : g_strdup("this folder");
    const char *home = g_get_home_dir();
    if (home && app.folder && g_str_has_prefix(app.folder, home)) {
        g_free(home_rel);
        home_rel = g_strconcat("~", app.folder + strlen(home), NULL);
    }
    char *text = g_strdup_printf("No images in %s", home_rel);
    pango_layout_set_text(l, text, -1);
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);
    draw_text(cr, l, (width() - tw) / 2.0, (height() - th) / 2.0, app.c.muted, 1);
    g_free(text);
    g_free(home_rel);
    g_object_unref(l);
}

static void draw_all(cairo_t *cr)
{
    cairo_set_source_rgb(cr, 0x0b / 255.0, 0x0d / 255.0, 0x10 / 255.0);
    cairo_paint(cr);
    if (!count()) {
        draw_empty(cr);
        draw_topbar(cr, app.ctl);
        return;
    }
    double t = 1;
    if (app.xfading) t = app.xfade_hold >= 0 ? app.xfade_hold : tween_value(&app.xfade, app.now);
    if (app.xfading && app.from_img) {
        const double fa = 1 - fmax(0, (t - 0.35) / 0.65);
        paint_surface(cr, app.from_img, app.from_x, app.from_y, app.from_w, app.from_h, fa);
    }
    FullImage *f = full_find(app.shown);
    if (f && f->full) {
        double x, y, w, h;
        image_rect(f, &x, &y, &w, &h);
        paint_surface(cr, image_source(f, w, h), x, y, w, h, app.xfading ? fmin(1, t / 0.65) : 1);
    } else if (f && f->failed) {
        PangoLayout *l = pango_cairo_create_layout(cr);
        pango_layout_set_font_description(l, app.font_meta);
        pango_layout_set_text(l, "This image can't be opened", -1);
        int tw, th;
        pango_layout_get_pixel_size(l, &tw, &th);
        draw_text(cr, l, (width() - tw) / 2.0, (height() - th) / 2.0, app.c.muted, 1);
        g_object_unref(l);
    }
    layout_strip();
    const double a = app.ctl;
    if (a <= 0.001) return;
    draw_topbar(cr, a);
    draw_strip(cr, a);
    if (count() > 1) {
        draw_nav(cr, 0, a);
        draw_nav(cr, 1, a);
    }
    draw_pill(cr, a);
}

static gboolean on_draw(GtkWidget *w, cairo_t *cr, gpointer data)
{
    (void)w;
    (void)data;
    if (!app.tick_id) app.now = now_s();
    const gint64 t0 = g_get_monotonic_time();
    draw_all(cr);
    const gint64 dt = g_get_monotonic_time() - t0;
    app.draws++;
    app.draw_us += dt;
    if (dt > app.draw_max_us) app.draw_max_us = dt;
    return TRUE;
}

static gboolean tick(GtkWidget *w, GdkFrameClock *clock, gpointer data)
{
    (void)w;
    (void)data;
    app.now = gdk_frame_clock_get_frame_time(clock) / 1e6;
    /* The frame clock and now_s() share the monotonic clock. */
    int busy = 0;
    if (app.strip_moving) {
        app.strip_f = tween_value(&app.strip_tween, app.now);
        if (tween_done(&app.strip_tween, app.now)) {
            app.strip_moving = 0;
            /* Keep the unwrapped focus bounded. */
            const int n = count();
            if (n > 0) {
                const double base = floor(app.strip_target / n) * n;
                app.strip_f -= base;
                app.strip_target -= base;
            }
        } else {
            busy = 1;
        }
    }
    if (app.ctl_moving) {
        app.ctl = tween_value(&app.ctl_tween, app.now);
        if (tween_done(&app.ctl_tween, app.now)) app.ctl_moving = 0; else busy = 1;
    }
    if (app.xfading && app.xfade_hold < 0) {
        if (tween_done(&app.xfade, app.now)) {
            app.xfading = 0;
            if (app.from_img) cairo_surface_destroy(app.from_img);
            app.from_img = NULL;
        } else {
            busy = 1;
        }
    }
    gtk_widget_queue_draw(app.area);
    if (!busy) {
        app.tick_id = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ input */

static void update_hover(double x, double y)
{
    int thumb;
    const HitKind h = hit(x, y, &thumb);
    if (h != app.hover || thumb != app.hover_thumb) {
        app.hover = h;
        app.hover_thumb = thumb;
        gtk_widget_queue_draw(app.area);
    }
    set_cursor();
}

static gboolean on_motion(GtkWidget *w, GdkEventMotion *e, gpointer data)
{
    (void)w;
    (void)data;
    if (app.dragging) {
        app.pan_x = app.drag_pan_x + (e->x - app.drag_x);
        app.pan_y = app.drag_pan_y + (e->y - app.drag_y);
        clamp_pan(full_find(app.shown));
        gtk_widget_queue_draw(app.area);
        return TRUE;
    }
    poke_controls();
    update_hover(e->x, e->y);
    return TRUE;
}

static gboolean on_leave(GtkWidget *w, GdkEventCrossing *e, gpointer data)
{
    (void)w;
    (void)e;
    (void)data;
    app.hover = HIT_NONE;
    app.hover_thumb = -1;
    gtk_widget_queue_draw(app.area);
    return FALSE;
}

static gboolean on_press(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    (void)w;
    (void)data;
    gtk_widget_grab_focus(app.area);
    const int was_hidden = app.ctl < 0.05;
    poke_controls();
    if (e->button != 1) return FALSE;
    int thumb;
    const HitKind h = was_hidden ? HIT_NONE : hit(e->x, e->y, &thumb);
    if (e->type == GDK_2BUTTON_PRESS) {
        if (h == HIT_NONE) toggle_fullscreen();
        return TRUE;
    }
    if (e->type != GDK_BUTTON_PRESS) return TRUE;
    switch (h) {
    case HIT_PREV: go_to(app.current - 1, -1); break;
    case HIT_NEXT: go_to(app.current + 1, +1); break;
    case HIT_PLAY: toggle_play(); break;
    case HIT_STRIP:
        if (thumb >= 0 && thumb != app.current)
            go_to(thumb, (int)copysign(1, strip_wrap_distance(thumb, app.strip_f, count())));
        break;
    default:
        if (app.zoom > 0) {
            app.dragging = 1;
            app.drag_x = e->x;
            app.drag_y = e->y;
            app.drag_pan_x = app.pan_x;
            app.drag_pan_y = app.pan_y;
            set_cursor();
        }
        break;
    }
    return TRUE;
}

static gboolean on_release(GtkWidget *w, GdkEventButton *e, gpointer data)
{
    (void)w;
    (void)data;
    if (e->button == 1 && app.dragging) {
        app.dragging = 0;
        set_cursor();
    }
    return TRUE;
}

static gboolean on_scroll(GtkWidget *w, GdkEventScroll *e, gpointer data)
{
    (void)w;
    (void)data;
    double dy = 0;
    if (e->direction == GDK_SCROLL_UP) dy = -1;
    else if (e->direction == GDK_SCROLL_DOWN) dy = 1;
    else if (e->direction == GDK_SCROLL_SMOOTH) dy = e->delta_y;
    if (dy == 0) return FALSE;
    /* Over the strip, scrolling browses; elsewhere it zooms. */
    if (app.ctl > 0.05 && e->y >= strip_top()) {
        go_to(app.current + (dy > 0 ? 1 : -1), dy > 0 ? 1 : -1);
        return TRUE;
    }
    zoom_step(pow(1.2, -dy), e->x, e->y);
    return TRUE;
}

static int handle_key(guint key, GdkModifierType state)
{
    const int ctrl = (state & GDK_CONTROL_MASK) != 0;
    switch (key) {
    case GDK_KEY_Left: case GDK_KEY_KP_Left: go_to(app.current - 1, -1); return 1;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: go_to(app.current + 1, +1); return 1;
    case GDK_KEY_Home: go_to(0, -1); return 1;
    case GDK_KEY_End: go_to(count() - 1, +1); return 1;
    case GDK_KEY_space: toggle_play(); return 1;
    case GDK_KEY_F11: toggle_fullscreen(); return 1;
    case GDK_KEY_Escape:
        if (app.fullscreen) toggle_fullscreen();
        else gtk_widget_destroy(app.window);
        return 1;
    case GDK_KEY_plus: case GDK_KEY_equal: case GDK_KEY_KP_Add:
        zoom_step(1.25, width() / 2.0, height() / 2.0); return 1;
    case GDK_KEY_minus: case GDK_KEY_KP_Subtract:
        zoom_step(0.8, width() / 2.0, height() / 2.0); return 1;
    case GDK_KEY_0: case GDK_KEY_KP_0: zoom_toggle(); return 1;
    case GDK_KEY_1: if (!ctrl) { zoom_to(1, width() / 2.0, height() / 2.0); return 1; } return 0;
    default: return 0;
    }
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
    (void)w;
    (void)data;
    return handle_key(e->keyval, e->state) ? TRUE : FALSE;
}

static gboolean on_window_state(GtkWidget *w, GdkEventWindowState *e, gpointer data)
{
    (void)w;
    (void)data;
    app.fullscreen = (e->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
    return FALSE;
}

static void on_size(GtkWidget *w, GdkRectangle *r, gpointer data)
{
    (void)w;
    (void)r;
    (void)data;
    clamp_pan(full_find(app.shown));
}

/* ------------------------------------------------------------ debug script */

/* BROOK_PHOTOS_SCRIPT="wait 800; shot a.png; key Right; hide; ..." drives the
 * viewer for headless screenshots. Commands: wait MS, shot PATH, key NAME,
 * hide, show, play, xfade T (freeze the next crossfade at t), zoom Z, quit. */
static char **script;
static int script_pc;

static void snapshot(const char *path)
{
    const int sf = scale_factor();
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width() * sf, height() * sf);
    cairo_surface_set_device_scale(s, sf, sf);
    cairo_t *cr = cairo_create(s);
    draw_all(cr);
    cairo_destroy(cr);
    if (cairo_surface_write_to_png(s, path) != CAIRO_STATUS_SUCCESS) g_printerr("brook-photos: cannot write %s\n", path);
    else g_print("BROOK_PHOTOS_SHOT %s\n", path);
    cairo_surface_destroy(s);
}

static gboolean script_step(gpointer data)
{
    (void)data;
    while (script && script[script_pc]) {
        char *cmd = g_strstrip(script[script_pc++]);
        if (!*cmd) continue;
        char *arg = strchr(cmd, ' ');
        if (arg) *arg++ = 0;
        if (!strcmp(cmd, "wait")) {
            g_timeout_add(arg ? (guint)atoi(arg) : 0, script_step, NULL);
            return G_SOURCE_REMOVE;
        } else if (!strcmp(cmd, "shot") && arg) {
            app.now = app.tick_id ? app.now : now_s();
            snapshot(arg);
        } else if (!strcmp(cmd, "key") && arg) {
            handle_key(gdk_keyval_from_name(arg), 0);
        } else if (!strcmp(cmd, "hide")) {
            app.force_hidden = 1;
            controls_to(0);
        } else if (!strcmp(cmd, "show")) {
            app.force_hidden = 0;
            poke_controls();
        } else if (!strcmp(cmd, "play")) {
            toggle_play();
        } else if (!strcmp(cmd, "xfade") && arg) {
            app.xfade_hold = atof(arg);
        } else if (!strcmp(cmd, "zoom") && arg) {
            zoom_to(atof(arg), width() / 2.0, height() / 2.0);
        } else if (!strcmp(cmd, "quit")) {
            g_print("BROOK_PHOTOS_DRAWS count=%" G_GINT64_FORMAT " mean_us=%" G_GINT64_FORMAT " max_us=%" G_GINT64_FORMAT
                    " thumbs=%u\n", app.draws, app.draws ? app.draw_us / app.draws : 0, app.draw_max_us,
                    g_hash_table_size(app.thumbs));
            gtk_widget_destroy(app.window);
            return G_SOURCE_REMOVE;
        }
    }
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------- main */

static void screen_box(void)
{
    app.screen_w = 2560;
    app.screen_h = 1600;
    GdkDisplay *d = gdk_display_get_default();
    GdkMonitor *m = d ? gdk_display_get_primary_monitor(d) : NULL;
    if (!m && d && gdk_display_get_n_monitors(d) > 0) m = gdk_display_get_monitor(d, 0);
    if (m) {
        GdkRectangle g;
        gdk_monitor_get_geometry(m, &g);
        const int sf = gdk_monitor_get_scale_factor(m);
        if (g.width > 0 && g.height > 0) {
            app.screen_w = g.width * sf;
            app.screen_h = g.height * sf;
        }
    }
}

int main(int argc, char **argv)
{
#ifdef PHOTOS_LOADERS_CACHE
    if (!g_getenv("GDK_PIXBUF_MODULE_FILE") && g_file_test(PHOTOS_LOADERS_CACHE, G_FILE_TEST_EXISTS))
        g_setenv("GDK_PIXBUF_MODULE_FILE", PHOTOS_LOADERS_CACHE, TRUE);
#endif
    g_set_prgname(APP_ID);
    gtk_init(&argc, &argv);
    gdk_set_program_class(APP_ID);

    const char *target = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--sort=date")) app.sort_by_date = 1;
        else if (!strcmp(argv[i], "--sort=name")) app.sort_by_date = 0;
        else if (!strcmp(argv[i], "--help")) {
            g_print("Usage: brook-photos [--sort=name|date] [FILE|FOLDER]\n");
            return 0;
        } else if (!target) target = argv[i];
    }

    app.photos = g_ptr_array_new_with_free_func(photo_free);
    app.thumbs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, thumb_free);
    for (int i = 0; i < FULL_CACHE; ++i) app.full[i].index = -1;
    app.sp = strip_default_params();
    app.hover_thumb = -1;
    app.ctl = 1;
    app.ctl_target = 1;
    app.shown = -1;
    app.xfade_hold = -1;
    load_colors();
    app.font_title = pango_font_description_from_string("Sans Semi-Bold 10.5");
    app.font_meta = pango_font_description_from_string("Sans 9.5");
    app.loader = loader_new(3, on_loaded, NULL);

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_default_size(GTK_WINDOW(app.window), 1180, 760);
    gtk_window_set_icon_name(GTK_WINDOW(app.window), "image-x-generic");
    app.area = gtk_drawing_area_new();
    gtk_widget_set_can_focus(app.area, TRUE);
    gtk_widget_add_events(app.area, GDK_POINTER_MOTION_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK |
                                    GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK | GDK_LEAVE_NOTIFY_MASK |
                                    GDK_KEY_PRESS_MASK);
    gtk_container_add(GTK_CONTAINER(app.window), app.area);
    g_signal_connect(app.area, "draw", G_CALLBACK(on_draw), NULL);
    g_signal_connect(app.area, "motion-notify-event", G_CALLBACK(on_motion), NULL);
    g_signal_connect(app.area, "button-press-event", G_CALLBACK(on_press), NULL);
    g_signal_connect(app.area, "button-release-event", G_CALLBACK(on_release), NULL);
    g_signal_connect(app.area, "scroll-event", G_CALLBACK(on_scroll), NULL);
    g_signal_connect(app.area, "leave-notify-event", G_CALLBACK(on_leave), NULL);
    g_signal_connect(app.area, "size-allocate", G_CALLBACK(on_size), NULL);
    g_signal_connect(app.window, "key-press-event", G_CALLBACK(on_key), NULL);
    g_signal_connect(app.window, "window-state-event", G_CALLBACK(on_window_state), NULL);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    screen_box();
    const int sf = gdk_monitor_get_scale_factor(gdk_display_get_monitor(gdk_display_get_default(), 0)) > 1 ? 2 : 1;
    app.thumb_w = (int)app.sp.tile_w * sf;
    app.thumb_h = (int)app.sp.tile_h * sf;

    char *folder = NULL, *select = NULL;
    if (target) {
        if (g_file_test(target, G_FILE_TEST_IS_DIR)) {
            folder = g_strdup(target);
        } else {
            folder = g_path_get_dirname(target);
            select = g_path_get_basename(target);
        }
    } else {
        folder = g_build_filename(g_get_home_dir(), "Pictures", "Screenshots", NULL);
    }
    char *abs = g_canonicalize_filename(folder, NULL);
    open_folder(abs, select);
    g_free(abs);
    g_free(folder);
    g_free(select);

    gtk_widget_show_all(app.window);
    gtk_widget_grab_focus(app.area);
    poke_controls();

    const char *s = g_getenv("BROOK_PHOTOS_SCRIPT");
    if (s && *s) {
        script = g_strsplit(s, ";", -1);
        g_timeout_add(0, script_step, NULL);
    }
    gtk_main();
    /* Workers may be mid-decode; the process exit reclaims them. */
    _exit(0);
}
