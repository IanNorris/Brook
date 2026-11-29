// Wayland paths: wl_shm (N-buffered), linux-dmabuf (linear or compositor modifiers, VRAM/GART) and a real
// VkSwapchain on wayland. Release and frame-callback latency are measured per buffer.
#include "pb.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define FOURCC_XRGB8888 0x34325258u
#define MOD_LINEAR 0ull
#define MOD_INVALID 0x00ffffffffffffffull

extern void pb_set_device(const char *, const char *);
extern void pb_set_buffer_info(const char *domain, const char *modifier);

struct wlbuf {
    struct wl_buffer *b;
    bool busy;
    double commit_t;
    void *map;      /* shm mapping */
    size_t size;
    int fd;
    struct pb_target t;
    struct pb_stats *st;
};

struct wl {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    uint32_t dmabuf_version;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *top;
    bool configured, closed;
    bool cb_pending;
    double cb_t;
    struct pb_stats *st;
    uint64_t mods[64];
    uint32_t nmods;
    /* v4 feedback */
    uint8_t *table;
    uint32_t table_size;
    bool fb_done;
    bool params_failed;
};

static void add_mod(struct wl *w, uint64_t m)
{
    for (uint32_t i = 0; i < w->nmods; ++i) if (w->mods[i] == m) return;
    if (w->nmods < 64) w->mods[w->nmods++] = m;
}

/* ---- listeners ---- */
static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t serial) { (void)d; xdg_wm_base_pong(wm, serial); }
static const struct xdg_wm_base_listener wm_listener = {wm_ping};

static void xs_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
    struct wl *w = d;
    xdg_surface_ack_configure(xs, serial);
    w->configured = true;
}
static const struct xdg_surface_listener xs_listener = {xs_configure};

static void top_configure(void *d, struct xdg_toplevel *t, int32_t wd, int32_t h, struct wl_array *s)
{
    (void)d; (void)t; (void)wd; (void)h; (void)s;
}
static void top_close(void *d, struct xdg_toplevel *t) { (void)t; ((struct wl *)d)->closed = true; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t wd, int32_t h) { (void)d; (void)t; (void)wd; (void)h; }
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) { (void)d; (void)t; (void)c; }
static const struct xdg_toplevel_listener top_listener = {top_configure, top_close, top_bounds, top_caps};

static void dmabuf_format(void *d, struct zwp_linux_dmabuf_v1 *z, uint32_t f) { (void)d; (void)z; (void)f; }
static void dmabuf_modifier(void *d, struct zwp_linux_dmabuf_v1 *z, uint32_t f, uint32_t hi, uint32_t lo)
{
    (void)z;
    if (f == FOURCC_XRGB8888) add_mod(d, ((uint64_t)hi << 32) | lo);
}
static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {dmabuf_format, dmabuf_modifier};

static void fb_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)f; ((struct wl *)d)->fb_done = true; }
static void fb_table(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, int32_t fd, uint32_t size)
{
    (void)f;
    struct wl *w = d;
    void *m = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return;
    if (w->table) munmap(w->table, w->table_size);
    w->table = m;
    w->table_size = size;
}
static void fb_main(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { (void)d; (void)f; (void)a; }
static void fb_tdone(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)d; (void)f; }
static void fb_tdev(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { (void)d; (void)f; (void)a; }
static void fb_tformats(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *idx)
{
    (void)f;
    struct wl *w = d;
    if (!w->table) return;
    const uint16_t *i;
    wl_array_for_each(i, idx) {
        if ((size_t)(*i + 1) * 16 > w->table_size) continue;
        const uint8_t *e = w->table + (size_t)*i * 16;
        uint32_t fmt;
        uint64_t mod;
        memcpy(&fmt, e, 4);
        memcpy(&mod, e + 8, 8);
        if (fmt == FOURCC_XRGB8888) add_mod(w, mod);
    }
}
static void fb_tflags(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, uint32_t fl) { (void)d; (void)f; (void)fl; }
static const struct zwp_linux_dmabuf_feedback_v1_listener fb_listener = {fb_done, fb_table, fb_main, fb_tdone,
                                                                          fb_tdev, fb_tformats, fb_tflags};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    struct wl *w = d;
    if (!strcmp(iface, wl_compositor_interface.name))
        w->comp = wl_registry_bind(r, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        w->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        w->wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(w->wm, &wm_listener, w);
    } else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && version >= 3) {
        w->dmabuf_version = version < 4 ? version : 4;
        w->dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, w->dmabuf_version);
        zwp_linux_dmabuf_v1_add_listener(w->dmabuf, &dmabuf_listener, w);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static void buf_release(void *d, struct wl_buffer *b)
{
    (void)b;
    struct wlbuf *wb = d;
    wb->busy = false;
    series_add(&wb->st->release_ms, (now_s() - wb->commit_t) * 1e3);
}
static const struct wl_buffer_listener buf_listener = {buf_release};

static void cb_done(void *d, struct wl_callback *cb, uint32_t t)
{
    (void)t;
    struct wl *w = d;
    w->cb_pending = false;
    series_add(&w->st->cb_latency_ms, (now_s() - w->cb_t) * 1e3);
    wl_callback_destroy(cb);
}
static const struct wl_callback_listener cb_listener = {cb_done};

static void params_created(void *d, struct zwp_linux_buffer_params_v1 *p, struct wl_buffer *b)
{
    (void)d; (void)p; (void)b;
}
static void params_failed(void *d, struct zwp_linux_buffer_params_v1 *p) { (void)p; ((struct wl *)d)->params_failed = true; }
static const struct zwp_linux_buffer_params_v1_listener params_listener = {params_created, params_failed};

/* Read whatever is queued without blocking. */
static int pump_nonblock(struct wl *w)
{
    if (wl_display_dispatch_pending(w->dpy) < 0) return -1;
    while (wl_display_prepare_read(w->dpy) != 0)
        if (wl_display_dispatch_pending(w->dpy) < 0) return -1;
    if (wl_display_flush(w->dpy) < 0 && errno != EAGAIN) { wl_display_cancel_read(w->dpy); return -1; }
    struct pollfd p = {wl_display_get_fd(w->dpy), POLLIN, 0};
    if (poll(&p, 1, 0) > 0) {
        if (wl_display_read_events(w->dpy) < 0) return -1;
    } else {
        wl_display_cancel_read(w->dpy);
    }
    return wl_display_dispatch_pending(w->dpy);
}

static void pump_cb(void *ctx) { pump_nonblock(ctx); }

static bool wl_open(struct wl *w, const struct pb_opts *o, struct pb_stats *st)
{
    w->st = st;
    w->dpy = wl_display_connect(NULL);
    if (!w->dpy) { pb_log("cannot connect to Wayland display '%s'", getenv("WAYLAND_DISPLAY")); return false; }
    w->reg = wl_display_get_registry(w->dpy);
    wl_registry_add_listener(w->reg, &reg_listener, w);
    wl_display_roundtrip(w->dpy);
    if (w->dmabuf && w->dmabuf_version >= 4) {
        struct zwp_linux_dmabuf_feedback_v1 *fb = zwp_linux_dmabuf_v1_get_default_feedback(w->dmabuf);
        zwp_linux_dmabuf_feedback_v1_add_listener(fb, &fb_listener, w);
        while (!w->fb_done && wl_display_roundtrip(w->dpy) >= 0) {}
        zwp_linux_dmabuf_feedback_v1_destroy(fb);
    } else {
        wl_display_roundtrip(w->dpy);
    }
    if (!w->comp || !w->wm) { pb_log("compositor lacks wl_compositor or xdg_wm_base"); return false; }
    w->surf = wl_compositor_create_surface(w->comp);
    if (o->path == PATH_WL_VK) return true; /* the WSI drives the surface; we still need a toplevel */
    return true;
}

static bool wl_toplevel(struct wl *w, const struct pb_opts *o)
{
    w->xs = xdg_wm_base_get_xdg_surface(w->wm, w->surf);
    xdg_surface_add_listener(w->xs, &xs_listener, w);
    w->top = xdg_surface_get_toplevel(w->xs);
    xdg_toplevel_add_listener(w->top, &top_listener, w);
    xdg_toplevel_set_title(w->top, "brook-presentbench");
    xdg_toplevel_set_app_id(w->top, "presentbench");
    if (o->fullscreen) xdg_toplevel_set_fullscreen(w->top, NULL);
    wl_surface_commit(w->surf);
    while (!w->configured)
        if (wl_display_dispatch(w->dpy) < 0) { pb_log("display error waiting for configure"); return false; }
    return true;
}

static void wl_close(struct wl *w)
{
    if (!w->dpy) return;
    if (w->top) xdg_toplevel_destroy(w->top);
    if (w->xs) xdg_surface_destroy(w->xs);
    if (w->surf) wl_surface_destroy(w->surf);
    wl_display_roundtrip(w->dpy);
    if (w->table) munmap(w->table, w->table_size);
    wl_display_disconnect(w->dpy);
}

static int make_memfd(size_t size)
{
    const int fd = memfd_create("presentbench-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return -1; }
    return fd;
}

static const char *mod_str(uint64_t m, char *buf, size_t n)
{
    if (m == MOD_LINEAR) snprintf(buf, n, "linear");
    else if (m == MOD_INVALID) snprintf(buf, n, "implicit");
    else snprintf(buf, n, "0x%016llx", (unsigned long long)m);
    return buf;
}

int run_wl(const struct pb_opts *o, struct pb_stats *st)
{
    struct wl w = {0};
    int rc = 0;
    if (!wl_open(&w, o, st)) { wl_close(&w); return 2; }
    char mods[512] = "";
    for (uint32_t i = 0; i < w.nmods; ++i) {
        char m[24];
        snprintf(mods + strlen(mods), sizeof(mods) - strlen(mods), "%s%s", i ? "," : "", mod_str(w.mods[i], m, sizeof(m)));
    }
    if (w.dmabuf) pb_note(st, "dmabuf v%u xrgb modifiers [%s]", w.dmabuf_version, mods);
    if (o->path == PATH_WL_VK) {
        if (!wl_toplevel(&w, o)) { wl_close(&w); return 2; }
        struct pb_vk *vk = vk_create(o, false, true);
        if (!vk) { wl_close(&w); return 2; }
        pb_set_device(vk_device_name(vk), vk_driver_name(vk));
        const char *wsi = getenv("MESA_VK_WSI_DEBUG");
        pb_note(st, "MESA_VK_WSI_DEBUG=%s", wsi ? wsi : "(unset)");
        rc = vk_swapchain_run(vk, 1, w.dpy, w.surf, st, pump_cb, &w);
        vk_destroy(vk);
        wl_close(&w);
        return rc;
    }
    const bool dmabuf = o->path == PATH_WL_DMABUF;
    if (dmabuf && !w.dmabuf) { pb_log("compositor has no zwp_linux_dmabuf_v1 v3+"); wl_close(&w); return 2; }
    if (!dmabuf && !w.shm) { pb_log("compositor has no wl_shm"); wl_close(&w); return 2; }
    struct pb_vk *vk = NULL;
    if (o->render == RENDER_GPU || dmabuf || o->shm_import) {
        if (o->render == RENDER_CPU && dmabuf) pb_fail("wl-dmabuf needs --render gpu");
        vk = vk_create(o, false, false);
        if (!vk) { wl_close(&w); return 2; }
        pb_set_device(vk_device_name(vk), vk_driver_name(vk));
    }
    const uint32_t stride = o->width * 4;
    const uint64_t size = (uint64_t)stride * o->height;
    struct wlbuf bufs[16];
    memset(bufs, 0, sizeof(bufs));
    for (uint32_t i = 0; i < 16; ++i) { bufs[i].fd = -1; bufs[i].t.dmabuf_fd = -1; }
    struct pb_target render = {.dmabuf_fd = -1}, staging = {.dmabuf_fd = -1};
    bool have_render = false, have_staging = false;
    /* Modifier choice for dmabuf. */
    bool use_image = false;
    uint64_t want[64];
    uint32_t nwant = 0;
    uint64_t send_mod = MOD_LINEAR;
    if (dmabuf) {
        if (!strcmp(o->modifier, "linear")) send_mod = MOD_LINEAR;
        else if (!strcmp(o->modifier, "implicit")) send_mod = MOD_INVALID;
        else if (!strcmp(o->modifier, "linear-image")) { use_image = true; want[nwant++] = MOD_LINEAR; }
        else if (!strcmp(o->modifier, "auto")) {
            use_image = true;
            for (uint32_t i = 0; i < w.nmods; ++i) if (w.mods[i] != MOD_INVALID) want[nwant++] = w.mods[i];
            if (!nwant) { pb_note(st, "compositor offers no explicit modifier; using linear buffer"); use_image = false; }
        } else {
            use_image = true;
            want[nwant++] = strtoull(o->modifier, NULL, 0);
        }
        if (use_image && !vk_has_modifiers(vk)) { pb_log("device lacks VK_EXT_image_drm_format_modifier"); rc = 2; goto out; }
        if (!use_image && send_mod == MOD_LINEAR) {
            bool offered = false;
            for (uint32_t i = 0; i < w.nmods; ++i) offered |= w.mods[i] == MOD_LINEAR;
            if (!offered) pb_note(st, "compositor did not offer LINEAR for XRGB8888");
        }
        if (o->render_mem == PLACE_SAME && use_image) pb_fail("--render-mem same needs a linear buffer dmabuf");
    }
    if (vk && o->render_mem != PLACE_SAME) {
        if (!vk_target_alloc(vk, &render, size, stride, o->render_mem, false)) { rc = 2; goto out; }
        have_render = true;
    }
    /* Staging for wl-shm with GPU rendering and no import: the WSI's host image. */
    if (!dmabuf && vk && !o->shm_import && o->render == RENDER_GPU) {
        if (!vk_target_alloc(vk, &staging, size, stride, o->placement == PLACE_VRAM ? PLACE_BAR : o->placement, false) ||
            !staging.map) { pb_log("no host-visible staging"); rc = 2; goto out; }
        have_staging = true;
    }
    for (uint32_t i = 0; i < o->buffers; ++i) {
        struct wlbuf *b = &bufs[i];
        b->st = st;
        b->fd = -1;
        b->t.dmabuf_fd = -1;
        if (!dmabuf) {
            b->size = (size + 4095) & ~4095ull;
            b->fd = make_memfd(b->size);
            if (b->fd < 0) { pb_log("memfd failed errno=%d", errno); rc = 2; goto out; }
            b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
            if (b->map == MAP_FAILED) { pb_log("mmap failed errno=%d", errno); rc = 2; goto out; }
            struct wl_shm_pool *pool = wl_shm_create_pool(w.shm, b->fd, (int32_t)b->size);
            b->b = wl_shm_pool_create_buffer(pool, 0, (int32_t)o->width, (int32_t)o->height, (int32_t)stride,
                                             WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
            if (o->shm_import && !vk_target_import_host(vk, &b->t, b->map, b->size, stride)) { rc = 2; goto out; }
        } else {
            bool ok = use_image ? vk_target_alloc_image(vk, &b->t, o->width, o->height, want, nwant, o->placement)
                                : vk_target_alloc(vk, &b->t, (uint64_t)((stride + 255) & ~255u) * o->height,
                                                  (stride + 255) & ~255u, o->placement, true);
            if (!ok) { rc = 2; goto out; }
            const uint64_t mod = use_image ? b->t.modifier : send_mod;
            struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(w.dmabuf);
            zwp_linux_buffer_params_v1_add_listener(p, &params_listener, &w);
            zwp_linux_buffer_params_v1_add(p, b->t.dmabuf_fd, 0, b->t.offset, b->t.stride, (uint32_t)(mod >> 32),
                                           (uint32_t)mod);
            b->b = zwp_linux_buffer_params_v1_create_immed(p, (int32_t)o->width, (int32_t)o->height, FOURCC_XRGB8888, 0);
            zwp_linux_buffer_params_v1_destroy(p);
            if (i == 0) {
                char m[24], d[64];
                pb_set_buffer_info(b->t.domain, mod_str(mod, m, sizeof(m)));
                pb_note(st, "dmabuf %s stride=%u mem=%s domain=%s", m, b->t.stride,
                        vk_mem_desc(vk, b->t.mtype, d, sizeof(d)), b->t.domain);
            }
        }
        wl_buffer_add_listener(b->b, &buf_listener, b);
    }
    if (wl_display_roundtrip(w.dpy) < 0 || w.params_failed) {
        pb_log("buffer creation failed (display error %d%s)", wl_display_get_error(w.dpy),
               w.params_failed ? ", params failed" : "");
        rc = 2;
        goto out;
    }
    if (vk && have_render) {
        char d[64];
        pb_note(st, "render %s", vk_mem_desc(vk, render.mtype, d, sizeof(d)));
    }
    if (have_staging) {
        char d[64];
        pb_note(st, "staging %s", vk_mem_desc(vk, staging.mtype, d, sizeof(d)));
    }
    if (!wl_toplevel(&w, o)) { rc = 2; goto out; }
    uint32_t dmg[4];
    damage_rect(o, dmg);
    while (frame_due(o, st) && !w.closed) {
        const uint32_t frame = (uint32_t)st->frames;
        if (pump_nonblock(&w) < 0) { pb_note(st, "display error %d", wl_display_get_error(w.dpy)); rc = 1; break; }
        if (o->mode == MODE_FIFO && w.cb_pending) {
            set_wait(WAIT_CALLBACK);
            const double t0 = now_s();
            while (w.cb_pending && wl_display_dispatch(w.dpy) >= 0) {}
            series_add(&st->wait_cb_ms, (now_s() - t0) * 1e3);
        }
        struct wlbuf *b = NULL;
        set_wait(WAIT_BUFFER);
        const double tb = now_s();
        for (;;) {
            for (uint32_t i = 0; i < o->buffers && !b; ++i) if (!bufs[i].busy) b = &bufs[i];
            if (b) break;
            if (wl_display_dispatch(w.dpy) < 0) break;
        }
        series_add(&st->wait_buffer_ms, (now_s() - tb) * 1e3);
        set_wait(WAIT_NONE);
        if (!b) { pb_note(st, "display error %d", wl_display_get_error(w.dpy)); rc = 1; break; }
        /* Content. */
        const void *check = NULL;
        size_t check_stride = stride;
        if (dmabuf) {
            if (!vk_frame(vk, have_render ? &render : &b->t, &b->t, frame, dmg, st, !o->no_fence_wait)) { rc = 1; break; }
            if (b->t.map && !o->no_fence_wait) { check = b->t.map; check_stride = b->t.stride; }
        } else if (o->shm_import) {
            if (!vk_frame(vk, have_render ? &render : &b->t, &b->t, frame, dmg, st, true)) { rc = 1; break; }
            check = b->map;
        } else if (vk) {
            if (!vk_frame(vk, have_render ? &render : &staging, &staging, frame, dmg, st, true)) { rc = 1; break; }
            const double t0 = now_s();
            if (o->damage_full) memcpy(b->map, staging.map, size);
            else {
                for (uint32_t y = dmg[1]; y < dmg[1] + dmg[3]; ++y)
                    memcpy((uint8_t *)b->map + (size_t)y * stride + dmg[0] * 4,
                           (uint8_t *)staging.map + (size_t)y * stride + dmg[0] * 4, (size_t)dmg[2] * 4);
                for (uint32_t k = 0; k < MARKER_ROWS; ++k) {
                    const uint32_t y = marker_row_y(k, o->height, o->cell);
                    memcpy((uint8_t *)b->map + (size_t)y * stride, (uint8_t *)staging.map + (size_t)y * stride,
                           (size_t)stride * o->cell);
                }
            }
            series_add(&st->cpu_copy_ms, (now_s() - t0) * 1e3);
            check = b->map;
        } else {
            const double t0 = now_s();
            cpu_render(b->map, o->width, o->width, o->height, frame, dmg, o->cell);
            series_add(&st->cpu_copy_ms, (now_s() - t0) * 1e3);
            check = b->map;
        }
        if (check && !content_selfcheck(o, check, check_stride, frame)) ++st->content_bad;
        /* Present. */
        set_wait(WAIT_PRESENT);
        const double t0 = now_s();
        wl_surface_attach(w.surf, b->b, 0, 0);
        wl_surface_damage_buffer(w.surf, (int32_t)dmg[0], (int32_t)dmg[1], (int32_t)dmg[2], (int32_t)dmg[3]);
        if (!o->damage_full)
            for (uint32_t k = 0; k < MARKER_ROWS; ++k)
                wl_surface_damage_buffer(w.surf, 0, (int32_t)marker_row_y(k, o->height, o->cell), (int32_t)o->width,
                                         (int32_t)o->cell);
        if (!w.cb_pending) {
            struct wl_callback *cb = wl_surface_frame(w.surf);
            wl_callback_add_listener(cb, &cb_listener, &w);
            w.cb_pending = true;
            w.cb_t = t0;
        }
        b->busy = true;
        b->commit_t = t0;
        wl_surface_commit(w.surf);
        if (wl_display_flush(w.dpy) < 0 && errno != EAGAIN) { pb_note(st, "flush failed errno=%d", errno); rc = 1; break; }
        series_add(&st->present_ms, (now_s() - t0) * 1e3);
        set_wait(WAIT_NONE);
        st->bytes += size;
        frame_presented(o, st);
        pace(o, st);
    }
    if (vk) vk_wait_idle_frame(vk, NULL);
    wl_display_roundtrip(w.dpy);
out:
    for (uint32_t i = 0; i < o->buffers; ++i) {
        struct wlbuf *b = &bufs[i];
        if (b->b) wl_buffer_destroy(b->b);
        if (vk && (b->t.vk_buffer || b->t.vk_image)) vk_target_free(vk, &b->t);
        if (b->map && b->map != MAP_FAILED) munmap(b->map, b->size);
        if (b->fd >= 0) close(b->fd);
    }
    if (have_render) vk_target_free(vk, &render);
    if (have_staging) vk_target_free(vk, &staging);
    if (vk) vk_destroy(vk);
    wl_close(&w);
    return rc;
}
