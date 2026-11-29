// brook-presentbench: shared declarations.
#ifndef PB_H
#define PB_H

#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum pb_path { PATH_X11_PUTIMAGE, PATH_X11_ATOMIC, PATH_X11_VK, PATH_WL_SHM, PATH_WL_DMABUF, PATH_WL_VK, PATH_COUNT };
enum pb_mode { MODE_FIFO, MODE_MAILBOX, MODE_IMMEDIATE };
/* Where a buffer lives. "same" (render-mem only): the shader writes the present buffer itself. */
enum pb_place { PLACE_SAME, PLACE_VRAM, PLACE_GART, PLACE_HOST, PLACE_BAR };
enum pb_render { RENDER_GPU, RENDER_CPU };
/* What the main loop is blocked on; printed by the stall watchdog. */
enum pb_wait { WAIT_NONE, WAIT_BUFFER, WAIT_CALLBACK, WAIT_ACQUIRE, WAIT_PRESENT, WAIT_GPU, WAIT_X11_SYNC, WAIT_PACING,
               WAIT_SETUP };

struct pb_opts {
    enum pb_path path;
    uint32_t width, height;
    uint32_t buffers;
    enum pb_mode mode;
    enum pb_place render_mem;   /* where the content shader writes */
    enum pb_place placement;    /* dmabuf placement / CPU-path staging */
    enum pb_render render;
    int large_va;               /* -1 leave env alone, 0/1 set NVK_BROOK_LARGE_VA */
    bool damage_full;
    uint32_t damage[4];         /* x, y, w, h when partial */
    double fps;                 /* 0 = as fast as possible */
    double duration;            /* seconds */
    uint64_t frames;            /* 0 = by duration */
    double warmup;              /* seconds excluded from interval stats */
    double stall_s;
    int loop;
    /* X11 */
    uint32_t chunk_rows;        /* 0 = derive from the maximum request length */
    uint32_t chunk_delay_us;
    bool x11_sync;              /* GetInputFocus round trip after each frame (Brook wait patch) */
    bool putimage_rows;         /* partial damage: one PutImage per row, as Mesa's sw WSI */
    double tear_hz;             /* GetImage monitor rate, 0 = off */
    /* Wayland */
    const char *modifier;       /* linear | implicit | auto | 0x... */
    bool shm_import;            /* VK_EXT_external_memory_host on the wl_shm buffers */
    bool fullscreen;
    bool no_fence_wait;         /* dmabuf: commit without waiting for the GPU */
    /* GPU */
    int device_index;
    uint32_t gpu_work;          /* extra ALU iterations per pixel */
    uint32_t cell;              /* marker cell size in pixels */
    bool timestamps;
    const char *wsi_debug;      /* MESA_VK_WSI_DEBUG for the *-vk paths (NULL = inherit) */
    /* output */
    const char *label;
    const char *json_out;
    const char *status_file;    /* waylandd status file; NULL = autodetect */
    const char *out_dir;
    const char *hook_before, *hook_after;
    bool verbose;
    bool quiet;
};

/* Interval and time accumulators. */
struct pb_series { double *v; size_t n, cap; };
void series_add(struct pb_series *s, double v);
void series_free(struct pb_series *s);
double series_pct(struct pb_series *s, double pct); /* sorts in place */
double series_sum(const struct pb_series *s);
double series_max(const struct pb_series *s);

struct pb_stats {
    uint64_t frames;
    uint64_t warm_frames;
    double t_start, t_end;           /* seconds, monotonic */
    struct pb_series interval_ms;    /* present-to-present after warmup */
    struct pb_series wait_buffer_ms; /* wl: waiting for a released buffer; vk: acquire */
    struct pb_series wait_cb_ms;     /* wl: waiting for the frame callback */
    struct pb_series present_ms;     /* time inside the present call(s) */
    struct pb_series gpu_ms;         /* host wait for the render/copy fence */
    struct pb_series cpu_copy_ms;    /* CPU copies done by the client */
    struct pb_series sync_ms;        /* x11 round trip */
    struct pb_series gpu_render_us, gpu_copy_us; /* timestamps */
    struct pb_series cb_latency_ms;  /* commit -> frame done (wl) */
    struct pb_series release_ms;     /* commit -> wl_buffer.release (wl) */
    uint64_t content_bad;            /* self-check of rendered markers failed */
    uint64_t chunks;                 /* PutImage requests */
    uint64_t bytes;                  /* bytes handed to the server/compositor */
    /* tear monitor */
    _Atomic uint64_t tear_samples, tear_torn, tear_unreadable, tear_stale;
    char tear_examples[512];
    double cpu_proc_s, cpu_main_s, cpu_monitor_s;
    char note[1024];
};

/* Global progress, read by the watchdog. */
extern _Atomic uint64_t g_progress;
extern _Atomic int g_wait;
extern struct pb_opts g_opt;
extern const char *g_path_names[PATH_COUNT];

double now_s(void);
void pb_fail(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void pb_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pb_note(struct pb_stats *st, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void set_wait(enum pb_wait w) { atomic_store_explicit(&g_wait, w, memory_order_relaxed); }

/* Markers: content.comp and marker.c share this layout. */
enum { MARKER_BITS = 32, MARKER_ROWS = 5 };
uint32_t marker_word(uint32_t frame);
bool marker_check(uint32_t word, uint32_t *frame);
uint32_t marker_row_y(uint32_t k, uint32_t height, uint32_t cell);
uint32_t marker_left_x(uint32_t cell);
uint32_t marker_right_x(uint32_t width, uint32_t cell); /* 0 when the frame is too narrow */
/* Decode the markers of a BGRX/XRGB8888 image. frames[k] = frame or -1 (unreadable). Returns valid count. */
int marker_decode(const uint8_t *px, size_t stride, uint32_t w, uint32_t h, uint32_t cell, bool right,
                  int64_t frames[2 * MARKER_ROWS]);
/* CPU reference renderer, same output as content.comp. */
void cpu_render(uint32_t *dst, uint32_t stride_px, uint32_t w, uint32_t h, uint32_t frame, const uint32_t damage[4],
                uint32_t cell);
/* Classify a decoded sample: 0 = consistent, 1 = torn, 2 = unreadable. */
int marker_classify(const int64_t *frames, int n, int64_t *lo, int64_t *hi);

/* Vulkan side (vk.c). */
struct pb_vk;
struct pb_target {
    void *vk_buffer;   /* VkBuffer */
    void *vk_memory;
    void *desc;        /* descriptor set bound to this buffer */
    void *map;         /* CPU pointer if host-visible */
    uint64_t size;
    uint32_t stride;   /* bytes */
    uint32_t mtype;
    int dmabuf_fd;
    /* image dmabufs (modifier path) */
    void *vk_image;
    uint64_t modifier;
    uint32_t offset;
    char domain[48];   /* GEM domain report if known */
};
struct pb_vk *vk_create(const struct pb_opts *o, bool want_x11_surface, bool want_wl_surface);
void vk_destroy(struct pb_vk *vk);
const char *vk_device_name(struct pb_vk *vk);
const char *vk_driver_name(struct pb_vk *vk);
bool vk_has_dmabuf(struct pb_vk *vk);
bool vk_has_modifiers(struct pb_vk *vk);
bool vk_has_host_import(struct pb_vk *vk);
/* Allocate a plain buffer: host-visible staging or render target. */
bool vk_target_alloc(struct pb_vk *vk, struct pb_target *t, uint64_t size, uint32_t stride, enum pb_place place,
                     bool dmabuf);
/* Wrap host memory (wl_shm) as a buffer via VK_EXT_external_memory_host. */
bool vk_target_import_host(struct pb_vk *vk, struct pb_target *t, void *ptr, uint64_t size, uint32_t stride);
/* Allocate an exported dmabuf image with one of the given modifiers. */
bool vk_target_alloc_image(struct pb_vk *vk, struct pb_target *t, uint32_t w, uint32_t h, const uint64_t *mods,
                           uint32_t nmods, enum pb_place place);
void vk_target_free(struct pb_vk *vk, struct pb_target *t);
/* Render frame into `render`, then copy into `dst` if dst != render (buffer or image). Waits for the GPU. */
bool vk_frame(struct pb_vk *vk, struct pb_target *render, struct pb_target *dst, uint32_t frame,
              const uint32_t damage[4], struct pb_stats *st, bool wait);
bool vk_wait_idle_frame(struct pb_vk *vk, struct pb_stats *st);
const char *vk_mem_desc(struct pb_vk *vk, uint32_t mtype, char *buf, size_t n);
/* Swapchain paths. surface_kind 0 = xcb (conn, window), 1 = wayland (display, surface). */
int vk_swapchain_run(struct pb_vk *vk, int surface_kind, void *a, void *b, struct pb_stats *st,
                     void (*pump)(void *ctx), void *pump_ctx);

void pb_set_device(const char *name, const char *driver);
void pb_set_buffer_info(const char *domain, const char *modifier);

/* Paths. */
int run_x11(const struct pb_opts *o, struct pb_stats *st);
int run_wl(const struct pb_opts *o, struct pb_stats *st);

/* Main-loop helpers in main.c. */
bool frame_due(const struct pb_opts *o, struct pb_stats *st);   /* false when the run is over */
void frame_presented(const struct pb_opts *o, struct pb_stats *st); /* record a present */
void pace(const struct pb_opts *o, struct pb_stats *st);
void damage_rect(const struct pb_opts *o, uint32_t out[4]);
bool content_selfcheck(const struct pb_opts *o, const void *px, size_t stride, uint32_t frame);
#endif
