/* A native Wayland client shaped like a Wine (winewayland.drv) game window, for QEMU.
 *
 * Wine draws a window as an SHM xdg_toplevel with a wp_viewport, and puts the Vulkan/GL
 * client area in a desynchronised wl_subsurface with its own wp_viewport, an empty input
 * region and a position inside the parent. A game then commits only the subsurface, once
 * per frame, and paces itself on that surface's frame callbacks and buffer releases; the
 * parent is not committed again. Fullscreen is xdg_toplevel.set_fullscreen followed by
 * resized buffers. This probe does the same with wl_shm buffers (QEMU has no GPU buffers)
 * and checks what the client can see:
 *   - the required globals (as Wine's wayland.c demands them);
 *   - child-only commits: every frame callback arrives and every buffer is released;
 *   - a fullscreen configure with a size, then more child-only frames.
 * It holds a known picture twice ("WINE_PROBE HOLD ...") so the harness can check the
 * composed pixels: the 64x48 child scaled to 320x240 at 40,30 over the parent, then the
 * child covering the fullscreen window. Prints WINE_PROBE PASS or WINE_PROBE FAIL <why>.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define PARENT_COLOUR 0xff203040u
#define CHILD_FINAL 0xff00c000u
enum { PARENT_W = 640, PARENT_H = 480, CHILD_W = 64, CHILD_H = 48, CHILD_X = 40, CHILD_Y = 30,
       CHILD_DST_W = 320, CHILD_DST_H = 240, BUFFERS = 3 };

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wp_viewporter *viewporter;

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u; }
static void fail(const char *why) { printf("WINE_PROBE FAIL %s\n", why); fflush(stdout); exit(1); }

/* Dispatch until *flag is set or the time runs out. */
static int wait_for(const int *flag, unsigned timeout_ms)
{
    const uint64_t end = now_ms() + timeout_ms;
    while (!*flag) {
        while (wl_display_prepare_read(display)) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        const uint64_t now = now_ms();
        if (now >= end) { wl_display_cancel_read(display); return 0; }
        struct pollfd p = {wl_display_get_fd(display), POLLIN, 0};
        if (poll(&p, 1, (int)(end - now)) <= 0) { wl_display_cancel_read(display); continue; }
        if (wl_display_read_events(display) < 0) fail("display read");
        wl_display_dispatch_pending(display);
    }
    return 1;
}
static void hold(unsigned ms) { int never = 0; (void)wait_for(&never, ms); }

struct buffer { struct wl_buffer *wl; uint32_t *pixels; int w, h, busy; };
static unsigned releases;
static void buffer_release(void *data, struct wl_buffer *wl) { (void)wl; ((struct buffer *)data)->busy = 0; ++releases; }
static const struct wl_buffer_listener buffer_listener = {buffer_release};
static void buffer_make(struct buffer *b, int w, int h)
{
    const size_t size = (size_t)w * h * 4;
    const int fd = memfd_create("wine-probe", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size)) fail("shm file");
    b->pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (b->pixels == MAP_FAILED) fail("shm map");
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
    b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool); close(fd);
    b->w = w; b->h = h; b->busy = 0;
    wl_buffer_add_listener(b->wl, &buffer_listener, b);
}
static void buffer_fill(struct buffer *b, uint32_t colour) { for (int i = 0; i < b->w * b->h; ++i) b->pixels[i] = colour; }

static void registry_global(void *data, struct wl_registry *registry, uint32_t id, const char *interface, uint32_t version)
{
    (void)data;
    if (!strcmp(interface, "wl_compositor")) compositor = wl_registry_bind(registry, id, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(interface, "wl_subcompositor")) subcompositor = wl_registry_bind(registry, id, &wl_subcompositor_interface, 1);
    else if (!strcmp(interface, "wl_shm")) shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base")) wm_base = wl_registry_bind(registry, id, &xdg_wm_base_interface, version < 2 ? version : 2);
    else if (!strcmp(interface, "wp_viewporter")) viewporter = wl_registry_bind(registry, id, &wp_viewporter_interface, 1);
    if (!strcmp(interface, "zwp_pointer_constraints_v1") || !strcmp(interface, "zwp_relative_pointer_manager_v1") ||
        !strcmp(interface, "zxdg_output_manager_v1") || !strcmp(interface, "zwp_linux_dmabuf_v1") ||
        !strcmp(interface, "wp_presentation") || !strcmp(interface, "wp_linux_drm_syncobj_manager_v1") ||
        !strcmp(interface, "wp_fifo_manager_v1") || !strcmp(interface, "wp_commit_timing_manager_v1"))
        printf("WINE_PROBE GLOBAL %s v%u\n", interface, version);
}
static void registry_remove(void *data, struct wl_registry *registry, uint32_t id) { (void)data; (void)registry; (void)id; }
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial) { (void)data; xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static int configured, fullscreen_seen, top_w, top_h, closed;
static uint32_t configure_serial;
static void xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    (void)data; (void)surface; configure_serial = serial; configured = 1;
}
static const struct xdg_surface_listener xdg_surface_listener = {xdg_surface_configure};
static void top_configure(void *data, struct xdg_toplevel *top, int32_t w, int32_t h, struct wl_array *states)
{
    (void)data; (void)top;
    int full = 0; uint32_t *state;
    wl_array_for_each(state, states) if (*state == XDG_TOPLEVEL_STATE_FULLSCREEN) full = 1;
    top_w = w; top_h = h;
    if (full && w > 0 && h > 0) fullscreen_seen = 1;
}
static void top_close(void *data, struct xdg_toplevel *top) { (void)data; (void)top; closed = 1; }
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure, .close = top_close};

static int frame_done;
static void frame_callback(void *data, struct wl_callback *callback, uint32_t time) { (void)data; (void)time; wl_callback_destroy(callback); frame_done = 1; }
static const struct wl_callback_listener frame_listener = {frame_callback};

static struct wl_surface *child;
static struct buffer child_buffers[BUFFERS];
static unsigned frames, release_waits; static uint64_t worst_frame_ms;
/* One game frame: a free buffer, a new colour, a frame callback, a commit of the child only. */
static void child_frame(uint32_t colour)
{
    const uint64_t begin = now_ms();
    struct buffer *b = NULL;
    for (;;) {
        for (int i = 0; i < BUFFERS && !b; ++i) if (!child_buffers[i].busy) b = &child_buffers[i];
        if (b) break;
        ++release_waits;
        int any = 0; const unsigned before = releases;
        const uint64_t end = now_ms() + 2000;
        while (releases == before && now_ms() < end) { any = 0; (void)wait_for(&any, 20); }
        if (releases == before) fail("no wl_buffer.release for a child buffer within 2 s");
    }
    buffer_fill(b, colour);
    b->busy = 1; frame_done = 0;
    wl_callback_add_listener(wl_surface_frame(child), &frame_listener, NULL);
    wl_surface_attach(child, b->wl, 0, 0);
    wl_surface_damage(child, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(child);
    if (!wait_for(&frame_done, 2000)) fail("no frame callback for a child-only commit within 2 s");
    const uint64_t took = now_ms() - begin;
    if (took > worst_frame_ms) worst_frame_ms = took;
    ++frames;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    display = wl_display_connect(NULL);
    if (!display) fail("connect");
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!compositor) fail("wl_compositor missing");
    if (!wm_base) fail("xdg_wm_base missing");
    if (!shm) fail("wl_shm missing");
    if (!subcompositor) fail("wl_subcompositor missing");
    if (!viewporter) fail("wp_viewporter missing");
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);

    struct wl_surface *parent = wl_compositor_create_surface(compositor);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(wm_base, parent);
    xdg_surface_add_listener(xdg, &xdg_surface_listener, NULL);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
    xdg_toplevel_add_listener(top, &top_listener, NULL);
    xdg_toplevel_set_title(top, "wine-probe");
    xdg_toplevel_set_app_id(top, "wine-probe");
    wl_surface_commit(parent);
    if (!wait_for(&configured, 5000)) fail("no initial configure");
    xdg_surface_ack_configure(xdg, configure_serial);

    struct buffer parent_buffer; buffer_make(&parent_buffer, PARENT_W, PARENT_H); buffer_fill(&parent_buffer, PARENT_COLOUR);
    struct wp_viewport *parent_view = wp_viewporter_get_viewport(viewporter, parent);
    wp_viewport_set_destination(parent_view, PARENT_W, PARENT_H);
    xdg_surface_set_window_geometry(xdg, 0, 0, PARENT_W, PARENT_H);

    child = wl_compositor_create_surface(compositor);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(subcompositor, child, parent);
    wl_subsurface_set_desync(sub);
    wl_subsurface_set_position(sub, CHILD_X, CHILD_Y);
    struct wl_region *empty = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(child, empty); wl_region_destroy(empty);
    struct wp_viewport *child_view = wp_viewporter_get_viewport(viewporter, child);
    wp_viewport_set_destination(child_view, CHILD_DST_W, CHILD_DST_H);
    for (int i = 0; i < BUFFERS; ++i) buffer_make(&child_buffers[i], CHILD_W, CHILD_H);

    parent_buffer.busy = 1;
    wl_surface_attach(parent, parent_buffer.wl, 0, 0);
    wl_surface_damage(parent, 0, 0, INT32_MAX, INT32_MAX);
    /* The first child commit comes before the parent maps; no frame callback can be expected
     * for an unmapped window, so do not wait for one. */
    buffer_fill(&child_buffers[0], 0xffc00000u); child_buffers[0].busy = 1;
    wl_surface_attach(child, child_buffers[0].wl, 0, 0);
    wl_surface_damage(child, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(child);
    wl_surface_commit(parent);
    wl_display_roundtrip(display);

    static const uint32_t colours[] = {0xffc00000u, 0xff0000c0u, 0xffc0c000u};
    for (unsigned i = 0; i < 90; ++i) child_frame(colours[i % 3]);
    child_frame(CHILD_FINAL);
    printf("WINE_PROBE HOLD windowed child=%d,%d %dx%d frames=%u releases=%u release_waits=%u worst_frame_ms=%llu\n",
           CHILD_X, CHILD_Y, CHILD_DST_W, CHILD_DST_H, frames, releases, release_waits, (unsigned long long)worst_frame_ms);
    hold(7000);
    if (releases + BUFFERS < frames) fail("child buffers were not released as frames replaced them");

    configured = 0;
    xdg_toplevel_set_fullscreen(top, NULL);
    wl_surface_commit(parent);
    {
        const uint64_t end = now_ms() + 5000;
        while (!fullscreen_seen && now_ms() < end) { int any = 0; (void)wait_for(&any, 50); }
    }
    if (!fullscreen_seen) fail("no fullscreen configure with a size within 5 s");
    const int fw = top_w, fh = top_h;
    xdg_surface_ack_configure(xdg, configure_serial);
    struct buffer full_parent; buffer_make(&full_parent, fw, fh); buffer_fill(&full_parent, PARENT_COLOUR);
    wp_viewport_set_destination(parent_view, fw, fh);
    xdg_surface_set_window_geometry(xdg, 0, 0, fw, fh);
    wl_subsurface_set_position(sub, 0, 0);
    wp_viewport_set_destination(child_view, fw, fh);
    full_parent.busy = 1;
    wl_surface_attach(parent, full_parent.wl, 0, 0);
    wl_surface_damage(parent, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(parent);
    const unsigned before = frames;
    for (unsigned i = 0; i < 60; ++i) child_frame(colours[i % 3]);
    child_frame(CHILD_FINAL);
    printf("WINE_PROBE HOLD fullscreen %dx%d frames=%u releases=%u worst_frame_ms=%llu\n",
           fw, fh, frames - before, releases, (unsigned long long)worst_frame_ms);
    hold(7000);
    if (closed) fail("closed by the compositor");
    printf("WINE_PROBE PASS frames=%u releases=%u release_waits=%u worst_frame_ms=%llu\n",
           frames, releases, release_waits, (unsigned long long)worst_frame_ms);
    return 0;
}
