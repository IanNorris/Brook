/* VLC-style embedded video child window for the Xwayland maximize proof
 * (runs inside Brook, never on the host).
 *
 * Maps "xwl-child-resize": a toplevel whose upper part is covered by a
 * child InputOutput window with background None (as Qt gives VLC for its
 * video widget). A 40 px "controls" strip below the child is drawn by
 * core XFillRectangle on the toplevel. Like Qt, every toplevel
 * ConfigureNotify resizes the child to (width x height-40). Like Mesa's
 * swrast GLX (VLC's llvmpipe path), the child is redrawn ~30 times a second
 * by XShmPutImage (or XPutImage with --shm 0) of an image the size
 * XGetGeometry reports for the child.
 *
 * After --maximize-at seconds it asks the WM to maximize (EWMH
 * _NET_WM_STATE add both maximized atoms). --check-after seconds later it
 * reads the toplevel back with XGetImage (the X server's own copy) and
 * prints
 *   XCHECK <w> <h> child=<cw>x<ch> green_rows=<n> first_bad=<row|-1> bar_ok=<0|1>
 * so the harness can tell an X-side fault from a compositor-side one.
 * Prints every toplevel ConfigureNotify as "CFG x y w h synthetic" and
 * every child size used for drawing as "DRAW cw ch". Exits after --seconds.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/XShm.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BAR 40
#define GREEN 0x00c040u
#define BARPIX 0xc03030u

static double now_s(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

struct frame {
    XImage *image;
    XShmSegmentInfo shm;
    int w, h, use_shm;
};

static void frame_free(Display *d, struct frame *f) {
    if (!f->image) return;
    if (f->use_shm) {
        XShmDetach(d, &f->shm);
        XSync(d, False);
        XDestroyImage(f->image);
        shmdt(f->shm.shmaddr);
    } else {
        XDestroyImage(f->image);
    }
    f->image = NULL;
}

static int frame_make(Display *d, Visual *v, int depth, struct frame *f, int w, int h) {
    frame_free(d, f);
    f->w = w; f->h = h;
    if (f->use_shm) {
        f->image = XShmCreateImage(d, v, depth, ZPixmap, NULL, &f->shm, w, h);
        if (!f->image) return 0;
        f->shm.shmid = shmget(IPC_PRIVATE, (size_t)f->image->bytes_per_line * h, IPC_CREAT | 0600);
        if (f->shm.shmid < 0) { XDestroyImage(f->image); f->image = NULL; return 0; }
        f->shm.shmaddr = f->image->data = shmat(f->shm.shmid, NULL, 0);
        shmctl(f->shm.shmid, IPC_RMID, NULL);
        f->shm.readOnly = False;
        XShmAttach(d, &f->shm);
        XSync(d, False);
    } else {
        char *data = malloc((size_t)w * h * 4);
        f->image = XCreateImage(d, v, depth, ZPixmap, 0, data, w, h, 32, 0);
        if (!f->image) return 0;
    }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            XPutPixel(f->image, x, y, ((x / 32 + y / 32) & 1) ? GREEN : 0x00a030u);
    return 1;
}

static int greenish(unsigned long p) {
    const unsigned r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
    return g >= 0x90 && r < 0x40 && b < 0x60;
}

int main(int argc, char **argv) {
    double seconds = 60, maximize_at = 6, check_after = 4;
    int use_shm = 1;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--maximize-at")) maximize_at = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--check-after")) check_after = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--shm")) use_shm = atoi(argv[i + 1]);
    }
    Display *d = NULL;
    for (int tries = 0; !d && tries < 60; ++tries) {
        d = XOpenDisplay(NULL);
        if (!d) { struct timespec pause = {0, 500000000}; nanosleep(&pause, NULL); }
    }
    if (!d) { fprintf(stderr, "cannot open display\n"); return 1; }
    if (use_shm && !XShmQueryExtension(d)) { printf("NOSHM\n"); use_shm = 0; }
    const int screen = DefaultScreen(d);
    const Window root = RootWindow(d, screen);
    Visual *visual = DefaultVisual(d, screen);
    const int depth = DefaultDepth(d, screen);
    XSetWindowAttributes a = {0};
    a.background_pixel = 0x202020;
    a.event_mask = StructureNotifyMask | ExposureMask;
    const int x0 = 200, y0 = 150;
    const unsigned w0 = 640, h0 = 400;
    Window top = XCreateWindow(d, root, x0, y0, w0, h0, 0, CopyFromParent, InputOutput, CopyFromParent,
                               CWBackPixel | CWEventMask, &a);
    XStoreName(d, top, "xwl-child-resize");
    XClassHint klass = {"xwl-child-resize", "XwlProbe"};
    XSetClassHint(d, top, &klass);
    XWMHints hints = {.flags = InputHint, .input = True};
    XSetWMHints(d, top, &hints);
    XSizeHints size = {.flags = PPosition | PSize, .x = x0, .y = y0, .width = (int)w0, .height = (int)h0};
    XSetWMNormalHints(d, top, &size);
    XSetWindowAttributes ca = {0};
    ca.background_pixmap = None;
    ca.event_mask = ExposureMask | StructureNotifyMask;
    Window child = XCreateWindow(d, top, 0, 0, w0, h0 - BAR, 0, CopyFromParent, InputOutput, CopyFromParent,
                                 CWBackPixmap | CWEventMask, &ca);
    XMapWindow(d, child);
    XMapWindow(d, top);
    GC gc = XCreateGC(d, child, 0, NULL);
    GC bar = XCreateGC(d, top, 0, NULL);
    XSetForeground(d, bar, BARPIX);
    XFlush(d);
    printf("WIN xwl-child-resize 0x%lx child 0x%lx shm=%d\n", top, child, use_shm);
    fflush(stdout);
    Atom wm_state = XInternAtom(d, "_NET_WM_STATE", False);
    Atom max_h = XInternAtom(d, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    Atom max_v = XInternAtom(d, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    struct frame f = {.use_shm = use_shm};
    int width = (int)w0, height = (int)h0, maximized = 0, checked = 0;
    double max_time = 0, last_draw = 0;
    const double start = now_s();
    while (now_s() - start < seconds) {
        while (XPending(d)) {
            XEvent e; XNextEvent(d, &e);
            if (e.type == ConfigureNotify && e.xconfigure.window == top) {
                printf("CFG %d %d %d %d %d\n", e.xconfigure.x, e.xconfigure.y, e.xconfigure.width,
                       e.xconfigure.height, e.xconfigure.send_event ? 1 : 0);
                if (e.xconfigure.width != width || e.xconfigure.height != height) {
                    width = e.xconfigure.width; height = e.xconfigure.height;
                    XResizeWindow(d, child, (unsigned)width, (unsigned)(height > BAR ? height - BAR : 1));
                }
            }
        }
        const double t = now_s() - start;
        if (!maximized && t >= maximize_at) {
            XEvent m = {0};
            m.xclient.type = ClientMessage;
            m.xclient.window = top;
            m.xclient.message_type = wm_state;
            m.xclient.format = 32;
            m.xclient.data.l[0] = 1; /* _NET_WM_STATE_ADD */
            m.xclient.data.l[1] = (long)max_h;
            m.xclient.data.l[2] = (long)max_v;
            m.xclient.data.l[3] = 1;
            XSendEvent(d, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &m);
            XFlush(d);
            maximized = 1; max_time = t;
            printf("MAXIMIZE %.2f\n", t);
        }
        if (t - last_draw >= 1.0 / 30) {
            last_draw = t;
            Window r; int gx, gy; unsigned gw, gh, gb, gd;
            if (XGetGeometry(d, child, &r, &gx, &gy, &gw, &gh, &gb, &gd)) {
                if (!f.image || f.w != (int)gw || f.h != (int)gh) {
                    if (!frame_make(d, visual, depth, &f, (int)gw, (int)gh)) { printf("FRAME_FAIL\n"); return 2; }
                    printf("DRAW %u %u\n", gw, gh);
                }
                if (f.use_shm) XShmPutImage(d, child, gc, f.image, 0, 0, 0, 0, gw, gh, False);
                else XPutImage(d, child, gc, f.image, 0, 0, 0, 0, gw, gh);
                XFillRectangle(d, top, bar, 0, height > BAR ? height - BAR : 0, (unsigned)width, BAR);
                XSync(d, False);
            }
        }
        if (maximized && !checked && t >= max_time + check_after) {
            checked = 1;
            XImage *img = XGetImage(d, top, 0, 0, (unsigned)width, (unsigned)height, AllPlanes, ZPixmap);
            int green = 0, first_bad = -1, bar_ok = 0;
            const int ch = height > BAR ? height - BAR : 0;
            if (img) {
                for (int y = 0; y < ch; ++y) {
                    int ok = 1;
                    for (int k = 1; k <= 3; ++k) if (!greenish(XGetPixel(img, width * k / 4, y))) ok = 0;
                    if (ok) ++green; else if (first_bad < 0) first_bad = y;
                }
                bar_ok = (XGetPixel(img, width / 2, height - BAR / 2) & 0xffffff) == BARPIX;
                XDestroyImage(img);
            }
            printf("XCHECK %d %d child=%dx%d green_rows=%d first_bad=%d bar_ok=%d\n", width, height, width, ch,
                   green, first_bad, bar_ok);
        }
        fflush(stdout);
        struct pollfd p = {ConnectionNumber(d), POLLIN, 0};
        poll(&p, 1, 10);
    }
    frame_free(d, &f);
    XCloseDisplay(d);
    return 0;
}
