// X11 paths: chunked PutImage (Mesa sw WSI equivalent), PutImage into a pixmap + CopyArea, and a real
// VkSwapchain on xcb. A second connection samples the window with GetImage to detect torn frames.
#include "pb.h"
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>

struct x11 {
    xcb_connection_t *c;
    xcb_screen_t *scr;
    xcb_window_t win;
    xcb_pixmap_t pix;
    xcb_gcontext_t gc;
    uint32_t maxreq; /* bytes */
};

static xcb_screen_t *screen_of(xcb_connection_t *c, int n)
{
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (; it.rem; --n, xcb_screen_next(&it)) if (n == 0) return it.data;
    return NULL;
}

static void drain(void *ctx)
{
    struct x11 *x = ctx;
    xcb_generic_event_t *e;
    while ((e = xcb_poll_for_event(x->c))) free(e);
}

static bool x11_open(struct x11 *x, const struct pb_opts *o, struct pb_stats *st)
{
    int sn = 0;
    x->c = xcb_connect(NULL, &sn);
    if (xcb_connection_has_error(x->c)) { pb_log("cannot connect to X display '%s'", getenv("DISPLAY")); return false; }
    x->scr = screen_of(x->c, sn);
    if (x->scr->root_depth != 24) pb_note(st, "root depth %u", x->scr->root_depth);
    xcb_prefetch_maximum_request_length(x->c);
    x->win = xcb_generate_id(x->c);
    const uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    const uint32_t vals[] = {x->scr->black_pixel, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY};
    xcb_create_window(x->c, XCB_COPY_FROM_PARENT, x->win, x->scr->root, 0, 0, (uint16_t)o->width,
                      (uint16_t)o->height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, x->scr->root_visual, mask, vals);
    const char *title = "brook-presentbench";
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, strlen(title),
                        title);
    const char cls[] = "presentbench\0Presentbench";
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof(cls),
                        cls);
    x->gc = xcb_generate_id(x->c);
    xcb_create_gc(x->c, x->gc, x->win, 0, NULL);
    if (o->path == PATH_X11_ATOMIC) {
        x->pix = xcb_generate_id(x->c);
        xcb_create_pixmap(x->c, x->scr->root_depth, x->pix, x->win, (uint16_t)o->width, (uint16_t)o->height);
    }
    xcb_map_window(x->c, x->win);
    xcb_flush(x->c);
    x->maxreq = xcb_get_maximum_request_length(x->c) * 4u;
    /* Wait for the map (brook-xwm or no WM), at most 5 s. */
    const double t0 = now_s();
    bool mapped = false;
    while (!mapped && now_s() - t0 < 5) {
        xcb_generic_event_t *e = xcb_poll_for_event(x->c);
        if (!e) {
            struct pollfd p = {xcb_get_file_descriptor(x->c), POLLIN, 0};
            poll(&p, 1, 50);
            continue;
        }
        const uint8_t t = e->response_type & 0x7f;
        if (t == XCB_MAP_NOTIFY || t == XCB_EXPOSE) mapped = true;
        free(e);
    }
    if (!mapped) pb_note(st, "no MapNotify/Expose within 5 s");
    return true;
}

static void x11_close(struct x11 *x)
{
    if (!x->c) return;
    if (x->pix) xcb_free_pixmap(x->c, x->pix);
    xcb_destroy_window(x->c, x->win);
    xcb_flush(x->c);
    xcb_disconnect(x->c);
}

/* ---- tear monitor ---- */
struct monitor {
    pthread_t th;
    _Atomic bool stop;
    xcb_window_t win;
    struct pb_stats *st;
    const struct pb_opts *o;
};

static void *monitor_main(void *arg)
{
    struct monitor *m = arg;
    const struct pb_opts *o = m->o;
    struct pb_stats *st = m->st;
    pthread_setname_np(pthread_self(), "pb-tearmon");
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) { pb_log("tear monitor: no second X connection"); return NULL; }
    const uint32_t sw = 33 * o->cell; /* covers the left marker block of every marker row */
    const double period = 1.0 / o->tear_hz;
    double next = now_s();
    int64_t prev_lo = -2;
    size_t ex = 0;
    uint64_t rng = 0x9e3779b97f4a7c15ull ^ (uint64_t)(now_s() * 1e9);
    while (!atomic_load(&m->stop)) {
        /* Jitter the period (0.5-1.5x) so sampling cannot phase-lock to a paced frame rate. */
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        next += period * (0.5 + (double)(rng >> 11) / (double)(1ull << 53));
        const double t = now_s();
        if (next > t) {
            const double d = next - t;
            struct timespec ts = {(time_t)d, (long)((d - (double)(time_t)d) * 1e9)};
            nanosleep(&ts, NULL);
        } else {
            next = t;
        }
        if (atomic_load(&m->stop)) break;
        if (st->frames < 2) continue;
        xcb_get_image_cookie_t ck = xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, m->win, 0, 0, (uint16_t)sw,
                                                  (uint16_t)o->height, ~0u);
        xcb_generic_error_t *err = NULL;
        xcb_get_image_reply_t *r = xcb_get_image_reply(c, ck, &err);
        if (!r) { free(err); continue; }
        const uint8_t *data = xcb_get_image_data(r);
        const size_t len = (size_t)xcb_get_image_data_length(r);
        if (len >= (size_t)sw * 4 * o->height) {
            int64_t fr[2 * MARKER_ROWS], lo, hi;
            marker_decode(data, (size_t)sw * 4, sw, o->height, o->cell, false, fr);
            const int cls = marker_classify(fr, MARKER_ROWS, &lo, &hi);
            atomic_fetch_add(&st->tear_samples, 1);
            if (cls == 2) atomic_fetch_add(&st->tear_unreadable, 1);
            else if (cls == 1) {
                atomic_fetch_add(&st->tear_torn, 1);
                if (ex + 40 < sizeof(st->tear_examples)) {
                    ex += (size_t)snprintf(st->tear_examples + ex, sizeof(st->tear_examples) - ex, "%s[", ex ? " " : "");
                    for (int k = 0; k < MARKER_ROWS; ++k)
                        ex += (size_t)snprintf(st->tear_examples + ex, sizeof(st->tear_examples) - ex, "%s%lld",
                                               k ? "," : "", (long long)fr[k]);
                    ex += (size_t)snprintf(st->tear_examples + ex, sizeof(st->tear_examples) - ex, "]");
                }
            } else if (lo == prev_lo) {
                atomic_fetch_add(&st->tear_stale, 1);
            }
            if (cls == 0) prev_lo = lo;
        }
        free(r);
    }
    struct timespec cpu;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    st->cpu_monitor_s = (double)cpu.tv_sec + cpu.tv_nsec * 1e-9;
    xcb_disconnect(c);
    return NULL;
}

static void monitor_start(struct monitor *m, const struct pb_opts *o, struct pb_stats *st, xcb_window_t win)
{
    memset(m, 0, sizeof(*m));
    m->o = o;
    m->st = st;
    m->win = win;
    if (o->tear_hz > 0) pthread_create(&m->th, NULL, monitor_main, m);
}

static void monitor_stop(struct monitor *m)
{
    if (m->o->tear_hz <= 0) return;
    atomic_store(&m->stop, true);
    pthread_join(m->th, NULL);
}

/* ---- PutImage ---- */
static void put_rect(struct x11 *x, const struct pb_opts *o, struct pb_stats *st, xcb_drawable_t dst,
                     const uint8_t *src, uint32_t stride, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
                     uint8_t **pack, size_t *pack_cap)
{
    const uint32_t hdr = 28; /* sizeof(xcb_put_image_request_t) */
    const uint32_t row = rw * 4;
    if (!rw || !rh) return;
    uint32_t rows;
    if (o->putimage_rows && rw != o->width) rows = 1;
    else if (o->chunk_rows) rows = o->chunk_rows;
    else rows = x->maxreq > hdr + row ? (x->maxreq - hdr) / row : 1;
    if (rows > rh) rows = rh;
    if ((uint64_t)rows * row + hdr > x->maxreq) {
        rows = (x->maxreq - hdr) / row;
        if (!rows) pb_fail("a row (%u bytes) exceeds the maximum request length %u", row, x->maxreq);
    }
    for (uint32_t y = 0; y < rh; y += rows) {
        const uint32_t n = y + rows > rh ? rh - y : rows;
        const uint8_t *data = src + (size_t)(ry + y) * stride + (size_t)rx * 4;
        if (rw * 4 != stride && n > 1) { /* sub-rectangle: pack rows */
            const size_t need = (size_t)n * row;
            if (*pack_cap < need) { *pack = realloc(*pack, need); *pack_cap = need; }
            const double t0 = now_s();
            for (uint32_t i = 0; i < n; ++i) memcpy(*pack + (size_t)i * row, data + (size_t)i * stride, row);
            series_add(&st->cpu_copy_ms, (now_s() - t0) * 1e3);
            data = *pack;
        }
        xcb_put_image(x->c, XCB_IMAGE_FORMAT_Z_PIXMAP, dst, x->gc, (uint16_t)rw, (uint16_t)n, (int16_t)(rx),
                      (int16_t)(ry + y), 0, x->scr->root_depth, n * row, data);
        ++st->chunks;
        st->bytes += (uint64_t)n * row;
        if (o->chunk_delay_us && y + n < rh) {
            xcb_flush(x->c);
            usleep(o->chunk_delay_us);
        }
    }
}

static int run_putimage(struct x11 *x, const struct pb_opts *o, struct pb_stats *st)
{
    const uint32_t stride = o->width * 4;
    const uint64_t size = (uint64_t)stride * o->height;
    struct pb_vk *vk = NULL;
    struct pb_target staging = {.dmabuf_fd = -1}, render = {.dmabuf_fd = -1};
    uint8_t *cpu = NULL;
    if (o->render == RENDER_GPU) {
        vk = vk_create(o, false, false);
        if (!vk) return 2;
        extern void pb_set_device(const char *, const char *);
        pb_set_device(vk_device_name(vk), vk_driver_name(vk));
        if (!vk_target_alloc(vk, &staging, size, stride, o->placement == PLACE_VRAM ? PLACE_BAR : o->placement, false) ||
            !staging.map) { pb_log("no host-visible staging for placement"); vk_destroy(vk); return 2; }
        if (o->render_mem != PLACE_SAME && !vk_target_alloc(vk, &render, size, stride, o->render_mem, false)) {
            vk_destroy(vk);
            return 2;
        }
        char d1[64], d2[64];
        pb_note(st, "staging %s render %s", vk_mem_desc(vk, staging.mtype, d1, sizeof(d1)),
                o->render_mem == PLACE_SAME ? "same" : vk_mem_desc(vk, render.mtype, d2, sizeof(d2)));
    } else {
        cpu = aligned_alloc(4096, (size + 4095) & ~4095ull);
        memset(cpu, 0, size);
    }
    pb_note(st, "max request %u bytes", x->maxreq);
    uint32_t d[4];
    damage_rect(o, d);
    uint8_t *pack = NULL;
    size_t pack_cap = 0;
    const xcb_drawable_t dst = o->path == PATH_X11_ATOMIC ? x->pix : x->win;
    while (frame_due(o, st)) {
        const uint32_t frame = (uint32_t)st->frames;
        const uint8_t *src;
        if (vk) {
            if (!vk_frame(vk, o->render_mem == PLACE_SAME ? &staging : &render, &staging, frame, d, st, true)) break;
            src = staging.map;
        } else {
            const double t0 = now_s();
            cpu_render((uint32_t *)cpu, o->width, o->width, o->height, frame, d, o->cell);
            series_add(&st->cpu_copy_ms, (now_s() - t0) * 1e3);
            src = cpu;
        }
        if (!content_selfcheck(o, src, stride, frame)) ++st->content_bad;
        set_wait(WAIT_PRESENT);
        const double t0 = now_s();
        put_rect(x, o, st, dst, src, stride, d[0], d[1], d[2], d[3], &pack, &pack_cap);
        if (!o->damage_full) /* the markers are always redrawn */
            for (uint32_t k = 0; k < MARKER_ROWS; ++k)
                put_rect(x, o, st, dst, src, stride, 0, marker_row_y(k, o->height, o->cell), o->width, o->cell, &pack,
                         &pack_cap);
        if (dst == x->pix) {
            if (o->damage_full)
                xcb_copy_area(x->c, x->pix, x->win, x->gc, 0, 0, 0, 0, (uint16_t)o->width, (uint16_t)o->height);
            else {
                xcb_copy_area(x->c, x->pix, x->win, x->gc, (int16_t)d[0], (int16_t)d[1], (int16_t)d[0],
                              (int16_t)d[1], (uint16_t)d[2], (uint16_t)d[3]);
                for (uint32_t k = 0; k < MARKER_ROWS; ++k) {
                    const int16_t y = (int16_t)marker_row_y(k, o->height, o->cell);
                    xcb_copy_area(x->c, x->pix, x->win, x->gc, 0, y, 0, y, (uint16_t)o->width, (uint16_t)o->cell);
                }
            }
        }
        xcb_flush(x->c);
        series_add(&st->present_ms, (now_s() - t0) * 1e3);
        if (xcb_connection_has_error(x->c)) { pb_note(st, "X connection error %d", xcb_connection_has_error(x->c)); break; }
        if (o->x11_sync) {
            set_wait(WAIT_X11_SYNC);
            const double t1 = now_s();
            free(xcb_get_input_focus_reply(x->c, xcb_get_input_focus(x->c), NULL));
            series_add(&st->sync_ms, (now_s() - t1) * 1e3);
        }
        set_wait(WAIT_NONE);
        frame_presented(o, st);
        drain(x);
        pace(o, st);
    }
    /* Make sure the server has consumed everything before the monitor stops. */
    free(xcb_get_input_focus_reply(x->c, xcb_get_input_focus(x->c), NULL));
    free(pack);
    free(cpu);
    if (vk) {
        vk_target_free(vk, &staging);
        if (o->render_mem != PLACE_SAME) vk_target_free(vk, &render);
        vk_destroy(vk);
    }
    return 0;
}

int run_x11(const struct pb_opts *o, struct pb_stats *st)
{
    struct x11 x = {0};
    if (!x11_open(&x, o, st)) return 2;
    struct monitor m;
    monitor_start(&m, o, st, x.win);
    int rc;
    if (o->path == PATH_X11_VK) {
        struct pb_vk *vk = vk_create(o, true, false);
        if (!vk) { rc = 2; goto out; }
        extern void pb_set_device(const char *, const char *);
        pb_set_device(vk_device_name(vk), vk_driver_name(vk));
        const char *wsi = getenv("MESA_VK_WSI_DEBUG");
        pb_note(st, "MESA_VK_WSI_DEBUG=%s", wsi ? wsi : "(unset)");
        rc = vk_swapchain_run(vk, 0, x.c, (void *)(uintptr_t)x.win, st, drain, &x);
        free(xcb_get_input_focus_reply(x.c, xcb_get_input_focus(x.c), NULL));
        vk_destroy(vk);
    } else {
        rc = run_putimage(&x, o, st);
    }
out:
    monitor_stop(&m);
    x11_close(&x);
    return rc;
}
