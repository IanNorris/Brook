/* Electron-style frameless X11 window for the _NET_WM_MOVERESIZE QEMU proof
 * (runs inside Brook, never on the host).
 *
 * Maps "xwl-moveresize" (_MOTIF_WM_HINTS decorations=0, WM_NORMAL_HINTS
 * minimum --min-width x --min-height). On a primary ButtonPress it does
 * what Chromium's X11Window::DispatchHostWindowDragMovement does for a
 * frameless window's hit-test: ungrab the pointer and send
 * _NET_WM_MOVERESIZE to the root with button 0 ("unspecified", as Chromium
 * sends for mouse drags). The direction follows the press position:
 *   within 24 px of the bottom-right corner -> 4 (bottom-right size)
 *   within 24 px of the left edge           -> 7 (left size)
 *   within 40 px of the top                 -> 8 (move)
 * Prints "PRESS <x> <y> <direction>" and every ConfigureNotify as
 * "CFG <x> <y> <width> <height> <synthetic>". Exits after --seconds.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    double seconds = 150;
    int min_w = 400, min_h = 300;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--min-width")) min_w = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--min-height")) min_h = atoi(argv[i + 1]);
    }
    Display *d = NULL;
    for (int tries = 0; !d && tries < 60; ++tries) {
        d = XOpenDisplay(NULL);
        if (!d) { struct timespec pause = {0, 500000000}; nanosleep(&pause, NULL); }
    }
    if (!d) { fprintf(stderr, "cannot open display\n"); return 1; }
    const int screen = DefaultScreen(d);
    const Window root = RootWindow(d, screen);
    XSetWindowAttributes a = {0};
    a.background_pixel = 0x3070c0;
    a.event_mask = ButtonPressMask | StructureNotifyMask;
    const int x0 = 300, y0 = 200;
    const unsigned w0 = 600, h0 = 450;
    Window w = XCreateWindow(d, root, x0, y0, w0, h0, 0, CopyFromParent, InputOutput, CopyFromParent,
                             CWBackPixel | CWEventMask, &a);
    XStoreName(d, w, "xwl-moveresize");
    XClassHint klass = {"xwl-moveresize", "XwlProbe"};
    XSetClassHint(d, w, &klass);
    XWMHints hints = {.flags = InputHint, .input = True};
    XSetWMHints(d, w, &hints);
    XSizeHints size = {.flags = PPosition | PSize | PMinSize, .x = x0, .y = y0,
                       .width = (int)w0, .height = (int)h0, .min_width = min_w, .min_height = min_h};
    XSetWMNormalHints(d, w, &size);
    Atom motif = XInternAtom(d, "_MOTIF_WM_HINTS", False);
    long motif_hints[5] = {2, 0, 0, 0, 0}; /* MWM_HINTS_DECORATIONS, decorations=0 */
    XChangeProperty(d, w, motif, motif, 32, PropModeReplace, (unsigned char *)motif_hints, 5);
    Atom moveresize = XInternAtom(d, "_NET_WM_MOVERESIZE", False);
    XMapWindow(d, w);
    XFlush(d);
    printf("WIN xwl-moveresize 0x%lx min=%dx%d\n", w, min_w, min_h);
    fflush(stdout);
    int width = (int)w0, height = (int)h0;
    const double start = now_s();
    while (now_s() - start < seconds) {
        if (!XPending(d)) {
            struct pollfd p = {ConnectionNumber(d), POLLIN, 0};
            poll(&p, 1, 100);
            continue;
        }
        XEvent e; XNextEvent(d, &e);
        if (e.type == ConfigureNotify && e.xconfigure.window == w) {
            width = e.xconfigure.width; height = e.xconfigure.height;
            printf("CFG %d %d %d %d %d\n", e.xconfigure.x, e.xconfigure.y, width, height,
                   e.xconfigure.send_event ? 1 : 0);
        } else if (e.type == ButtonPress && e.xbutton.window == w && e.xbutton.button == Button1) {
            const int bx = e.xbutton.x, by = e.xbutton.y;
            int direction = -1;
            if (bx >= width - 24 && by >= height - 24) direction = 4;
            else if (bx < 24) direction = 7;
            else if (by < 40) direction = 8;
            printf("PRESS %d %d %d\n", bx, by, direction);
            if (direction >= 0) {
                XUngrabPointer(d, CurrentTime);
                XEvent m = {0};
                m.xclient.type = ClientMessage;
                m.xclient.window = w;
                m.xclient.message_type = moveresize;
                m.xclient.format = 32;
                m.xclient.data.l[0] = e.xbutton.x_root;
                m.xclient.data.l[1] = e.xbutton.y_root;
                m.xclient.data.l[2] = direction;
                m.xclient.data.l[3] = 0; /* Chromium: button unspecified for mouse */
                m.xclient.data.l[4] = 0;
                XSendEvent(d, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &m);
                XFlush(d);
            }
        }
        fflush(stdout);
    }
    XCloseDisplay(d);
    return 0;
}
