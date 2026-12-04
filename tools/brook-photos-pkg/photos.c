/* Photos: Brook's image viewer.
 *
 * One GtkDrawingArea draws everything with cairo: the image (fit, centred,
 * never upscaled unless zoomed), a top bar, circular prev/next buttons, a
 * play pill and a fisheye film strip that wraps around. Controls fade in on
 * pointer motion and out after 2 s idle. Animations run on the frame clock
 * only while something moves; decoding happens on loader.c's worker pool.
 *
 * Markup (E, the Markup button, or `brook-photos --edit FILE`) draws pen
 * strokes over the shown image; see markup.h for the stroke model and the
 * "markup" section below for save, copy and the exit rules. */
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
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
#include "markup.h"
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
#define SYNC_DEBOUNCE_MS 300 /* folder changes settle (a save is several events) */

/* Markup. Pen colours read on both light and dark screenshots; widths are
 * window px at the moment a stroke starts (stored as image px). */
#define TOOLBAR_H 48.0
#define TOOLBAR_BOTTOM 22.0
#define TOOL_CELL 30.0
#define TOOL_SEP 15.0
#define EDIT_BTN_H 30.0
#define TOAST_S 2.2
#define ESC_ARM_S 3.0
#define UNDO_LIMIT 200
#define PEN_COLORS 5
#define PEN_WIDTHS 3
static const double pen_rgb[PEN_COLORS][3] = {
    {1.00, 0.23, 0.19}, /* red #ff3b30 */
    {1.00, 0.80, 0.00}, /* yellow #ffcc00 */
    {0.20, 0.78, 0.35}, /* green #34c759 */
    {0.04, 0.52, 1.00}, /* blue #0a84ff */
    {1.00, 1.00, 1.00}, /* white */
};
static const double pen_px[PEN_WIDTHS] = {3, 6, 12};

#define FULL_CACHE 4
#define THUMB_CAPACITY 640
#define MAX_STRIP_ITEMS 256

typedef struct Photo {
    char *path;
    char *name;
    gint64 mtime;
    gint64 size;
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

typedef enum { HIT_NONE, HIT_PREV, HIT_NEXT, HIT_PLAY, HIT_STRIP, HIT_TOPBAR, HIT_EDIT, HIT_TOOLBAR, HIT_TOOL } HitKind;

typedef enum { TOOL_COLOR, TOOL_WIDTH, TOOL_UNDO, TOOL_REDO, TOOL_SAVE, TOOL_COPY, TOOL_DONE, TOOL_SEPARATOR } ToolKind;
typedef struct Tool {
    ToolKind kind;
    int arg;
    double x, y, w, h;
    const char *label;
} Tool;
#define MAX_TOOLS 20

typedef struct Colors {
    double accent[3], ink[3], muted[3], backing[3], halo[3];
    double backing_alpha; /* Glass reads through more than Opaque */
} Colors;

typedef struct App {
    GtkWidget *window, *area;
    GPtrArray *photos; /* Photo* */
    char *folder;
    GFileMonitor *monitor; /* the folder: new, removed and changed images */
    guint sync_timer;      /* debounces monitor events */
    int sync_pending;      /* a change arrived during markup: sync when it ends */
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

    /* Markup. Strokes are in image px of the shown image. */
    int markup;
    int markup_pending; /* --edit: enter markup once the image is shown */
    MkHistory hist;
    MkStroke live;
    int drawing;
    int pen_color, pen_width;
    int panning; /* middle/right drag while marking up */
    int esc_armed;
    double esc_armed_until;
    int saving;
    unsigned hist_serial; /* bumps on every committed stroke and markup session */
    char *toast;
    double toast_until;

    Colors c;
    PangoFontDescription *font_title, *font_meta, *font_button;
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
    if (app.markup) visible = 1; /* the markup toolbar never hides */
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
    app.idle_timer = app.markup ? 0 : g_timeout_add(CONTROLS_IDLE_MS, idle_hide, NULL);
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
        /* index -2 is a removed image still fading out (folder_sync). */
        if ((f->index < 0 && f->index != app.shown) || f->gen != app.gen) { slot = f; break; }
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
            if (f->failed && r->index == app.current) app.markup_pending = 0;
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
    return mk_view_compute(width(), height(), f->width, f->height, 0, 0, 0).scale;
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

/* Image px <-> window px for f (shared with markup.c's tests). */
static MkView image_view(const FullImage *f)
{
    return mk_view_compute(width(), height(), f->width, f->height, app.zoom, app.pan_x, app.pan_y);
}

static void image_rect(const FullImage *f, double *x, double *y, double *w, double *h)
{
    const MkView v = image_view(f);
    *w = f->width * v.scale;
    *h = f->height * v.scale;
    *x = v.x;
    *y = v.y;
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
    char *t = g_strdup_printf(app.markup ? "%s — Markup — Photos" : "%s — Photos", photo(app.current)->name);
    gtk_window_set_title(GTK_WINDOW(app.window), t);
    g_free(t);
}

static void enter_markup(void);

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
    if (app.markup_pending && index == app.current) {
        app.markup_pending = 0;
        enter_markup();
    }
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
    /* Marking up pins the image: no browsing until markup ends. */
    if (!n || app.markup) return;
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
    app.playing = !app.playing && count() > 1 && !app.markup;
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

static void folder_watch(const char *folder);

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
            p->size = (gint64)st.st_size;
            g_ptr_array_add(app.photos, p);
        }
        g_dir_close(dir);
    }
    folder_watch(folder);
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

static int text_width(PangoFontDescription *font, const char *text)
{
    PangoLayout *l = gtk_widget_create_pango_layout(app.area, text);
    pango_layout_set_font_description(l, font);
    int w, h;
    pango_layout_get_pixel_size(l, &w, &h);
    g_object_unref(l);
    return w;
}

/* The markup toolbar: a glass pill at the bottom centre. Returns the tool
 * count and the bar rectangle. */
static int toolbar_layout(Tool *t, double *bx, double *by, double *bw, double *bh)
{
    int n = 0;
    double x = 0;
    const double pad = 9, cy = TOOLBAR_H / 2;
#define CELL(K, A, W, L) do { t[n] = (Tool){K, A, x, cy - TOOL_CELL / 2, W, TOOL_CELL, L}; x += (W); ++n; } while (0)
#define SEP() do { x += 3; t[n] = (Tool){TOOL_SEPARATOR, 0, x + TOOL_SEP / 2 - 3, cy - 10, 1, 20, NULL}; x += TOOL_SEP - 3; ++n; } while (0)
    x = pad;
    for (int i = 0; i < PEN_COLORS; ++i) CELL(TOOL_COLOR, i, TOOL_CELL, NULL);
    SEP();
    for (int i = 0; i < PEN_WIDTHS; ++i) CELL(TOOL_WIDTH, i, TOOL_CELL, NULL);
    SEP();
    CELL(TOOL_UNDO, 0, TOOL_CELL + 2, NULL);
    CELL(TOOL_REDO, 0, TOOL_CELL + 2, NULL);
    SEP();
    static const char *labels[] = {"Save", "Copy", "Done"};
    for (int i = 0; i < 3; ++i) {
        if (i) x += 6;
        CELL(TOOL_SAVE + i, 0, 24 + text_width(app.font_button, labels[i]), labels[i]);
    }
#undef CELL
#undef SEP
    *bw = x + pad;
    *bh = TOOLBAR_H;
    *bx = round((width() - *bw) / 2);
    *by = round(height() - TOOLBAR_BOTTOM - *bh);
    for (int i = 0; i < n; ++i) {
        t[i].x += *bx;
        t[i].y += *by;
    }
    return n;
}

/* "Markup" button at the top right of the normal view. */
static void edit_button_rect(double *x, double *y, double *w, double *h)
{
    *h = EDIT_BTN_H;
    *w = 12 + 16 + 7 + text_width(app.font_button, "Markup") + 14;
    *x = width() - 14 - *w;
    *y = (TOPBAR_H - *h) / 2;
}

static int can_markup(void)
{
    const FullImage *f = count() ? full_find(app.current) : NULL;
    return f && !f->pending && !f->failed && f->full && app.shown == app.current;
}

static int in_rect(double x, double y, double rx, double ry, double rw, double rh)
{
    return x >= rx && x <= rx + rw && y >= ry && y <= ry + rh;
}

static HitKind hit(double x, double y, int *thumb)
{
    if (thumb) *thumb = -1;
    if (app.markup) {
        Tool t[MAX_TOOLS];
        double bx, by, bw, bh;
        const int n = toolbar_layout(t, &bx, &by, &bw, &bh);
        for (int i = 0; i < n; ++i)
            if (t[i].kind != TOOL_SEPARATOR && in_rect(x, y, t[i].x, t[i].y - 4, t[i].w, t[i].h + 8)) {
                if (thumb) *thumb = i;
                return HIT_TOOL;
            }
        return in_rect(x, y, bx, by, bw, bh) ? HIT_TOOLBAR : HIT_NONE;
    }
    if (app.ctl < 0.05 || !count()) return HIT_NONE;
    if (can_markup()) {
        double ex, ey, ew, eh;
        edit_button_rect(&ex, &ey, &ew, &eh);
        if (in_rect(x, y, ex, ey, ew, eh)) return HIT_EDIT;
    }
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
    if (app.markup) {
        if (app.panning) name = "grabbing";
        else if (app.hover == HIT_TOOL) name = "pointer";
        else if (app.hover == HIT_TOOLBAR) name = NULL;
        else name = "crosshair";
    } else if (app.ctl_target == 0 && !app.dragging) name = "none";
    else if (app.zoom > 0 && app.hover == HIT_NONE) name = app.dragging ? "grabbing" : "grab";
    else if (app.hover == HIT_PREV || app.hover == HIT_NEXT || app.hover == HIT_PLAY || app.hover == HIT_EDIT ||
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

static void glass_pill(cairo_t *cr, double x, double y, double w, double h, double a, int hover);

static void draw_pill(cairo_t *cr, double a)
{
    PangoLayout *l = counter_layout(cr);
    double x, y, w, h;
    pill_rect(&x, &y, &w, &h, l);
    glass_pill(cr, x, y, w, h, a, app.hover == HIT_PLAY);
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

/* The glass pill body shared by the play pill, the Markup button, the
 * markup toolbar and the toast. */
static void glass_pill(cairo_t *cr, double x, double y, double w, double h, double a, int hover)
{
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
}

static PangoLayout *button_layout(cairo_t *cr, const char *text)
{
    PangoLayout *l = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(l, app.font_button);
    pango_layout_set_text(l, text, -1);
    return l;
}

/* A pen nib pointing down-left, centred on (cx, cy). */
static void draw_pen_glyph(cairo_t *cr, double cx, double cy, double k, const double rgb[3], double a)
{
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, -M_PI / 4);
    rounded_rect(cr, -1.9 * k, -0.62 * k, 3.1 * k, 1.24 * k, 0.25 * k);
    cairo_move_to(cr, -1.9 * k - 0.15 * k, -0.62 * k);
    cairo_line_to(cr, -2.75 * k, 0);
    cairo_line_to(cr, -1.9 * k - 0.15 * k, 0.62 * k);
    cairo_close_path(cr);
    set_rgba(cr, rgb, a);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_edit_button(cairo_t *cr, double x, double y, double w, double h, double a)
{
    const int hover = app.hover == HIT_EDIT;
    glass_pill(cr, x, y, w, h, a, hover);
    draw_pen_glyph(cr, x + 12 + 8, y + h / 2, 3.4, app.c.ink, 0.95 * a);
    PangoLayout *l = button_layout(cr, "Markup");
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);
    draw_text(cr, l, x + 12 + 16 + 7, y + (h - th) / 2.0, app.c.ink, 0.95 * a);
    g_object_unref(l);
}

/* One stroke as a cairo path in image px (the caller sets the transform). */
static void stroke_path(cairo_t *cr, const MkStroke *s)
{
    if (s->n <= 0) return;
    set_rgba(cr, pen_rgb[s->color], 1);
    if (s->n == 1) {
        cairo_arc(cr, s->pts[0].x, s->pts[0].y, s->width / 2, 0, 2 * M_PI);
        cairo_fill(cr);
        return;
    }
    cairo_move_to(cr, s->pts[0].x, s->pts[0].y);
    for (int i = 0; i + 1 < s->n; ++i) {
        MkPoint c1, c2;
        mk_segment_bezier(s->pts, s->n, i, &c1, &c2);
        cairo_curve_to(cr, c1.x, c1.y, c2.x, c2.y, s->pts[i + 1].x, s->pts[i + 1].y);
    }
    cairo_set_line_width(cr, s->width);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
}

/* The visible strokes (and the one being drawn) in image px. */
static void paint_strokes(cairo_t *cr)
{
    for (int i = 0; i < app.hist.top; ++i) stroke_path(cr, &app.hist.strokes[i]);
    if (app.drawing) stroke_path(cr, &app.live);
}

static void draw_strokes(cairo_t *cr, const FullImage *f)
{
    if (!app.hist.top && !app.drawing) return;
    double x, y, w, h;
    image_rect(f, &x, &y, &w, &h);
    const MkView v = image_view(f);
    cairo_save(cr);
    cairo_rectangle(cr, x, y, w, h);
    cairo_clip(cr);
    cairo_translate(cr, v.x, v.y);
    cairo_scale(cr, v.scale, v.scale);
    paint_strokes(cr);
    cairo_restore(cr);
}

/* Curved arrow: counter-clockwise (undo) or mirrored (redo). */
static void draw_history_glyph(cairo_t *cr, double cx, double cy, int redo, double a)
{
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    if (redo) cairo_scale(cr, -1, 1);
    cairo_new_path(cr);
    cairo_arc(cr, 0.5, 1.5, 5.8, M_PI, 2 * M_PI + M_PI / 3);
    cairo_set_line_width(cr, 1.9);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    set_rgba(cr, app.c.ink, a);
    cairo_stroke(cr);
    cairo_move_to(cr, -5.3 - 3.6, 1.5 - 3.0);
    cairo_line_to(cr, -5.3, 1.5 + 0.6);
    cairo_line_to(cr, -5.3 + 3.2, 1.5 - 3.3);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_toolbar(cairo_t *cr)
{
    Tool t[MAX_TOOLS];
    double bx, by, bw, bh;
    const int n = toolbar_layout(t, &bx, &by, &bw, &bh);
    /* A soft shadow lifts the bar off busy screenshots. */
    for (int i = 3; i >= 1; --i) {
        rounded_rect(cr, bx - i, by + 3 - i + 1, bw + 2 * i, bh + 2 * i, bh / 2 + i);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.07);
        cairo_fill(cr);
    }
    glass_pill(cr, bx, by, bw, bh, 1, 0);
    for (int i = 0; i < n; ++i) {
        const Tool *k = &t[i];
        const double cx = k->x + k->w / 2, cy = k->y + k->h / 2;
        const int hover = app.hover == HIT_TOOL && app.hover_thumb == i;
        switch (k->kind) {
        case TOOL_SEPARATOR:
            cairo_rectangle(cr, k->x, k->y, 1, k->h);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.14);
            cairo_fill(cr);
            break;
        case TOOL_COLOR: {
            const int on = k->arg == app.pen_color;
            if (on || hover) {
                cairo_arc(cr, cx, cy, 12.5, 0, 2 * M_PI);
                set_rgba(cr, app.c.ink, on ? 0.95 : 0.35);
                cairo_set_line_width(cr, 2);
                cairo_stroke(cr);
            }
            cairo_arc(cr, cx, cy, 9, 0, 2 * M_PI);
            set_rgba(cr, pen_rgb[k->arg], 1);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.30);
            cairo_set_line_width(cr, 1);
            cairo_stroke(cr);
            break;
        }
        case TOOL_WIDTH: {
            const int on = k->arg == app.pen_width;
            if (on || hover) {
                cairo_arc(cr, cx, cy, 13, 0, 2 * M_PI);
                cairo_set_source_rgba(cr, 1, 1, 1, on ? 0.16 : 0.08);
                cairo_fill(cr);
            }
            cairo_arc(cr, cx, cy, pen_px[k->arg] / 2 + 0.8, 0, 2 * M_PI);
            set_rgba(cr, pen_rgb[app.pen_color], 1);
            cairo_fill(cr);
            break;
        }
        case TOOL_UNDO:
        case TOOL_REDO: {
            const int redo = k->kind == TOOL_REDO;
            const int enabled = redo ? mk_can_redo(&app.hist) : mk_can_undo(&app.hist);
            if (hover && enabled) {
                cairo_arc(cr, cx, cy, 14, 0, 2 * M_PI);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.10);
                cairo_fill(cr);
            }
            draw_history_glyph(cr, cx, cy, redo, enabled ? 0.95 : 0.32);
            break;
        }
        case TOOL_SAVE:
        case TOOL_COPY:
        case TOOL_DONE: {
            const int done = k->kind == TOOL_DONE;
            const int enabled = k->kind != TOOL_SAVE || (!app.saving && app.hist.top > 0);
            rounded_rect(cr, k->x, k->y, k->w, k->h, k->h / 2);
            if (done) set_rgba(cr, app.c.accent, hover ? 1 : 0.88);
            else cairo_set_source_rgba(cr, 1, 1, 1, enabled ? (hover ? 0.18 : 0.09) : 0.05);
            cairo_fill(cr);
            PangoLayout *l = button_layout(cr, k->label);
            int tw, th;
            pango_layout_get_pixel_size(l, &tw, &th);
            draw_text(cr, l, k->x + (k->w - tw) / 2.0, k->y + (k->h - th) / 2.0, app.c.ink, enabled ? 0.96 : 0.4);
            g_object_unref(l);
            break;
        }
        }
    }
}

static void draw_toast(cairo_t *cr)
{
    if (!app.toast) return;
    const double left = app.toast_until - app.now;
    if (left <= 0) return;
    const double a = fmin(1, left / CONTROLS_FADE);
    PangoLayout *l = button_layout(cr, app.toast);
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_MIDDLE);
    pango_layout_set_width(l, (int)fmax(80, width() - 80) * PANGO_SCALE);
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);
    const double h = 32, w = tw + 32;
    const double x = round((width() - w) / 2), y = TOPBAR_H + 6;
    glass_pill(cr, x, y, w, h, a, 0);
    draw_text(cr, l, x + 16, y + (h - th) / 2.0, app.c.ink, 0.96 * a);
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
        snprintf(meta, sizeof meta, "%s%d × %d   ·   %d%%", app.markup ? "Markup   ·   " : "", f->width, f->height, pct);
    } else if (f && f->failed) {
        snprintf(meta, sizeof meta, "Can't open this image");
    }
    PangoLayout *m = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(m, app.font_meta);
    pango_layout_set_text(m, meta, -1);
    int mw, mh;
    pango_layout_get_pixel_size(m, &mw, &mh);
    double right = w - 20; /* right edge of the meta text */
    if (!app.markup && can_markup()) {
        double ex, ey, ew, eh;
        edit_button_rect(&ex, &ey, &ew, &eh);
        draw_edit_button(cr, ex, ey, ew, eh, a);
        right = ex - 16;
    }

    PangoLayout *t = pango_cairo_create_layout(cr);
    pango_layout_set_font_description(t, app.font_title);
    pango_layout_set_text(t, photo(app.current)->name, -1);
    pango_layout_set_ellipsize(t, PANGO_ELLIPSIZE_MIDDLE);
    pango_layout_set_width(t, (int)fmax(40, right - 2 * 20 - mw) * PANGO_SCALE);
    int tw, th;
    pango_layout_get_pixel_size(t, &tw, &th);
    draw_text(cr, t, 20, (TOPBAR_H - th) / 2.0, app.c.ink, a);
    /* Ink at reduced alpha: mutedText is tuned for the chrome fill and
     * disappears over bright photographs. */
    draw_text(cr, m, right - mw, (TOPBAR_H - mh) / 2.0, app.c.ink, 0.74 * a);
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
        if (app.markup) draw_strokes(cr, f);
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
    if (app.markup) {
        draw_topbar(cr, 1);
        draw_toolbar(cr);
        draw_toast(cr);
        return;
    }
    const double a = app.ctl;
    if (a > 0.001) draw_topbar(cr, a);
    draw_toast(cr);
    if (a <= 0.001) return;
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
    if (app.toast && app.now < app.toast_until) busy = 1;
    gtk_widget_queue_draw(app.area);
    if (!busy) {
        app.tick_id = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* ----------------------------------------------------------------- markup */

/* Markup pins the shown image: browsing and the slideshow are off until it
 * ends, and leaving markup discards the strokes (after a second Esc/Done
 * when they are unsaved). Save writes "<stem> (edited).png" beside the
 * original, overwriting an earlier edit of the same image. */

static void show_toast(const char *text)
{
    g_free(app.toast);
    app.toast = g_strdup(text);
    app.toast_until = now_s() + TOAST_S;
    animate();
}

static void set_event_compression(int on)
{
    /* Every pointer sample while drawing, not one per frame. */
    GdkWindow *w = gtk_widget_get_window(app.area);
    if (w) gdk_window_set_event_compression(w, on ? TRUE : FALSE);
}

static void enter_markup(void)
{
    if (app.markup) return;
    if (!can_markup()) {
        if (count()) show_toast("This image isn't ready yet");
        return;
    }
    app.playing = 0;
    restart_slideshow();
    mk_history_clear(&app.hist);
    ++app.hist_serial;
    app.markup = 1;
    app.drawing = app.panning = app.dragging = 0;
    app.esc_armed = 0;
    app.force_hidden = 0;
    if (app.idle_timer) g_source_remove(app.idle_timer);
    app.idle_timer = 0;
    controls_to(1);
    app.hover = HIT_NONE;
    app.hover_thumb = -1;
    set_event_compression(0);
    update_title();
    set_cursor();
    gtk_widget_queue_draw(app.area);
}

static gboolean sync_due(gpointer data);

static void leave_markup(void)
{
    if (!app.markup) return;
    mk_stroke_free(&app.live);
    mk_history_clear(&app.hist);
    ++app.hist_serial;
    app.drawing = app.panning = 0;
    app.esc_armed = 0;
    app.markup = 0;
    app.hover = HIT_NONE;
    set_event_compression(1);
    if (app.sync_pending && !app.sync_timer) app.sync_timer = g_timeout_add(0, sync_due, NULL);
    update_title();
    poke_controls();
    set_cursor();
    gtk_widget_queue_draw(app.area);
}

/* Esc and Done. Unsaved strokes need a second press within ESC_ARM_S. */
static void request_leave_markup(void)
{
    if (app.drawing) { /* Esc mid-stroke cancels just that stroke */
        mk_stroke_free(&app.live);
        app.drawing = 0;
        gtk_widget_queue_draw(app.area);
        return;
    }
    if (mk_dirty(&app.hist) && !(app.esc_armed && now_s() < app.esc_armed_until)) {
        app.esc_armed = 1;
        app.esc_armed_until = now_s() + ESC_ARM_S;
        show_toast("Unsaved marks: press again to discard them");
        return;
    }
    if (app.esc_armed) app.toast_until = 0;
    leave_markup();
}

static void pen_begin(double x, double y)
{
    FullImage *f = full_find(app.shown);
    if (!app.markup || !f || !f->full) return;
    const MkView v = image_view(f);
    mk_stroke_free(&app.live);
    mk_stroke_init(&app.live, app.pen_color, pen_px[app.pen_width] / v.scale);
    mk_stroke_add(&app.live, mk_to_image(&v, x, y));
    app.drawing = 1;
    app.esc_armed = 0;
    gtk_widget_queue_draw(app.area);
}

static void pen_move(double x, double y)
{
    FullImage *f = full_find(app.shown);
    if (!app.drawing || !f) return;
    const MkView v = image_view(f);
    if (mk_stroke_add(&app.live, mk_to_image(&v, x, y)) > 0) gtk_widget_queue_draw(app.area);
}

static void pen_end(void)
{
    if (!app.drawing) return;
    app.drawing = 0;
    if (app.live.n > 0 && mk_history_push(&app.hist, &app.live) == 0) ++app.hist_serial;
    mk_stroke_free(&app.live);
    gtk_widget_queue_draw(app.area);
}

static void markup_undo(void)
{
    if (app.markup && !app.drawing && mk_undo(&app.hist)) gtk_widget_queue_draw(app.area);
}

static void markup_redo(void)
{
    if (app.markup && !app.drawing && mk_redo(&app.hist)) gtk_widget_queue_draw(app.area);
}

/* The shown image at full decoded size with the visible strokes on top. */
static cairo_surface_t *flatten(const FullImage *f)
{
    cairo_surface_t *src = f->full;
    const int w = cairo_image_surface_get_width(src), h = cairo_image_surface_get_height(src);
    cairo_surface_t *out = cairo_image_surface_create(cairo_image_surface_get_format(src), w, h);
    if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(out);
        return NULL;
    }
    cairo_t *cr = cairo_create(out);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    /* Strokes are in oriented-image px; the decode is that size unless it
     * had to be scaled down (FULL_MAX_SIDE). */
    cairo_scale(cr, (double)w / f->width, (double)h / f->height);
    paint_strokes(cr);
    cairo_destroy(cr);
    return out;
}

static cairo_status_t png_to_fd(void *closure, const unsigned char *data, unsigned int length)
{
    const int fd = *(int *)closure;
    while (length > 0) {
        const ssize_t n = write(fd, data, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return CAIRO_STATUS_WRITE_ERROR;
        data += n;
        length -= (unsigned)n;
    }
    return CAIRO_STATUS_SUCCESS;
}

/* Encodes s into the fresh temp file made from `tmpl` (g_mkstemp syntax).
 * Returns the temp path, or NULL with *err set. Thread-safe. */
static char *write_png_temp(cairo_surface_t *s, const char *tmpl, char **err)
{
    char *tmp = g_strdup(tmpl);
    int fd = g_mkstemp_full(tmp, O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) {
        *err = g_strdup(g_strerror(errno));
        g_free(tmp);
        return NULL;
    }
    cairo_status_t st = cairo_surface_write_to_png_stream(s, png_to_fd, &fd);
    if (st == CAIRO_STATUS_SUCCESS && fsync(fd) != 0) st = CAIRO_STATUS_WRITE_ERROR;
    if (close(fd) != 0 && st == CAIRO_STATUS_SUCCESS) st = CAIRO_STATUS_WRITE_ERROR;
    if (st != CAIRO_STATUS_SUCCESS) {
        *err = g_strdup(st == CAIRO_STATUS_WRITE_ERROR ? g_strerror(errno) : cairo_status_to_string(st));
        g_unlink(tmp);
        g_free(tmp);
        return NULL;
    }
    return tmp;
}

/* Adds a file just written into the open folder (or refreshes it when it
 * was overwritten), keeping the current image and the caches in step. */
static void folder_add(const char *path)
{
    char *dir = g_path_get_dirname(path);
    const int here = app.folder && !strcmp(dir, app.folder);
    g_free(dir);
    struct stat st;
    if (!here || stat(path, &st)) return;
    for (int i = 0; i < count(); ++i) {
        if (strcmp(photo(i)->path, path)) continue;
        photo(i)->mtime = (gint64)st.st_mtime;
        photo(i)->size = (gint64)st.st_size;
        g_hash_table_remove(app.thumbs, GINT_TO_POINTER(i));
        FullImage *f = full_find(i);
        if (f && !f->pending && i != app.shown && i != app.current) full_clear(f);
        gtk_widget_queue_draw(app.area);
        return;
    }
    const int n_old = count();
    Photo **old = g_new(Photo *, n_old + 1);
    memcpy(old, app.photos->pdata, (size_t)n_old * sizeof *old);
    Photo *p = g_new0(Photo, 1);
    p->path = g_strdup(path);
    p->name = g_path_get_basename(path);
    p->mtime = (gint64)st.st_mtime;
    p->size = (gint64)st.st_size;
    g_ptr_array_add(app.photos, p);
    g_ptr_array_sort(app.photos, photo_cmp);
    GHashTable *where = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (int i = 0; i < count(); ++i) g_hash_table_insert(where, photo(i), GINT_TO_POINTER(i));
#define REMAP(i) GPOINTER_TO_INT(g_hash_table_lookup(where, old[(i)]))
    /* A new generation drops in-flight decodes that carry old indices. */
    const unsigned old_gen = app.gen++;
    for (int i = 0; i < FULL_CACHE; ++i) {
        FullImage *f = &app.full[i];
        if (f->index < 0) continue;
        if (f->gen != old_gen || f->pending || f->index >= n_old) {
            full_clear(f);
            continue;
        }
        f->index = REMAP(f->index);
        f->gen = app.gen;
    }
    GHashTable *thumbs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, thumb_free);
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, app.thumbs);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        g_hash_table_iter_steal(&it);
        const int k = GPOINTER_TO_INT(key);
        Thumb *t = value;
        if (t->state == THUMB_PENDING || k >= n_old) thumb_free(t);
        else g_hash_table_insert(thumbs, GINT_TO_POINTER(REMAP(k)), t);
    }
    g_hash_table_destroy(app.thumbs);
    app.thumbs = thumbs;
    const int old_current = app.current;
    app.current = REMAP(app.current);
    if (app.shown >= 0 && app.shown < n_old) app.shown = REMAP(app.shown);
#undef REMAP
    const double delta = app.current - old_current;
    app.strip_f += delta;
    app.strip_target += delta;
    app.strip_tween.from += delta;
    app.strip_tween.to += delta;
    app.hover_thumb = -1;
    g_hash_table_destroy(where);
    g_free(old);
    request_around();
    gtk_widget_queue_draw(app.area);
}

/* Reconciles the list with the folder on disk (from the monitor, debounced):
 * new images join in sort order, removed ones leave and changed ones decode
 * again, with the caches remapped as folder_add does. The current image stays
 * current; if it was removed, the next image (else the previous one) takes
 * its place, cross-fading from the removed one. Marking up pins the image, so
 * a change that arrives then waits until markup ends. */
static void folder_sync(void)
{
    if (!app.folder) return;
    if (app.markup) { app.sync_pending = 1; return; }
    app.sync_pending = 0;
    const int n_old = count();
    GHashTable *by_name = g_hash_table_new(g_str_hash, g_str_equal); /* name -> old Photo* */
    for (int i = 0; i < n_old; ++i) g_hash_table_insert(by_name, photo(i)->name, photo(i));
    GPtrArray *next = g_ptr_array_new();
    GHashTable *stale = g_hash_table_new(g_direct_hash, g_direct_equal); /* old Photo* with new content */
    int added = 0;
    GDir *dir = g_dir_open(app.folder, 0, NULL);
    if (dir) {
        const char *name;
        while ((name = g_dir_read_name(dir))) {
            if (!photos_is_image_name(name)) continue;
            char *path = g_build_filename(app.folder, name, NULL);
            struct stat st;
            if (stat(path, &st) || !S_ISREG(st.st_mode)) { g_free(path); continue; }
            Photo *p = g_hash_table_lookup(by_name, name);
            if (p) {
                g_hash_table_remove(by_name, name);
                g_free(path);
                if (p->mtime != (gint64)st.st_mtime || p->size != (gint64)st.st_size) {
                    p->mtime = (gint64)st.st_mtime;
                    p->size = (gint64)st.st_size;
                    g_hash_table_add(stale, p);
                }
            } else {
                p = g_new0(Photo, 1);
                p->path = path;
                p->name = g_strdup(name);
                p->mtime = (gint64)st.st_mtime;
                p->size = (gint64)st.st_size;
                ++added;
            }
            g_ptr_array_add(next, p);
        }
        g_dir_close(dir);
    }
    /* What is left in by_name was removed. */
    const int removed = (int)g_hash_table_size(by_name);
    if (!added && !removed && !g_hash_table_size(stale)) {
        g_ptr_array_free(next, TRUE);
        g_hash_table_destroy(by_name);
        g_hash_table_destroy(stale);
        return;
    }
    Photo **old = g_new(Photo *, n_old + 1);
    memcpy(old, app.photos->pdata, (size_t)n_old * sizeof *old);
    /* Swap the list without freeing the photos that stay. */
    g_ptr_array_set_free_func(app.photos, NULL);
    g_ptr_array_set_size(app.photos, 0);
    g_ptr_array_set_free_func(app.photos, photo_free);
    for (guint i = 0; i < next->len; ++i) g_ptr_array_add(app.photos, g_ptr_array_index(next, i));
    g_ptr_array_free(next, TRUE);
    g_ptr_array_sort(app.photos, photo_cmp);
    GHashTable *where = g_hash_table_new(g_direct_hash, g_direct_equal);
    for (int i = 0; i < count(); ++i) g_hash_table_insert(where, photo(i), GINT_TO_POINTER(i + 1));
    /* New index of old index i, or -1 when it was removed. */
#define REMAP(i) (GPOINTER_TO_INT(g_hash_table_lookup(where, old[(i)])) - 1)
#define FRESH(i) (REMAP(i) >= 0 && !g_hash_table_contains(stale, old[(i)]))
    const int old_current = app.current, old_shown = app.shown;
    int current = n_old && old_current < n_old ? REMAP(old_current) : -1;
    for (int i = old_current + 1; current < 0 && i < n_old; ++i) current = REMAP(i);
    for (int i = old_current - 1; current < 0 && i >= 0 && i < n_old; --i) current = REMAP(i);
    if (current < 0) current = 0;
    /* A new generation drops in-flight decodes that carry old indices. */
    const unsigned old_gen = app.gen++;
    int fade = 0;
    for (int i = 0; i < FULL_CACHE; ++i) {
        FullImage *f = &app.full[i];
        if (f->index < 0) continue;
        if (f->gen != old_gen || f->pending || f->index >= n_old) { full_clear(f); continue; }
        if (FRESH(f->index)) { f->index = REMAP(f->index); f->gen = app.gen; continue; }
        if (f->index == old_shown && f->full && !fade) {
            /* The image on screen went away or changed: keep it under an
             * index no photo has, so begin_show cross-fades from it. */
            f->index = -2;
            f->gen = app.gen;
            fade = 1;
            continue;
        }
        full_clear(f);
    }
    GHashTable *thumbs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, thumb_free);
    GHashTableIter it;
    gpointer key, value;
    g_hash_table_iter_init(&it, app.thumbs);
    while (g_hash_table_iter_next(&it, &key, &value)) {
        g_hash_table_iter_steal(&it);
        const int k = GPOINTER_TO_INT(key);
        Thumb *t = value;
        if (t->state == THUMB_PENDING || k < 0 || k >= n_old || !FRESH(k)) thumb_free(t);
        else g_hash_table_insert(thumbs, GINT_TO_POINTER(REMAP(k)), t);
    }
    g_hash_table_destroy(app.thumbs);
    app.thumbs = thumbs;
    app.current = count() ? current : 0;
    if (old_shown >= 0 && old_shown < n_old && FRESH(old_shown)) app.shown = REMAP(old_shown);
    else app.shown = fade ? -2 : -1;
#undef FRESH
#undef REMAP
    /* Keep the strip where it was: only the indices moved. */
    const double delta = app.current - old_current;
    app.strip_f += delta;
    app.strip_target += delta;
    app.strip_tween.from += delta;
    app.strip_tween.to += delta;
    if (!count()) {
        app.strip_f = app.strip_target = 0;
        app.strip_moving = 0;
    }
    app.hover_thumb = -1;
    /* The removed photos (left in by_name) are no longer referenced. */
    g_hash_table_iter_init(&it, by_name);
    while (g_hash_table_iter_next(&it, &key, &value)) photo_free(value);
    g_hash_table_destroy(by_name);
    g_hash_table_destroy(stale);
    g_hash_table_destroy(where);
    g_free(old);
    g_print("BROOK_PHOTOS_SYNC added=%d removed=%d count=%d current=%s\n", added, removed, count(),
            count() ? photo(app.current)->name : "");
    update_title();
    request_around();
    /* The new current image may already be decoded (a prefetched neighbour). */
    const FullImage *ready = count() ? full_find(app.current) : NULL;
    if (ready && !ready->pending && app.shown != app.current) begin_show(app.current);
    animate();
}

static gboolean sync_due(gpointer data)
{
    (void)data;
    app.sync_timer = 0;
    folder_sync();
    return G_SOURCE_REMOVE;
}

static int image_event(GFile *file)
{
    if (!file) return 0;
    char *name = g_file_get_basename(file);
    const int image = name && photos_is_image_name(name);
    g_free(name);
    return image;
}

static void on_folder_changed(GFileMonitor *monitor, GFile *file, GFile *other, GFileMonitorEvent event, gpointer data)
{
    (void)monitor;
    (void)data;
    if (event == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED || event == G_FILE_MONITOR_EVENT_PRE_UNMOUNT) return;
    /* Images only; a rename counts when either name is one (atomic saves). */
    if (!image_event(file) && !image_event(other)) return;
    if (app.sync_timer) g_source_remove(app.sync_timer);
    app.sync_timer = g_timeout_add(SYNC_DEBOUNCE_MS, sync_due, NULL);
}

/* Watches the open folder. GLib uses inotify on Linux and on Brook, and
 * falls back to polling only where inotify cannot start; the line printed
 * here says which one is in use. */
static void folder_watch(const char *folder)
{
    if (app.sync_timer) g_source_remove(app.sync_timer);
    app.sync_timer = 0;
    app.sync_pending = 0;
    if (app.monitor) {
        g_signal_handlers_disconnect_by_func(app.monitor, on_folder_changed, NULL);
        g_file_monitor_cancel(app.monitor);
        g_clear_object(&app.monitor);
    }
    GFile *dir = g_file_new_for_path(folder);
    GError *error = NULL;
    app.monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);
    g_object_unref(dir);
    if (!app.monitor) {
        g_printerr("brook-photos: cannot watch %s: %s\n", folder, error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }
    g_signal_connect(app.monitor, "changed", G_CALLBACK(on_folder_changed), NULL);
    g_printerr("brook-photos: watching %s (%s)\n", folder, G_OBJECT_TYPE_NAME(app.monitor));
}

typedef struct SaveJob {
    cairo_surface_t *surface;
    char *dest, *error;
    int top;
    unsigned serial;
    int ok;
} SaveJob;

static void save_job_free(gpointer p)
{
    SaveJob *j = p;
    cairo_surface_destroy(j->surface);
    g_free(j->dest);
    g_free(j->error);
    g_free(j);
}

static void save_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    (void)src;
    (void)cancel;
    SaveJob *j = data;
    char *dir = g_path_get_dirname(j->dest), *base = g_path_get_basename(j->dest);
    char *tmpl = g_strdup_printf("%s/.%s.XXXXXX", dir, base);
    char *tmp = write_png_temp(j->surface, tmpl, &j->error);
    if (tmp) {
        if (g_rename(tmp, j->dest) == 0) {
            j->ok = 1;
        } else {
            j->error = g_strdup(g_strerror(errno));
            g_unlink(tmp);
        }
    }
    g_free(tmp);
    g_free(tmpl);
    g_free(dir);
    g_free(base);
    g_task_return_boolean(task, TRUE);
}

static void save_done(GObject *src, GAsyncResult *res, gpointer user)
{
    (void)src;
    (void)user;
    SaveJob *j = g_task_get_task_data(G_TASK(res));
    app.saving = 0;
    char *base = g_path_get_basename(j->dest);
    char *msg;
    if (j->ok) {
        /* Clean only if the strokes are still the ones that were saved. */
        if (app.markup && j->serial == app.hist_serial) app.hist.saved_top = j->top;
        folder_add(j->dest);
        msg = g_strdup_printf("Saved as %s", base);
        g_print("BROOK_PHOTOS_SAVED %s\n", j->dest);
    } else {
        msg = g_strdup_printf("Couldn't save %s: %s", base, j->error ? j->error : "error");
        g_printerr("brook-photos: saving %s: %s\n", j->dest, j->error ? j->error : "error");
    }
    show_toast(msg);
    g_free(msg);
    g_free(base);
    gtk_widget_queue_draw(app.area);
}

static void markup_save(void)
{
    if (!app.markup || app.saving || app.drawing) return;
    if (!app.hist.top) {
        show_toast("Nothing to save yet");
        return;
    }
    FullImage *f = full_find(app.shown);
    if (!f || !f->full) return;
    cairo_surface_t *flat = flatten(f);
    if (!flat) {
        show_toast("Not enough memory to save this image");
        return;
    }
    SaveJob *j = g_new0(SaveJob, 1);
    j->surface = flat;
    j->dest = mk_edited_path(photo(app.shown)->path);
    j->top = app.hist.top;
    j->serial = app.hist_serial;
    app.saving = 1;
    gtk_widget_queue_draw(app.area);
    GTask *t = g_task_new(NULL, NULL, save_done, NULL);
    g_task_set_task_data(t, j, save_job_free);
    g_task_run_in_thread(t, save_thread);
    g_object_unref(t);
}

/* Clipboard: brook-clip hands a PNG to waylandd, which then owns the
 * selection (it outlives Photos). Without it, or if it fails, GTK's own
 * clipboard takes the pixbuf and asks the manager to store it. */
typedef struct CopyJob {
    cairo_surface_t *surface; /* the copied pixels, for the fallback */
    char *path;               /* PNG handed to brook-clip */
    int temp;                 /* path is ours to delete */
    char *clip;               /* brook-clip binary */
    char *error;
} CopyJob;

static void copy_job_free(CopyJob *j)
{
    if (j->temp && j->path) g_unlink(j->path);
    cairo_surface_destroy(j->surface);
    g_free(j->path);
    g_free(j->clip);
    g_free(j->error);
    g_free(j);
}

static void copy_fallback(CopyJob *j)
{
    /* GTK's Wayland clipboard dereferences the seat: none, no clipboard. */
    GdkDisplay *d = gtk_widget_get_display(app.area);
    if (!d || !gdk_display_get_default_seat(d)) {
        g_printerr("brook-photos: no seat, so no clipboard\n");
        show_toast("Couldn't copy: no clipboard is available");
        return;
    }
    GdkPixbuf *pb = gdk_pixbuf_get_from_surface(j->surface, 0, 0, cairo_image_surface_get_width(j->surface),
                                                cairo_image_surface_get_height(j->surface));
    if (!pb) {
        show_toast("Couldn't copy the image");
        return;
    }
    GtkClipboard *cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_image(cb, pb);
    gtk_clipboard_store(cb);
    g_object_unref(pb);
    g_print("BROOK_PHOTOS_COPIED gtk\n");
    show_toast("Copied");
}

static void clip_exited(GPid pid, gint status, gpointer data)
{
    CopyJob *j = data;
    g_spawn_close_pid(pid);
    GError *e = NULL;
    if (g_spawn_check_wait_status(status, &e)) {
        g_print("BROOK_PHOTOS_COPIED brook-clip %s\n", j->path);
        show_toast("Copied");
    } else {
        g_printerr("brook-photos: brook-clip: %s\n", e->message);
        g_clear_error(&e);
        copy_fallback(j);
    }
    copy_job_free(j);
}

static void copy_spawn(CopyJob *j)
{
    char *argv[] = {j->clip, "--type", "image/png", "--file", j->path, NULL};
    GPid pid;
    GError *e = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, &pid, &e)) {
        g_printerr("brook-photos: %s: %s\n", j->clip, e->message);
        g_clear_error(&e);
        copy_fallback(j);
        copy_job_free(j);
        return;
    }
    g_child_watch_add(pid, clip_exited, j);
}

static void encode_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    (void)src;
    (void)cancel;
    CopyJob *j = data;
    const char *rt = g_get_user_runtime_dir();
    if (!rt || !g_file_test(rt, G_FILE_TEST_IS_DIR)) rt = g_get_tmp_dir();
    char *tmpl = g_build_filename(rt, "brook-photos-copy-XXXXXX.png", NULL);
    j->path = write_png_temp(j->surface, tmpl, &j->error);
    g_free(tmpl);
    g_task_return_boolean(task, TRUE);
}

static void encode_done(GObject *src, GAsyncResult *res, gpointer user)
{
    (void)src;
    (void)res;
    CopyJob *j = user;
    if (j->path) {
        copy_spawn(j);
    } else {
        g_printerr("brook-photos: encoding a PNG for the clipboard: %s\n", j->error ? j->error : "error");
        copy_fallback(j);
        copy_job_free(j);
    }
}

static char *find_brook_clip(void)
{
    char *p = g_find_program_in_path("brook-clip");
    if (!p && g_file_test("/nix/profile/bin/brook-clip", G_FILE_TEST_IS_EXECUTABLE))
        p = g_strdup("/nix/profile/bin/brook-clip");
    return p;
}

/* Ctrl+C / Copy: the image as shown, flattened with any strokes. */
static void copy_image(void)
{
    FullImage *f = count() ? full_find(app.shown) : NULL;
    if (app.drawing) return;
    if (!f || !f->full || app.shown != app.current) {
        if (count()) show_toast("This image isn't ready yet");
        return;
    }
    const int marked = app.markup && app.hist.top > 0;
    CopyJob *j = g_new0(CopyJob, 1);
    j->surface = marked ? flatten(f) : cairo_surface_reference(f->full);
    if (!j->surface) {
        g_free(j);
        show_toast("Not enough memory to copy this image");
        return;
    }
    j->clip = find_brook_clip();
    if (!j->clip) {
        copy_fallback(j);
        copy_job_free(j);
        return;
    }
    const char *path = photo(app.shown)->path;
    const char *dot = strrchr(path, '.');
    if (!marked && dot && !g_ascii_strcasecmp(dot, ".png")) {
        j->path = g_strdup(path); /* an untouched PNG goes as is */
        copy_spawn(j);
        return;
    }
    j->temp = 1;
    GTask *t = g_task_new(NULL, NULL, encode_done, j);
    g_task_set_task_data(t, j, NULL);
    g_task_run_in_thread(t, encode_thread);
    g_object_unref(t);
}

static void tool_activate(const Tool *t)
{
    switch (t->kind) {
    case TOOL_COLOR: app.pen_color = t->arg; break;
    case TOOL_WIDTH: app.pen_width = t->arg; break;
    case TOOL_UNDO: markup_undo(); break;
    case TOOL_REDO: markup_redo(); break;
    case TOOL_SAVE: markup_save(); break;
    case TOOL_COPY: copy_image(); break;
    case TOOL_DONE: request_leave_markup(); break;
    case TOOL_SEPARATOR: break;
    }
    gtk_widget_queue_draw(app.area);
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
    if (app.markup && app.drawing) {
        pen_move(e->x, e->y);
        return TRUE;
    }
    if (app.dragging || app.panning) {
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
    if (app.markup) {
        if (e->type != GDK_BUTTON_PRESS) return TRUE; /* no double-click fullscreen while drawing */
        int ti;
        const HitKind h = hit(e->x, e->y, &ti);
        if (e->button == 1 && h == HIT_TOOL) {
            Tool t[MAX_TOOLS];
            double bx, by, bw, bh;
            toolbar_layout(t, &bx, &by, &bw, &bh);
            tool_activate(&t[ti]);
        } else if (e->button == 1 && h == HIT_NONE) {
            pen_begin(e->x, e->y);
        } else if ((e->button == 2 || e->button == 3) && app.zoom > 0 && !app.drawing) {
            app.panning = 1;
            app.drag_x = e->x;
            app.drag_y = e->y;
            app.drag_pan_x = app.pan_x;
            app.drag_pan_y = app.pan_y;
            set_cursor();
        }
        return TRUE;
    }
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
    case HIT_EDIT: enter_markup(); break;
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
    if (e->button == 1 && app.drawing) pen_end();
    if (e->button == 1 && app.dragging) {
        app.dragging = 0;
        set_cursor();
    }
    if ((e->button == 2 || e->button == 3) && app.panning) {
        app.panning = 0;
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
    if (!app.markup && app.ctl > 0.05 && e->y >= strip_top()) {
        go_to(app.current + (dy > 0 ? 1 : -1), dy > 0 ? 1 : -1);
        return TRUE;
    }
    zoom_step(pow(1.2, -dy), e->x, e->y);
    return TRUE;
}

static int handle_key(guint key, GdkModifierType state)
{
    const int ctrl = (state & GDK_CONTROL_MASK) != 0, shift = (state & GDK_SHIFT_MASK) != 0;
    if (ctrl) {
        switch (gdk_keyval_to_lower(key)) {
        case GDK_KEY_z: if (shift) markup_redo(); else markup_undo(); return 1;
        case GDK_KEY_y: markup_redo(); return 1;
        case GDK_KEY_s: markup_save(); return 1;
        case GDK_KEY_c: copy_image(); return 1;
        default: break;
        }
    }
    if (app.markup && key == GDK_KEY_Escape) {
        request_leave_markup();
        return 1;
    }
    switch (key) {
    case GDK_KEY_e: case GDK_KEY_E: if (ctrl || app.markup) return 0; enter_markup(); return 1;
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
 * hide, show, play, xfade T (freeze the next crossfade at t), zoom Z, quit.
 * Markup: markup, color N, width N, stroke X,Y X,Y ... (window px), hover
 * X,Y, pan X,Y, zoomat Z X,Y; "key ctrl+shift+z" style chords for the rest. */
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
            /* "key Right", "key ctrl+shift+z" */
            GdkModifierType mods = 0;
            char *k = arg, *plus;
            while ((plus = strchr(k, '+')) && plus[1]) {
                *plus = 0;
                if (!g_ascii_strcasecmp(k, "ctrl")) mods |= GDK_CONTROL_MASK;
                else if (!g_ascii_strcasecmp(k, "shift")) mods |= GDK_SHIFT_MASK;
                k = plus + 1;
            }
            handle_key(gdk_keyval_from_name(k), mods);
        } else if (!strcmp(cmd, "markup")) {
            enter_markup();
        } else if (!strcmp(cmd, "color") && arg) {
            app.pen_color = CLAMP(atoi(arg), 0, PEN_COLORS - 1);
        } else if (!strcmp(cmd, "width") && arg) {
            app.pen_width = CLAMP(atoi(arg), 0, PEN_WIDTHS - 1);
        } else if (!strcmp(cmd, "stroke") && arg) {
            /* "stroke x,y x,y ..." in window px, drawn as if by the pointer */
            char **pts = g_strsplit(arg, " ", -1);
            for (int i = 0; pts[i]; ++i) {
                double x, y;
                if (sscanf(pts[i], "%lf,%lf", &x, &y) != 2) continue;
                if (!app.drawing) pen_begin(x, y);
                else pen_move(x, y);
            }
            pen_end();
            g_strfreev(pts);
        } else if (!strcmp(cmd, "hover") && arg) {
            double x, y;
            if (sscanf(arg, "%lf,%lf", &x, &y) == 2) update_hover(x, y);
        } else if (!strcmp(cmd, "pan") && arg) {
            double x, y;
            if (sscanf(arg, "%lf,%lf", &x, &y) == 2) {
                app.pan_x = x;
                app.pan_y = y;
                clamp_pan(full_find(app.shown));
            }
        } else if (!strcmp(cmd, "state")) {
            g_print("BROOK_PHOTOS_STATE count=%d current=%s shown=%d markup=%d strokes=%d\n", count(),
                    count() ? photo(app.current)->name : "", app.shown, app.markup, app.hist.top);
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
        } else if (!strcmp(cmd, "zoomat") && arg) {
            double z, x, y;
            if (sscanf(arg, "%lf %lf,%lf", &z, &x, &y) == 3) zoom_to(z, x, y);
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
    int edit = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--sort=date")) app.sort_by_date = 1;
        else if (!strcmp(argv[i], "--sort=name")) app.sort_by_date = 0;
        else if (!strcmp(argv[i], "--edit")) edit = 1;
        else if (!strncmp(argv[i], "--edit=", 7)) { edit = 1; target = argv[i] + 7; }
        else if (!strcmp(argv[i], "--help")) {
            g_print("Usage: brook-photos [--sort=name|date] [FILE|FOLDER]\n"
                    "       brook-photos [--sort=name|date] --edit FILE   (open FILE in markup)\n");
            return 0;
        } else if (!target) target = argv[i];
    }
    /* --edit needs one existing image file: the folder still loads around
     * it, and markup starts as soon as that image is decoded. */
    if (edit && (!target || !g_file_test(target, G_FILE_TEST_IS_REGULAR))) {
        g_printerr("brook-photos: --edit needs an image file%s%s\n", target ? ": " : "", target ? target : "");
        return 2;
    }
    app.markup_pending = edit;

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
    app.font_button = pango_font_description_from_string("Sans Semi-Bold 9.5");
    mk_history_init(&app.hist, UNDO_LIMIT);
    app.pen_width = 1;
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
    if (app.markup_pending && (!count() || !select || strcmp(photo(app.current)->name, select))) {
        g_printerr("brook-photos: --edit: not an image Photos can open: %s\n", target);
        return 2;
    }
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
