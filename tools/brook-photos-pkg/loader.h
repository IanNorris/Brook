/* Photos background decoding: a small worker pool that turns image files
 * into cairo surfaces off the GTK thread. Full images take priority over
 * thumbnails; thumbnails nearest the current focus decode first, and stale
 * or far-away thumbnail requests are dropped (reported with dropped=1 so the
 * caller can request them again later). Results arrive on the main loop. */
#ifndef BROOK_PHOTOS_LOADER_H
#define BROOK_PHOTOS_LOADER_H

#include <cairo.h>

typedef enum { LOAD_THUMB = 0, LOAD_FULL = 1 } LoadKind;

typedef struct LoadResult {
    LoadKind kind;
    int index;
    unsigned gen;
    int dropped;              /* request discarded unprocessed */
    cairo_surface_t *surface; /* thumb: tile-sized cover crop; full: whole image */
    cairo_surface_t *screen;  /* full only: fitted within the screen box, or NULL if the image is smaller */
    int width, height;        /* full only: oriented image size */
    char *error;              /* decode failure message, or NULL */
} LoadResult;

/* Called on the main loop; takes ownership of r (free with load_result_free). */
typedef void (*LoadDone)(LoadResult *r, void *user);

typedef struct Loader Loader;

Loader *loader_new(int threads, LoadDone done, void *user);
/* w,h: thumb tile size, or the screen box for a full image (device px). */
void loader_request(Loader *l, LoadKind kind, int index, const char *path, unsigned gen, int w, int h);
/* Current focus and folder generation, for prioritising and dropping work. */
void loader_set_focus(Loader *l, int focus, int count, unsigned gen);
void loader_free(Loader *l);
void load_result_free(LoadResult *r);

/* Exposed for tests and the full-image path: a premultiplied cairo copy. */
#include <gdk-pixbuf/gdk-pixbuf.h>
cairo_surface_t *photos_surface_from_pixbuf(const GdkPixbuf *pb);

#endif
