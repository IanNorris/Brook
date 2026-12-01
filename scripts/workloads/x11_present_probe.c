/* Verify PresentPixmap completion and pixmap release using ordinary X pixmaps.
 * Use the same libxcb special-event wait as Mesa X11 WSI. No DRI3 is needed. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/present.h>
#include <xcb/xcb.h>

enum { Width = 128, Height = 96, Frames = 13 };

struct frame {
    xcb_pixmap_t pixmap;
    uint64_t target;
    bool complete;
    bool idle;
};

static void fail(const char *reason)
{
    fprintf(stderr, "X11_PRESENT_FAIL %s\n", reason);
    exit(1);
}

static void timeout(int signal_number)
{
    (void)signal_number;
    static const char message[] = "X11_PRESENT_FAIL timed out waiting for server or Present events\n";
    (void)write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(124);
}

static void check(xcb_connection_t *c, xcb_void_cookie_t cookie, const char *request)
{
    xcb_generic_error_t *error = xcb_request_check(c, cookie);
    if (error) {
        fprintf(stderr, "X11_PRESENT_FAIL %s X error %u (major %u minor %u)\n",
                request, error->error_code, error->major_code, error->minor_code);
        free(error);
        exit(1);
    }
    if (xcb_connection_has_error(c))
        fail("connection lost");
}

static xcb_generic_event_t *next_present(xcb_connection_t *c,
                                          xcb_special_event_t *queue,
                                          bool poll_mode)
{
    if (!poll_mode) return xcb_wait_for_special_event(c, queue);
    struct pollfd fd = {xcb_get_file_descriptor(c), POLLIN, 0};
    xcb_generic_event_t *event;
    while (!(event = xcb_poll_for_special_event(c, queue))) {
        if (xcb_connection_has_error(c)) return NULL;
        int count = poll(&fd, 1, 1000);
        if (count < 0 && errno != EINTR) fail("poll");
        if (count > 0 && (fd.revents & (POLLERR | POLLHUP | POLLNVAL)))
            fail("X socket closed");
    }
    return event;
}

int main(int argc, char **argv)
{
    const bool poll_mode = argc == 2 && !strcmp(argv[1], "--poll");
    if (argc != 1 && !poll_mode) {
        fprintf(stderr, "usage: %s [--poll]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    const struct sigaction deadline = {.sa_handler = timeout};
    if (sigaction(SIGALRM, &deadline, NULL))
        fail("sigaction");
    alarm(30);

    int screen_index = 0;
    xcb_connection_t *c;
    const struct timespec retry = {.tv_nsec = 50000000};
    for (unsigned attempt = 0;; ++attempt) {
        c = xcb_connect(NULL, &screen_index);
        if (!xcb_connection_has_error(c)) break;
        if (attempt == 399) fail("could not connect to DISPLAY");
        xcb_disconnect(c);
        nanosleep(&retry, NULL);
    }

    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_present_id);
    if (!ext || !ext->present) fail("Present extension is missing");

    xcb_screen_iterator_t screen = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < screen_index && screen.rem; ++i) xcb_screen_next(&screen);
    if (!screen.rem) fail("invalid X screen");
    const uint8_t depth = screen.data->root_depth;
    xcb_format_iterator_t format = xcb_setup_pixmap_formats_iterator(xcb_get_setup(c));
    while (format.rem && format.data->depth != depth) xcb_format_next(&format);
    if (!format.rem || format.data->bits_per_pixel != 32)
        fail("expected a 32-bit storage format for the root depth");

    const xcb_window_t window = xcb_generate_id(c);
    const uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    check(c, xcb_create_window_checked(c, depth, window, screen.data->root,
                                        0, 0, Width, Height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                                        screen.data->root_visual, XCB_CW_EVENT_MASK, &mask), "CreateWindow");
    const xcb_present_event_t identity = xcb_generate_id(c);
    xcb_special_event_t *queue = xcb_register_for_special_xge(c, &xcb_present_id, identity, NULL);
    if (!queue) fail("special-event registration");
    const uint32_t events = XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY | XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY;
    check(c, xcb_present_select_input_checked(c, identity, window, events), "PresentSelectInput");
    check(c, xcb_map_window_checked(c, window), "MapWindow");
    for (;;) {
        xcb_generic_event_t *event = xcb_wait_for_event(c);
        if (!event) fail("connection closed before map");
        bool mapped = (event->response_type & 127) == XCB_MAP_NOTIFY &&
                      ((xcb_map_notify_event_t *)event)->window == window;
        free(event);
        if (mapped) break;
    }
    fprintf(stdout, "X11_PRESENT_MAPPED window=%" PRIu32 " wait=%s\n",
            window, poll_mode ? "poll" : "special");

    const uint32_t clock_serial = 1000;
    check(c, xcb_present_notify_msc_checked(c, window, clock_serial, 0, 0, 0), "PresentNotifyMSC");
    xcb_generic_event_t *event = next_present(c, queue, poll_mode);
    if (!event) fail("missing NotifyMSC response");
    xcb_present_complete_notify_event_t *clock = (xcb_present_complete_notify_event_t *)event;
    if (clock->event_type != XCB_PRESENT_COMPLETE_NOTIFY || clock->kind != XCB_PRESENT_COMPLETE_KIND_NOTIFY_MSC ||
        clock->event != identity || clock->serial != clock_serial || clock->window != window)
        fail("invalid NotifyMSC response");
    const uint64_t starting_msc = clock->msc;
    free(event);

    struct frame frames[Frames] = {0};
    const xcb_gcontext_t gc = xcb_generate_id(c);
    check(c, xcb_create_gc_checked(c, gc, window, 0, NULL), "CreateGC");
    uint32_t pixels[Width * Height];
    for (uint32_t i = 0; i < Frames; ++i) {
        frames[i].pixmap = xcb_generate_id(c);
        check(c, xcb_create_pixmap_checked(c, depth, frames[i].pixmap, window, Width, Height),
              "CreatePixmap");
        for (uint32_t pos = 0; pos < Width * Height; ++pos)
            pixels[pos] = UINT32_C(0xff000000) | ((i + 1) * UINT32_C(0x00112233)) | (pos & 255);
        check(c, xcb_put_image_checked(c, XCB_IMAGE_FORMAT_Z_PIXMAP, frames[i].pixmap, gc,
                                       Width, Height, 0, 0, 0, depth, sizeof(pixels),
                                       (const uint8_t *)pixels), "PutImage");
    }
    /* Queue future MSCs together, with a final replacement pixmap to release
     * the previous one even when the server keeps the latest pixmap pinned. */
    xcb_void_cookie_t submitted[Frames];
    for (uint32_t i = 0; i < Frames; ++i) {
        frames[i].target = starting_msc + 15 + i;
        submitted[i] = xcb_present_pixmap_checked(c, window, frames[i].pixmap,
                                                   i + 1, 0, 0, 0, 0, 0, 0, 0,
                                                   XCB_PRESENT_OPTION_COPY, frames[i].target,
                                                   0, 0, 0, NULL);
    }
    if (xcb_flush(c) <= 0) fail("Present flush");
    for (uint32_t i = 0; i < Frames; ++i) check(c, submitted[i], "PresentPixmap");

    uint32_t completed = 0, idled = 0, copied = 0;
    uint64_t last_msc = starting_msc;
    while (completed < Frames || idled < Frames - 1) {
        event = next_present(c, queue, poll_mode);
        if (!event) fail("connection closed during Present");
        const xcb_present_generic_event_t *generic = (const xcb_present_generic_event_t *)event;
        if (generic->event != identity) fail("event belongs to another subscription");
        if (generic->evtype == XCB_PRESENT_COMPLETE_NOTIFY) {
            const xcb_present_complete_notify_event_t *completion = (const xcb_present_complete_notify_event_t *)event;
            uint32_t serial = completion->serial;
            if (!serial || serial > Frames || completion->window != window ||
                completion->kind != XCB_PRESENT_COMPLETE_KIND_PIXMAP)
                fail("unexpected CompleteNotify");
            struct frame *frame = &frames[serial - 1];
            if (frame->complete || completion->msc < frame->target || completion->msc < last_msc)
                fail("duplicate or early CompleteNotify");
            frame->complete = true;
            last_msc = completion->msc;
            ++completed;
            if (completion->mode == XCB_PRESENT_COMPLETE_MODE_COPY) ++copied;
            fprintf(stdout, "X11_PRESENT_COMPLETE serial=%" PRIu32 " msc=%" PRIu64 " mode=%u\n",
                    serial, completion->msc, completion->mode);
        } else if (generic->evtype == XCB_PRESENT_IDLE_NOTIFY) {
            const xcb_present_idle_notify_event_t *idle = (const xcb_present_idle_notify_event_t *)event;
            uint32_t serial = idle->serial;
            if (!serial || serial > Frames || idle->window != window)
                fail("unexpected IdleNotify");
            struct frame *frame = &frames[serial - 1];
            if (frame->idle || idle->pixmap != frame->pixmap)
                fail("duplicate IdleNotify or wrong pixmap");
            frame->idle = true;
            if (serial != Frames) ++idled;
            fprintf(stdout, "X11_PRESENT_IDLE serial=%" PRIu32 "\n", serial);
        } else {
            fail("unexpected Present event kind");
        }
        free(event);
    }
    if (!copied) fail("no completed copy");

    /* The client may reuse a released pixmap and expect a new completion. */
    const uint32_t reuse_serial = Frames + 1;
    const uint64_t reuse_msc = last_msc + 1;
    check(c, xcb_present_pixmap_checked(c, window, frames[0].pixmap, reuse_serial,
                                        0, 0, 0, 0, 0, 0, 0, XCB_PRESENT_OPTION_COPY,
                                        reuse_msc, 0, 0, 0, NULL), "reuse PresentPixmap");
    for (;;) {
        event = next_present(c, queue, poll_mode);
        if (!event) fail("connection closed during pixmap reuse");
        const xcb_present_generic_event_t *generic = (const xcb_present_generic_event_t *)event;
        if (generic->event != identity) fail("reuse event belongs to another subscription");
        if (generic->evtype == XCB_PRESENT_IDLE_NOTIFY) {
            const xcb_present_idle_notify_event_t *idle = (const xcb_present_idle_notify_event_t *)event;
            if (idle->window != window ||
                !((idle->serial == Frames && idle->pixmap == frames[Frames - 1].pixmap) ||
                  (idle->serial == reuse_serial && idle->pixmap == frames[0].pixmap)))
                fail("unexpected reuse IdleNotify");
            free(event);
            continue;
        }
        if (generic->evtype != XCB_PRESENT_COMPLETE_NOTIFY) fail("unexpected reuse event kind");
        const xcb_present_complete_notify_event_t *completion = (const xcb_present_complete_notify_event_t *)event;
        if (completion->window != window || completion->serial != reuse_serial ||
            completion->kind != XCB_PRESENT_COMPLETE_KIND_PIXMAP || completion->msc < reuse_msc)
            fail("unexpected reuse CompleteNotify");
        free(event);
        break;
    }
    fprintf(stdout, "X11_PRESENT_PASS complete=%" PRIu32 " idle=%" PRIu32 " copy=%" PRIu32 " reused=1\n",
            completed, idled, copied);
    xcb_unregister_for_special_event(c, queue);
    xcb_disconnect(c);
    alarm(0);
    return 0;
}
