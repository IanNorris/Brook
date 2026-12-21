/* The globals waylandd advertises, at the versions it advertises them, against real libwayland
 * clients. A higher advertised version is a promise, so each bump is exercised by the request or
 * event it introduced: xdg-output (v1-v3), wp_single_pixel_buffer, wl_pointer v9 relative
 * direction, wp_cursor_shape v2 glyphs, the dmabuf feedback sequence for v4-v6, and (when the
 * libwayland in use has them) wl_surface.get_release and wl_compositor v7.
 * xdg_toplevel v6 suspended is covered in configure-surface-test.c. */
#define _GNU_SOURCE
#include <assert.h>
#include <wayland-client.h>
#include <stdarg.h>
#include "xdg-output-unstable-v1-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
static long test_syscall(long,...);
#define syscall test_syscall
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef syscall

static uint32_t screen_width = 3200, screen_height = 1800;
static long test_syscall(long number,...) {
    if (number==BROOK_SYS_WM_GET_SCREEN_INFO) {
        va_list ap; va_start(ap,number); uint32_t *out=(void *)va_arg(ap,long); va_end(ap);
        out[0]=screen_width; out[1]=screen_height;
    }
    return 0;
}

static struct wl_display *server, *connection;
static struct wl_event_loop *loop;
static struct wl_client *server_client;

static void pump(void) {
    assert(wl_display_flush(connection) >= 0);
    wl_event_loop_dispatch(loop, 0);
    wl_display_flush_clients(server);
    assert(wl_display_dispatch_pending(connection) >= 0);
    struct pollfd pfd = { wl_display_get_fd(connection), POLLIN, 0 };
    while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) assert(wl_display_dispatch(connection) >= 0);
}

#define MAX_GLOBALS 32
static struct { char interface[64]; uint32_t name, version; } globals[MAX_GLOBALS];
static unsigned global_count;
static void registry_global(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version) {
    (void)data; (void)r;
    assert(global_count < MAX_GLOBALS);
    snprintf(globals[global_count].interface, sizeof(globals[0].interface), "%s", interface);
    globals[global_count].name = name; globals[global_count].version = version; ++global_count;
}
static void registry_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = { registry_global, registry_remove };
static struct wl_registry *registry;
static uint32_t advertised(const char *interface) {
    for (unsigned i = 0; i < global_count; ++i) if (!strcmp(globals[i].interface, interface)) return globals[i].version;
    return 0;
}
static void *bind_global(const char *interface, const struct wl_interface *iface, uint32_t version) {
    for (unsigned i = 0; i < global_count; ++i)
        if (!strcmp(globals[i].interface, interface)) return wl_registry_bind(registry, globals[i].name, iface, version);
    assert(!"global missing");
    return NULL;
}

static void check_globals(void) {
    /* The before/after table: every promise made, and what stops a bump from going further. */
    assert(advertised("wl_compositor") == BROOK_WL_COMPOSITOR_VERSION);
    assert(advertised("xdg_wm_base") == 7);
    assert(advertised("wl_seat") == 10);
    assert(advertised("wp_cursor_shape_manager_v1") == 2);
    assert(advertised("zxdg_decoration_manager_v1") == 2);
    assert(advertised("zwp_linux_dmabuf_v1") == BROOK_DMABUF_VERSION);
    assert(advertised("zxdg_output_manager_v1") == 3);
    assert(advertised("wp_single_pixel_buffer_manager_v1") == 1);
    assert(advertised("wl_output") == 4 && advertised("wp_viewporter") == 1);
    for (unsigned i = 0; i < global_count; ++i)
        printf("  global %-40s v%u\n", globals[i].interface, globals[i].version);
}

/* ---- xdg-output ---- */
struct xdg_state { int32_t x, y, w, h; char name[32], description[64]; unsigned done, positions, sizes, names; };
static void xo_position(void *d, struct zxdg_output_v1 *o, int32_t x, int32_t y) {
    (void)o; struct xdg_state *s = d; s->x = x; s->y = y; ++s->positions;
}
static void xo_size(void *d, struct zxdg_output_v1 *o, int32_t w, int32_t h) {
    (void)o; struct xdg_state *s = d; s->w = w; s->h = h; ++s->sizes;
}
static void xo_done(void *d, struct zxdg_output_v1 *o) { (void)o; ++((struct xdg_state *)d)->done; }
static void xo_name(void *d, struct zxdg_output_v1 *o, const char *n) {
    (void)o; struct xdg_state *s = d; snprintf(s->name, sizeof(s->name), "%s", n); ++s->names;
}
static void xo_description(void *d, struct zxdg_output_v1 *o, const char *n) {
    (void)o; snprintf(((struct xdg_state *)d)->description, sizeof(((struct xdg_state *)d)->description), "%s", n);
}
static const struct zxdg_output_v1_listener xdg_output_listener = { xo_position, xo_size, xo_done, xo_name, xo_description };
static unsigned output_done_events;
static void wo_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
                        const char *make, const char *model, int32_t t) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)make; (void)model; (void)t;
}
static void wo_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
    (void)d; (void)o; (void)f; (void)w; (void)h; (void)r;
}
static void wo_done(void *d, struct wl_output *o) { (void)d; (void)o; ++output_done_events; }
static void wo_scale(void *d, struct wl_output *o, int32_t f) { (void)d; (void)o; (void)f; }
static void wo_name(void *d, struct wl_output *o, const char *n) { (void)d; (void)o; (void)n; }
static void wo_description(void *d, struct wl_output *o, const char *n) { (void)d; (void)o; (void)n; }
static const struct wl_output_listener output_listener = { wo_geometry, wo_mode, wo_done, wo_scale, wo_name, wo_description };

static void check_xdg_output(void) {
    struct zxdg_output_manager_v1 *manager = bind_global("zxdg_output_manager_v1", &zxdg_output_manager_v1_interface, 3);
    struct wl_output *output = bind_global("wl_output", &wl_output_interface, 4);
    wl_output_add_listener(output, &output_listener, NULL);
    pump();
    g_output_scale120 = 2 * BROOK_WL_SCALE_ONE;   /* a 2x desktop: logical is half the device size */
    struct xdg_state v3 = {0};
    const unsigned done_before = output_done_events;
    struct zxdg_output_v1 *x3 = zxdg_output_manager_v1_get_xdg_output(manager, output);
    zxdg_output_v1_add_listener(x3, &xdg_output_listener, &v3);
    pump();
    assert(v3.positions == 1 && v3.sizes == 1);
    assert(v3.w == (int32_t)physical_to_logical(g_xoutputs[0].desc.width ? g_xoutputs[0].desc.width : g_output_width, g_output_scale120));
    assert(v3.h == (int32_t)physical_to_logical(g_xoutputs[0].desc.height ? g_xoutputs[0].desc.height : g_output_height, g_output_scale120));
    assert(v3.x == 0 && v3.y == 0);
    assert(!strcmp(v3.name, "BROOK-1") && v3.description[0]);
    /* v3 atomicity is wl_output.done; xdg_output.done must not be sent (deprecated). */
    assert(v3.done == 0 && output_done_events == done_before + 1);

    /* v1 has no name event but does close with its own done. */
    struct xdg_state v1 = {0};
    struct zxdg_output_manager_v1 *old_manager = bind_global("zxdg_output_manager_v1", &zxdg_output_manager_v1_interface, 1);
    struct zxdg_output_v1 *x1 = zxdg_output_manager_v1_get_xdg_output(old_manager, output);
    zxdg_output_v1_add_listener(x1, &xdg_output_listener, &v1);
    pump();
    assert(v1.positions == 1 && v1.sizes == 1 && v1.done == 1 && v1.names == 0 && v1.w == v3.w);

    /* A mode or scale change reaches the live objects: v3 through the wl_output.done the output
     * code already sends, v1 through its own done. */
    g_output_scale120 = BROOK_WL_SCALE_ONE;
    for (struct brook_output *o = g_outputs; o; o = o->next) { output_send_size(o->resource, 0); wl_output_send_done(o->resource); }
    pump();
    assert(v3.positions == 2 && v3.w == (int32_t)g_output_width &&
           v1.positions == 2 && v1.done == 2 && v1.w == v3.w);

    /* Xwayland binds at scale 1 and must see device pixels as the logical size. */
    g_output_scale120 = 2 * BROOK_WL_SCALE_ONE;
    zxdg_output_v1_destroy(x1); zxdg_output_v1_destroy(x3);
    zxdg_output_manager_v1_destroy(old_manager); zxdg_output_manager_v1_destroy(manager);
    pump();
    assert(wl_list_empty(&g_xdg_outputs));
    g_output_scale120 = BROOK_WL_SCALE_ONE;
}

/* ---- single pixel buffer ---- */
static struct brook_image *current_image(struct brook_surface *s) {
    assert(s->tree.current && s->tree.current->value);
    return ((struct brook_view *)s->tree.current->value)->image;
}
static void check_single_pixel(void) {
    struct wl_compositor *compositor = bind_global("wl_compositor", &wl_compositor_interface, 4);
    struct wp_single_pixel_buffer_manager_v1 *manager =
        bind_global("wp_single_pixel_buffer_manager_v1", &wp_single_pixel_buffer_manager_v1_interface, 1);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    pump();
    struct brook_surface *s = wl_resource_get_user_data(
        wl_client_get_object(server_client, wl_proxy_get_id((struct wl_proxy *)surface)));
    assert(s);
    /* 50% opaque red, premultiplied: r == a. */
    struct wl_buffer *half = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(manager, 0x80000000u, 0, 0, 0x80000000u);
    wl_surface_attach(surface, half, 0, 0);
    wl_surface_commit(surface);
    pump();
    struct brook_image *image = current_image(s);
    assert(image && image->width == 1 && image->height == 1 && image->pixels[0] == 0x80800000u && !image->opaque);
    /* An opaque colour is committed as XRGB so the CPU composer may copy instead of blend. */
    struct wl_buffer *solid = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(manager, 0, 0xffffffffu, 0, 0xffffffffu);
    wl_surface_attach(surface, solid, 0, 0);
    wl_surface_commit(surface);
    pump();
    image = current_image(s);
    assert(image->pixels[0] == 0xff00ff00u && image->opaque);
    /* A channel above alpha is a client bug; it is clamped, never allowed to overflow the pixel. */
    struct wl_buffer *bad = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(manager, 0xffffffffu, 0, 0, 0x40000000u);
    wl_surface_attach(surface, bad, 0, 0);
    wl_surface_commit(surface);
    pump();
    assert(current_image(s)->pixels[0] == 0x40400000u);
    /* The buffer may be destroyed straight away: the surface keeps its content. */
    wl_buffer_destroy(bad); wl_buffer_destroy(solid); wl_buffer_destroy(half);
    pump();
    assert(current_image(s)->pixels[0] == 0x40400000u);
    wl_surface_destroy(surface);
    wp_single_pixel_buffer_manager_v1_destroy(manager);
    wl_compositor_destroy(compositor);
    pump();
}

/* ---- wl_pointer v9 axis_relative_direction ---- */
static unsigned pointer_events[16], pointer_event_count;
enum { EV_VALUE120 = 1, EV_RELDIR, EV_AXIS };
static void p_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *su, wl_fixed_t x, wl_fixed_t y) { (void)d;(void)p;(void)s;(void)su;(void)x;(void)y; }
static void p_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *su) { (void)d;(void)p;(void)s;(void)su; }
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d;(void)p;(void)t;(void)x;(void)y; }
static void p_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t, uint32_t b, uint32_t st) { (void)d;(void)p;(void)s;(void)t;(void)b;(void)st; }
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d;(void)p;(void)t;(void)a;(void)v; pointer_events[pointer_event_count++] = EV_AXIS; }
static void p_frame(void *d, struct wl_pointer *p) { (void)d;(void)p; }
static void p_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d;(void)p;(void)s; }
static void p_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d;(void)p;(void)t;(void)a; }
static void p_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d;(void)p;(void)a;(void)v; }
static void p_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d;(void)p;(void)a;assert(v==120); pointer_events[pointer_event_count++] = EV_VALUE120; }
static void p_reldir(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) {
    (void)d;(void)p;(void)a; assert(dir == WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
    pointer_events[pointer_event_count++] = EV_RELDIR;
}
static const struct wl_pointer_listener pointer_listener = {
    p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_source, p_stop, p_discrete, p_value120, p_reldir,
};

static void check_seat_v10(void) {
    for (uint32_t version = 8; version <= 10; ++version) {
        struct wl_seat *seat = bind_global("wl_seat", &wl_seat_interface, version);
        struct wl_pointer *pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(pointer, &pointer_listener, NULL);
        pump();
        struct brook_seat_client *sc = g_seat_clients;
        while (sc && sc->pointer != wl_client_get_object(server_client, wl_proxy_get_id((struct wl_proxy *)pointer))) sc = sc->next;
        assert(sc && wl_resource_get_version(sc->pointer) == (int)version);
        pointer_event_count = 0;
        pointer_send_scroll_axis(sc->pointer, 1000, WL_POINTER_AXIS_VERTICAL_SCROLL, 120, 1, 0);
        pump();
        /* v9+: the direction precedes the axis value it qualifies; v8 never sees it. */
        if (version >= 9) assert(pointer_event_count == 3 && pointer_events[0] == EV_VALUE120 &&
                                 pointer_events[1] == EV_RELDIR && pointer_events[2] == EV_AXIS);
        else assert(pointer_event_count == 2 && pointer_events[0] == EV_VALUE120 && pointer_events[1] == EV_AXIS);
        wl_pointer_release(pointer); wl_seat_release(seat);
        pump();
    }
}

/* ---- cursor-shape v2 ---- */
static void check_cursor_shape(void) {
    assert(cursor_shape_names[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK] &&
           cursor_shape_names[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE]);
    assert(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE + 1 == sizeof(cursor_shape_names) / sizeof(*cursor_shape_names));
    /* The accepted range reaches the last v2 shape; a theme without the exact glyph still yields
     * a cursor (the fallback), never the plain arrow. */
    const XcursorImage *all_resize = cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE, 24);
    const XcursorImage *dnd_ask = cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK, 24);
    assert(all_resize && dnd_ask);
    assert(all_resize != cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, 24));
    assert(dnd_ask != cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT, 24));
}

/* ---- dmabuf feedback ---- */
struct feedback_state { unsigned main_devices, tranches, done; uint32_t flags; uint64_t device; };
static void fb_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)f; ++((struct feedback_state *)d)->done; }
static void fb_table(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, int fd, uint32_t size) { (void)d;(void)f;(void)size; close(fd); }
static void fb_main(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *dev) {
    (void)f; struct feedback_state *state = d; ++state->main_devices;
    assert(dev->size == sizeof(uint64_t)); memcpy(&state->device, dev->data, sizeof(uint64_t));
}
static void fb_tranche_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)f; ++((struct feedback_state *)d)->tranches; }
static void fb_target(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *dev) { (void)d;(void)f;(void)dev; }
static void fb_formats(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *idx) { (void)d;(void)f;(void)idx; }
static void fb_flags(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, uint32_t flags) { (void)f; ((struct feedback_state *)d)->flags = flags; }
static const struct zwp_linux_dmabuf_feedback_v1_listener feedback_listener = {
    fb_done, fb_table, fb_main, fb_tranche_done, fb_target, fb_formats, fb_flags,
};
static void check_dmabuf_feedback(void) {
    for (uint32_t version = 4; version <= BROOK_DMABUF_VERSION; ++version) {
        struct zwp_linux_dmabuf_v1 *dmabuf = bind_global("zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, version);
        struct feedback_state state = {0};
        struct zwp_linux_dmabuf_feedback_v1 *feedback = zwp_linux_dmabuf_v1_get_default_feedback(dmabuf);
        zwp_linux_dmabuf_feedback_v1_add_listener(feedback, &feedback_listener, &state);
        pump();
        assert(state.done == 1 && state.tranches == 1);
        if (version < 6) assert(state.main_devices == 1 && state.flags == 0);
        /* v6: no main_device, and the single tranche carries the sampling flag (value 2). */
        else assert(state.main_devices == 0 && state.flags == 2);
        zwp_linux_dmabuf_feedback_v1_destroy(feedback);
        zwp_linux_dmabuf_v1_destroy(dmabuf);
        pump();
    }
}

/* A client that sets BROOK_WAYLAND_NV_RENDER_DEVICE=1 (the Firefox RTX GPU arm) is told the
 * NVIDIA render node, because Mesa's Wayland EGL finds no GPU with dev 0 and falls back to
 * llvmpipe. Only when Glass samples VRAM imports; otherwise the default dev 0 stays. main()
 * re-executes the test with the variable set, since /proc/<pid>/environ is the start-up one. */
static uint64_t default_feedback_device(void) {
    struct zwp_linux_dmabuf_v1 *dmabuf = bind_global("zwp_linux_dmabuf_v1", &zwp_linux_dmabuf_v1_interface, 4);
    struct feedback_state state = {0};
    struct zwp_linux_dmabuf_feedback_v1 *feedback = zwp_linux_dmabuf_v1_get_default_feedback(dmabuf);
    zwp_linux_dmabuf_feedback_v1_add_listener(feedback, &feedback_listener, &state);
    pump();
    assert(state.done == 1 && state.main_devices == 1);
    zwp_linux_dmabuf_feedback_v1_destroy(feedback);
    zwp_linux_dmabuf_v1_destroy(dmabuf);
    pump();
    return state.device;
}
static void check_nv_render_device_opt_in(void) {
    assert(default_feedback_device() == 0);   /* no renderD130, no Glass source: withheld */
    /* Kept clear of the low descriptors: under a builder stdin may be closed, and fd 0 gets
     * reused by the exchanges above. */
    const int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC); assert(null_fd >= 0);
    const int fake = fcntl(null_fd, F_DUPFD_CLOEXEC, 100); assert(fake >= 100); close(null_fd);
    struct stat st; assert(fstat(fake, &st) == 0 && S_ISCHR(st.st_mode));
    g_nv_fd = fake; g_nv_glass_source = 1;
    assert(default_feedback_device() == 0);   /* Glass cannot show VRAM: still withheld */
    g_nv_vram_source = 1;
    assert(default_feedback_device() == (uint64_t)st.st_rdev);
    g_nv_fd = -1; g_nv_glass_source = 0; g_nv_vram_source = 0; close(fake);
}

#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
/* ---- wl_compositor v7: wl_surface.get_release ---- */
static unsigned release_done;
static void release_done_cb(void *d, struct wl_callback *cb, uint32_t data) { (void)d; (void)cb; assert(data == 0); ++release_done; }
static const struct wl_callback_listener release_listener = { release_done_cb };
static void check_get_release(void) {
    struct wl_compositor *compositor = bind_global("wl_compositor", &wl_compositor_interface, 7);
    struct wl_shm *shm = bind_global("wl_shm", &wl_shm_interface, 1);
    int fd = memfd_create("release", 0); assert(fd >= 0 && ftruncate(fd, 16) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 16);
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, 2, 2, 8, WL_SHM_FORMAT_XRGB8888);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    pump();
    /* The callback is double-buffered state: nothing fires before the commit that carries it. */
    wl_surface_attach(surface, buffer, 0, 0);
    struct wl_callback *cb = wl_surface_get_release(surface);
    wl_callback_add_listener(cb, &release_listener, NULL);
    pump();
    assert(!release_done);
    wl_surface_commit(surface);
    pump();
    assert(release_done == 1);   /* the shm snapshot is taken in commit, so the buffer is free at once */
    /* Two commits of the same buffer, each with its own callback. */
    for (unsigned i = 0; i < 2; ++i) {
        wl_surface_attach(surface, buffer, 0, 0);
        cb = wl_surface_get_release(surface);
        wl_callback_add_listener(cb, &release_listener, NULL);
        wl_surface_commit(surface);
        pump();
    }
    assert(release_done == 3);
    /* A surface destroyed with an uncommitted callback must not leave it linked into freed memory. */
    struct wl_surface *doomed = wl_compositor_create_surface(compositor);
    wl_surface_attach(doomed, buffer, 0, 0);
    (void)wl_surface_get_release(doomed);
    wl_surface_destroy(doomed);
    pump();
    wl_compositor_release(compositor);   /* v7: destroys only the compositor object */
    pump();
    wl_surface_commit(surface);          /* the surface outlives it */
    pump();
    wl_buffer_destroy(buffer); wl_shm_pool_destroy(pool); close(fd);
    wl_surface_destroy(surface);
    pump();
}
#endif

int main(int argc, char **argv) {
    (void)argc;
    if (!getenv("BROOK_WAYLAND_NV_RENDER_DEVICE")) {
        setenv("BROOK_WAYLAND_NV_RENDER_DEVICE", "1", 1);
        execv("/proc/self/exe", argv);
        perror("re-exec with BROOK_WAYLAND_NV_RENDER_DEVICE"); return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    unsetenv("WAYLAND_DISPLAY"); unsetenv("DISPLAY");   /* never reach a host compositor */
    int sockets[2]; assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    server = wl_display_create(); assert(server); g_display = server;
    loop = wl_display_get_event_loop(server);
    assert(wl_display_init_shm(server) == 0);
    assert(create_globals());
    server_client = wl_client_create(server, sockets[0]); assert(server_client);
    connection = wl_display_connect_to_fd(sockets[1]); assert(connection);
    registry = wl_display_get_registry(connection);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    pump();
    check_globals();
    check_xdg_output();
    check_single_pixel();
    check_seat_v10();
    check_cursor_shape();
    check_dmabuf_feedback();
    check_nv_render_device_opt_in();
#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
    check_get_release();
#endif
    printf("PROTOCOL_VERSIONS_PASS %u globals\n", global_count);
    return 0;
}
