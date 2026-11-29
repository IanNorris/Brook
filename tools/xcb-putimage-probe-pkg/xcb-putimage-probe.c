// Times large PutImage requests to the X server the way Mesa's X11 software
// WSI presents a frame: one 3840x2160x32 ZPixmap PutImage per frame (split
// at the server's maximum request length, as Mesa does), then a round trip.
// Phase "pixmap" targets an offscreen pixmap (transport + server copy only);
// phase "window" targets a mapped window. Prints one PUTIMAGE line per phase.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/xcb.h>

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int run(xcb_connection_t *c, xcb_drawable_t target, xcb_gcontext_t gc, const char *name,
               uint32_t width, uint32_t height, int frames, uint8_t depth)
{
    const uint32_t stride = width * 4;
    uint8_t *pixels = malloc((size_t)stride * height);
    const uint64_t max_bytes = (uint64_t)xcb_get_maximum_request_length(c) * 4;
    uint32_t rows = (uint32_t)((max_bytes - 64) / stride);
    if (rows > height) rows = height;
    if (!rows) { printf("PUTIMAGE phase=%s error=max-request-too-small max=%llu\n", name, (unsigned long long)max_bytes); return 1; }
    int requests = 0;
    // One warm-up frame, then the timed ones.
    double start = 0;
    for (int f = -1; f < frames; ++f) {
        if (f == 0) start = now_s();
        memset(pixels, 0x20 + (f & 0x3f), (size_t)stride * height);
        for (uint32_t y = 0; y < height; y += rows) {
            const uint32_t h = y + rows > height ? height - y : rows;
            xcb_put_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, target, gc, (uint16_t)width, (uint16_t)h, 0, (int16_t)y,
                          0, depth, h * stride, pixels + (size_t)y * stride);
            if (f >= 0) ++requests;
        }
        free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
        if (xcb_connection_has_error(c)) { printf("PUTIMAGE phase=%s error=connection\n", name); return 1; }
    }
    const double elapsed = now_s() - start;
    printf("PUTIMAGE phase=%s size=%ux%u frames=%d requests_per_frame=%.1f max_request_bytes=%llu seconds=%.3f fps=%.1f MBps=%.0f\n",
           name, width, height, frames, (double)requests / frames, (unsigned long long)max_bytes, elapsed,
           frames / elapsed, (double)stride * height * frames / 1e6 / elapsed);
    fflush(stdout);
    free(pixels);
    return 0;
}

int main(int argc, char **argv)
{
    int frames = argc > 1 ? atoi(argv[1]) : 30;
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) { puts("PUTIMAGE error=connect"); return 1; }
    xcb_prefetch_maximum_request_length(c);
    const xcb_setup_t *setup = xcb_get_setup(c);
    xcb_screen_t *screen = xcb_setup_roots_iterator(setup).data;
    const uint32_t width = 3840, height = 2160;
    xcb_pixmap_t pixmap = xcb_generate_id(c);
    xcb_create_pixmap(c, screen->root_depth, pixmap, screen->root, width, height);
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, pixmap, 0, NULL);
    int failed = run(c, pixmap, gc, "pixmap", width, height, frames, screen->root_depth);
    xcb_window_t window = xcb_generate_id(c);
    uint32_t values[] = {screen->black_pixel};
    xcb_create_window(c, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 1280, 720, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_BACK_PIXEL, values);
    const char *title = "xcb-putimage-probe";
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, strlen(title), title);
    xcb_map_window(c, window);
    xcb_flush(c);
    struct timespec pause = {1, 0}; nanosleep(&pause, NULL);
    failed |= run(c, window, gc, "window-1280x720", 1280, 720, frames, screen->root_depth);
    failed |= run(c, window, gc, "window-4k-clipped", width, height, frames, screen->root_depth);
    puts(failed ? "PUTIMAGE_FAIL" : "PUTIMAGE_DONE");
    xcb_disconnect(c);
    return failed;
}
