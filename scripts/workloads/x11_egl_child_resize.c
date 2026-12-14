/* EGL-on-X11 child window resize check (VLC egl_x11 video output style).
 *
 * A toplevel with an embedded child window; an EGL window surface on the
 * child is cleared green and swapped repeatedly, like VLC's video output.
 * After --resize-at seconds the toplevel and child grow (as Qt does when
 * the window is maximized); VLC never calls eglQuerySurface, and neither
 * does this program. --check-after seconds later the child is read back
 * with XGetImage and the program prints
 *   EGLCHECK child=<w>x<h> green_rows=<n> first_bad=<row|-1>
 * Exit status 0 when every row is green, 1 otherwise.
 *
 * Host use: run against a headless Xvfb with LIBGL_ALWAYS_SOFTWARE=1; with
 * "-extension MIT-SHM" (or no usable SysV shm) Mesa takes its non-SHM
 * swrast put-image path.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_s(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    double seconds = 6, resize_at = 1.5, check_after = 1.5;
    int w1 = 1600, h1 = 1000;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--seconds")) seconds = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--resize-at")) resize_at = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--check-after")) check_after = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--width")) w1 = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--height")) h1 = atoi(argv[i + 1]);
    }
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "cannot open display\n"); return 2; }
    const int screen = DefaultScreen(d);
    Window top = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, 640, 400, 0, 0, 0x202020);
    XStoreName(d, top, "xwl-egl-child");
    XSetWindowAttributes ca = {0};
    ca.background_pixmap = None;
    Window child = XCreateWindow(d, top, 0, 0, 640, 360, 0, CopyFromParent, InputOutput, CopyFromParent,
                                 CWBackPixmap, &ca);
    XMapWindow(d, child);
    XMapWindow(d, top);
    XSync(d, False);
    EGLDisplay egl = eglGetDisplay((EGLNativeDisplayType)d);
    if (!eglInitialize(egl, NULL, NULL)) { fprintf(stderr, "eglInitialize failed\n"); return 2; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig config; EGLint n = 0;
    if (!eglChooseConfig(egl, attrs, &config, 1, &n) || !n) { fprintf(stderr, "no config\n"); return 2; }
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(egl, config, EGL_NO_CONTEXT, ctx_attrs);
    EGLSurface surface = eglCreateWindowSurface(egl, config, (EGLNativeWindowType)child, NULL);
    if (ctx == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE || !eglMakeCurrent(egl, surface, surface, ctx)) {
        fprintf(stderr, "EGL surface/context failed\n"); return 2;
    }
    printf("EGL %s / %s\n", eglQueryString(egl, EGL_VENDOR), (const char *)glGetString(GL_RENDERER));
    int cw = 640, ch = 360, resized = 0, status = 1;
    const double start = now_s();
    double resized_t = 0;
    while (now_s() - start < seconds) {
        const double t = now_s() - start;
        if (!resized && t >= resize_at) {
            XResizeWindow(d, top, (unsigned)w1, (unsigned)h1);
            cw = w1; ch = h1 - 40;
            XResizeWindow(d, child, (unsigned)cw, (unsigned)ch);
            XSync(d, False);
            resized = 1; resized_t = t;
            printf("RESIZE %dx%d\n", cw, ch);
        }
        glViewport(0, 0, cw, ch);
        glClearColor(0.0f, 0.75f, 0.25f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        eglSwapBuffers(egl, surface);
        if (resized && t >= resized_t + check_after) {
            XSync(d, False);
            XImage *img = XGetImage(d, child, 0, 0, (unsigned)cw, (unsigned)ch, AllPlanes, ZPixmap);
            int green = 0, first_bad = -1;
            for (int y = 0; img && y < ch; ++y) {
                int ok = 1;
                for (int k = 1; k <= 3; ++k) {
                    const unsigned long p = XGetPixel(img, cw * k / 4, y);
                    if (((p >> 8) & 255) < 0x90 || ((p >> 16) & 255) > 0x40) ok = 0;
                }
                if (ok) ++green; else if (first_bad < 0) first_bad = y;
            }
            if (img) XDestroyImage(img);
            printf("EGLCHECK child=%dx%d green_rows=%d first_bad=%d\n", cw, ch, green, first_bad);
            status = green == ch ? 0 : 1;
            break;
        }
        struct timespec pause = {0, 30000000};
        nanosleep(&pause, NULL);
    }
    fflush(stdout);
    eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglTerminate(egl);
    XCloseDisplay(d);
    return status;
}
