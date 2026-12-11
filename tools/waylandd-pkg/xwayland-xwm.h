#ifndef BROOK_XWAYLAND_XWM_H
#define BROOK_XWAYLAND_XWM_H
#include "xwayland-gpu-wait.h"
struct brook_xwindow {
    struct brook_xwindow *next;
    struct bxwm_message state;
    char app_id[64];
    struct brook_surface *surface;
    BrookWindowState native;
    int native_valid,initial_placement;
    uint64_t native_sequence;
    uint32_t target_width,target_height;
    /* EWMH fullscreen: wanted follows the X client's requests (kept across a
     * native unmap so a remapped window returns to fullscreen); fullscreen is
     * the applied native state. A fullscreen window has no Brook chrome, its
     * client area at the output origin and exactly the output size, which is
     * what SDL and similar toolkits assume for coordinates and buffer size. */
    int want_fullscreen,fullscreen,sent_fullscreen,saved_maximized;
    /* Applied through WM_SET_FULLSCREEN, which owns the saved geometry and
     * hides the taskbar while the window is focused; otherwise the fallback
     * below for kernels without it. */
    int kernel_fullscreen;
    int32_t saved_x,saved_y;
    uint32_t saved_width,saved_height;
    /* The X client's PID (BXWM_CLIENT_PID) and the native window it was last
     * reported to the kernel for (launch feedback: "Starting: <app>"). */
    uint32_t client_pid,client_pid_wm;
    /* A failure confined to this window (its native window is gone or was
     * refused) drops only this window: drop_reason is handled in
     * xwayland_pump, and the X window is not paired again until it is mapped
     * with a new surface serial. */
    const char *drop_reason;int drop_line,drop_errno;
    uint64_t dropped_serial;
};
static struct brook_xwindow *g_xwindows;
/* Generation-wide failures (the helper stream, a child, the protocol) retire
 * every X client; log why. */
static const char *g_xwm_fail_reason;static int g_xwm_fail_line,g_xwm_fail_errno;
static int g_xwm_failed;
#define XWM_FAIL(why) xwm_fail(why,__LINE__)
static void xwm_fail(const char *why,int line) {
    if (!g_xwm_failed) { g_xwm_fail_reason=why;g_xwm_fail_line=line;g_xwm_fail_errno=errno; }
    g_xwm_failed=1;
}
#define XWM_DROP(w,why) xwm_drop(w,why,__LINE__)
static void xwm_drop(struct brook_xwindow *w,const char *why,int line) {
    if (w && !w->drop_reason) { w->drop_reason=why;w->drop_line=line;w->drop_errno=errno; }
}
static void clipboard_xwm_attach(int fd); /* clipboard.h */
static void clipboard_focus(struct wl_client *client);
static struct bxwm_stream g_xwm_stream;
static struct wl_event_source *g_xwm_source;
static int g_xwm_fd=-1,g_xwm_retiring,g_xwm_ready;
static pid_t g_xwayland_pid,g_xwm_pid;
static uint32_t g_xwm_last_sync;
static uint32_t g_xwm_started_ms;
static const char *g_xrestart_server,*g_xrestart_helper,*g_xrestart_display;
static uint32_t g_xrestart_at,g_xrestart_delay=1000;
static int g_xrestart_pending;
static uint32_t g_xretire_started;
static int g_xretire_active,g_xretire_killed;
static int g_xdisplay_fd=-1,g_xdisplay_number,g_xdisplay_ready;
static char g_xdisplay_reply[16];
static size_t g_xdisplay_received;
static int xwayland_start(const char *server,const char *helper,const char *display);
/* xwayland-gpu-wait.h: with DRI3 admitted, hold the first start until GSP-RM
 * publishes renderD130 (bounded), so the wrapper does not settle on software GLX. */
static struct XwaylandGpuWait g_xwayland_gpu_wait;
static uint32_t g_xwayland_gpu_wait_started;
static int xwayland_gpu_hold(void) {
    if (g_xwayland_gpu_wait.done) return 0;
    uint32_t limit=XWAYLAND_GPU_WAIT_MS;
    const char *v=getenv("BROOK_XWAYLAND_GPU_WAIT_MS");
    if (v && *v) limit=(uint32_t)strtoul(v,NULL,10);
    const int expected=access("/etc/nv-drm",F_OK)==0 && access("/etc/nv-gsp-no-autostart",F_OK)!=0;
    const int present=access("/dev/dri/renderD130",F_OK)==0;
    const uint32_t now=g_now_ms();
    const int armed=g_xwayland_gpu_wait.armed;
    const int step=xwayland_gpu_wait_step(&g_xwayland_gpu_wait,g_nv_xwayland_dri3,g_nv_xwayland_dri3_software,
                                          expected,present,now,limit);
    if (step==XWAYLAND_GPU_WAIT) {
        if (!armed) {
            g_xwayland_gpu_wait_started=now;
            fprintf(stderr,"[waylandd] Xwayland DRI3: waiting up to %u ms for renderD130 before starting Xwayland\n",limit);
        }
        return 1;
    }
    if (step==XWAYLAND_GPU_SOFTWARE) {
        g_nv_xwayland_dri3_software=1;
        fprintf(stderr,"[waylandd] Xwayland DRI3: renderD130 not published after %u ms; starting Xwayland with software GLX\n",limit);
    } else if (armed) {
        fprintf(stderr,"[waylandd] Xwayland DRI3: renderD130 published after %u ms; starting Xwayland with glamor\n",
                now-g_xwayland_gpu_wait_started);
    }
    return 0;
}
static void xwayland_restart_configure(const char *server,const char *helper,const char *display) {
    g_xrestart_server=server;g_xrestart_helper=helper;g_xrestart_display=display;
}
static void xwayland_schedule_restart(void) {
    if(!g_xrestart_server || g_xrestart_pending || g_shutdown)return;
    g_xrestart_pending=1;g_xrestart_at=g_now_ms()+g_xrestart_delay;
    if(g_xrestart_delay<30000)g_xrestart_delay=g_xrestart_delay>15000?30000:g_xrestart_delay*2;
}

static struct brook_xwindow *xwayland_window(uint32_t xid,uint64_t identity) {
    for (struct brook_xwindow *w=g_xwindows;w;w=w->next)
        if (w->state.window==xid && (!identity || w->state.identity==identity)) return w;
    return NULL;
}
/* "Scaled by the system" (BXWM_SCALED, per X client from
 * BROOK_XWAYLAND_SCALED_APPS): the X window keeps 1x geometry and waylandd
 * presents its buffer at the output scale. A scaled window's X origin is its
 * native client origin, so moving and pointer input need no translation, and
 * its sizes are native/scale. Its override-redirect popups are positioned by
 * the application in those 1x units relative to their parent, so they map
 * through that anchor: native = parent_native + (x - parent_x) * scale. */
static uint32_t xw_scale(const struct brook_xwindow *w) {
    return w && (w->state.flags&BXWM_SCALED) && g_output_scale>1?g_output_scale:1;
}
static uint32_t xwayland_surface_scale(const struct brook_surface *s) { return xw_scale(s->xwindow); }
static int32_t xw_clamp(int64_t v) { return v<-32768?-32768:v>32767?32767:(int32_t)v; }
static int64_t xw_floor_div(int64_t a,int64_t b) { return a>=0?a/b:-((-a+b-1)/b); }
static const struct brook_xwindow *xw_anchor(const struct brook_xwindow *w) {
    if (xw_scale(w)==1 || !(w->state.flags&BXWM_OVERRIDE) || !w->state.parent_identity) return NULL;
    const struct brook_xwindow *a=xwayland_window(w->state.parent,w->state.parent_identity);
    return a && a!=w && a->native_valid?a:NULL;
}
static void xw_to_native(const struct brook_xwindow *w,int32_t x,int32_t y,int32_t *nx,int32_t *ny) {
    const struct brook_xwindow *a=xw_anchor(w);int64_t scale=xw_scale(w);
    if (!a) { *nx=x;*ny=y;return; }
    *nx=xw_clamp(a->native.client_x+((int64_t)x-a->state.x)*scale);
    *ny=xw_clamp(a->native.client_y+((int64_t)y-a->state.y)*scale);
}
static void xw_to_x(const struct brook_xwindow *w,int32_t nx,int32_t ny,int32_t *x,int32_t *y) {
    const struct brook_xwindow *a=xw_anchor(w);int64_t scale=xw_scale(w);
    if (!a) { *x=nx;*y=ny;return; }
    *x=xw_clamp(a->state.x+xw_floor_div((int64_t)nx-a->native.client_x,scale));
    *y=xw_clamp(a->state.y+xw_floor_div((int64_t)ny-a->native.client_y,scale));
}
static int xwayland_surface_ready(const struct brook_surface *s) {
    return s->role==4 && s->xwindow && s->xwindow->surface==s &&
        s->xwayland_generation==g_xwayland_generation && !g_xwm_failed &&
        (s->xwindow->state.flags&BXWM_MAPPED) && s->xwindow->state.serial==s->xwayland_serial;
}
static unsigned xwayland_surface_flags(const struct brook_surface *s) {
    /* Override-redirect menus/tooltips keep their own pixels and do not steal
     * native keyboard focus. Normal X11 windows get movable Brook chrome. */
    if (!s->xwindow) return 0;
    unsigned flags=s->xwindow->state.flags;
    if (s->xwindow->want_fullscreen) flags|=BXWM_CLIENT_CHROME;
    return ((flags&(BXWM_OVERRIDE|BXWM_CLIENT_CHROME))?BROOK_WM_CREATE_FLAG_CSD:0)|
        ((flags&BXWM_OVERRIDE)?BROOK_WM_CREATE_FLAG_NO_FOCUS:0)|
        ((flags&BXWM_DND_ICON)?BROOK_WM_CREATE_FLAG_POINTER_TRANSPARENT:0);
}
static void xwayland_native_unmapped(struct brook_surface *s) {
    if (!s->xwindow) return;
    s->xwindow->native_valid=0;s->xwindow->initial_placement=0;s->xwindow->fullscreen=0;
    s->xwindow->kernel_fullscreen=0;
    s->xwindow->target_width=s->xwindow->target_height=0;
}
static void xwayland_surface_detach(struct brook_surface *s) {
    if (s->xwindow) {
        s->xwindow->surface=NULL;s->xwindow->native_valid=0;s->xwindow->fullscreen=0;
        s->xwindow->kernel_fullscreen=0;
        s->xwindow->target_width=s->xwindow->target_height=0;s->xwindow=NULL;
    }
}
static void xwayland_unpair(struct brook_xwindow *w) {
    if (w->surface) {
        struct brook_surface *s=w->surface;xwayland_surface_detach(s);surface_unmap(s);
    }
}
static void xwayland_generation_lost(void) {
    if (g_xwm_retiring) return;
    g_xwm_retiring=1;g_xwm_ready=0;
    if (g_xwm_source) { wl_event_source_remove(g_xwm_source);g_xwm_source=NULL; }
    if (g_xwm_fd>=0) { close(g_xwm_fd);g_xwm_fd=-1; }
    if (g_xdisplay_fd>=0) { close(g_xdisplay_fd);g_xdisplay_fd=-1; }
    clipboard_xwm_attach(-1);
    g_xdisplay_ready=0;g_xdisplay_received=0;
    while (g_xwindows) {
        struct brook_xwindow *w=g_xwindows;g_xwindows=w->next;xwayland_unpair(w);free(w);
    }
    memset(&g_xwm_stream,0,sizeof(g_xwm_stream));
    if (g_xwayland_pid>0) kill(g_xwayland_pid,SIGTERM);
    if (g_xwm_pid>0) kill(g_xwm_pid,SIGTERM);
    if(g_xwayland_pid>0 || g_xwm_pid>0) {
        g_xretire_active=1;g_xretire_killed=0;g_xretire_started=g_now_ms();
    }
    // This callback can also be entered from the client's destroy listener.
    if (g_xwayland_client) wl_client_destroy(g_xwayland_client);
    xwayland_schedule_restart();
    g_xwm_retiring=0;
}
static int xwayland_send(struct brook_xwindow *w,uint32_t type,const BrookWindowState *geometry) {
    if (g_xwm_fd<0 || g_xwm_failed) return 0;
    struct bxwm_message message=w->state;message.type=type;
    if (geometry) {
        message.flags&=~(BXWM_MAXIMIZED|BXWM_MINIMIZED);
        if (geometry->flags&BROOK_WINDOW_STATE_MAXIMIZED) message.flags|=BXWM_MAXIMIZED;
        if (geometry->flags&BROOK_WINDOW_STATE_MINIMIZED) message.flags|=BXWM_MINIMIZED;
        message.flags&=~BXWM_FULLSCREEN;
        if (w->fullscreen) message.flags|=BXWM_FULLSCREEN;
        w->sent_fullscreen=w->fullscreen;
        const uint32_t scale=xw_scale(w);
        xw_to_x(w,geometry->client_x,geometry->client_y,&message.x,&message.y);
        message.width=geometry->width/scale?geometry->width/scale:1;
        message.height=geometry->height/scale?geometry->height/scale:1;
        if (w->native_sequence==UINT64_MAX) { XWM_FAIL("configure serial overflow");return 0; }
        message.configure_serial=++w->native_sequence;
    }
    if (!bxwm_valid(&message,g_xwayland_generation,0) ||
        !bxwm_enqueue(&g_xwm_stream,&message) || bxwm_flush(g_xwm_fd,&g_xwm_stream)<0) {
        XWM_FAIL("command to helper");return 0;
    }
    if (g_xwm_source) wl_event_source_fd_update(g_xwm_source,WL_EVENT_READABLE|
        (g_xwm_stream.count?WL_EVENT_WRITABLE:0));
    return 1;
}
static void xwayland_apply_fullscreen(struct brook_xwindow *w);
/* Name the X client process behind the native window, so a launch whose
 * process tree owns it (Steam started from Apps) sees its window. */
static void xwayland_report_client_pid(struct brook_xwindow *w) {
    struct brook_surface *s=w->surface;
    if (!s || !s->wm_id || !w->client_pid || w->client_pid_wm==s->wm_id) return;
    w->client_pid_wm=s->wm_id;
    if (syscall(BROOK_SYS_WM_SET_CONTENT_PROCESS,(long)s->wm_id,(long)w->client_pid,0L,0L,0L,0L)<0 &&
        errno!=ESRCH && errno!=ENOSYS)
        fprintf(stderr,"[waylandd] X client pid %u for wm=%u: %s\n",w->client_pid,s->wm_id,strerror(errno));
}
static void xwayland_native_sync(struct brook_surface *s,int initial) {
    if (!s->wm_id || !xwayland_surface_ready(s)) return;
    struct brook_xwindow *w=s->xwindow;BrookWindowState geometry={0};
    if (syscall(BROOK_SYS_WM_WINDOW_STATE,(long)s->wm_id,
        (long)(w->native_valid?w->native.incarnation:0),(long)&geometry,(long)sizeof(geometry),0L,0L)<0 ||
        geometry.version!=BROOK_WINDOW_STATE_VERSION || !geometry.incarnation) {
        XWM_DROP(w,"native window state");return;
    }
    const uint32_t scale=xw_scale(w);
    if (scale>1 && (geometry.width%scale || geometry.height%scale)) {
        // A native resize of a scaled window lands on whole 1x X pixels.
        uint32_t width=geometry.width/scale*scale,height=geometry.height/scale*scale;
        struct brook_wm_create_out out={0};
        if (!width) width=scale;
        if (!height) height=scale;
        if (wm_resize_vfb(s->wm_id,width,height,&out) || !out.vfb_user) { XWM_DROP(w,"scaled resize");return; }
        s->vfb=(uint32_t *)(uintptr_t)out.vfb_user;s->vfb_stride=out.vfb_stride;
        s->vfb_w=geometry.width=width;s->vfb_h=geometry.height=height;
    }
    if (initial && !w->initial_placement) {
        w->initial_placement=1;
        struct brook_xwindow *parent = xwayland_window(w->state.parent,w->state.parent_identity);
        const int have_parent = w->state.parent_identity && parent && parent != w && parent->native_valid;
        // Let unspecified normal (0,0) placement use native cascading. Menus
        // use X's absolute client coordinates. An unpositioned managed
        // transient belongs over its parent rather than in the cascade.
        if (have_parent && !(w->state.flags & BXWM_OVERRIDE) && !w->state.x && !w->state.y &&
            wm_center_relative(s->wm_id, parent->native.window, geometry.width, geometry.height)) {
            if (!wm_read_geometry(s->wm_id, &geometry)) { XWM_DROP(w,"transient placement");return; }
        } else if ((w->state.flags&BXWM_OVERRIDE) || w->state.x>0 || w->state.y>0) {
            int32_t x=w->state.x,y=w->state.y;
            if (have_parent) {
                x=xw_clamp(parent->native.client_x+((int64_t)w->state.x-parent->state.x)*scale);
                y=xw_clamp(parent->native.client_y+((int64_t)w->state.y-parent->state.y)*scale);
            }
            if (!(w->state.flags&BXWM_OVERRIDE)) {
                if (x<40) x=40;
                if (y<80) y=80;
            }
            if (syscall(BROOK_SYS_WM_PLACE_WINDOW,(long)s->wm_id,(long)geometry.incarnation,
                (long)x,(long)y,0L,0L)<0) { XWM_DROP(w,"initial placement");return; }
            geometry.client_x=x;geometry.client_y=y;
        }
    }
    int changed=!w->native_valid || w->sent_fullscreen!=w->fullscreen || geometry.client_x!=w->native.client_x ||
        geometry.client_y!=w->native.client_y || geometry.width!=w->native.width || geometry.height!=w->native.height ||
        ((geometry.flags^w->native.flags)&(BROOK_WINDOW_STATE_MAXIMIZED|BROOK_WINDOW_STATE_MINIMIZED));
    if (w->native_valid && (geometry.width!=w->native.width || geometry.height!=w->native.height)) {
        w->target_width=geometry.width;w->target_height=geometry.height;
    }
    w->native=geometry;w->native_valid=1;
    if (initial && w->want_fullscreen && !w->fullscreen) { xwayland_apply_fullscreen(w);return; }
    if (changed) xwayland_send(w,BXWM_CONFIGURE,&geometry);
}
static int xwayland_resize_native(struct brook_xwindow *w,uint32_t width,uint32_t height) {
    struct brook_surface *s=w->surface;
    if (width==w->native.width && height==w->native.height) return 1;
    struct brook_wm_create_out out={0};
    if (wm_resize_vfb(s->wm_id,width,height,&out) || !out.vfb_user) return 0;
    s->vfb=(uint32_t *)(uintptr_t)out.vfb_user;s->vfb_stride=out.vfb_stride;
    s->vfb_w=width;s->vfb_h=height;
    // Frames of the old size are not presented into the new extent.
    w->target_width=width;w->target_height=height;return 1;
}
/* Bring the native window to w->want_fullscreen. The geometry then reaches
 * the X window through the ordinary CONFIGURE path, carrying BXWM_FULLSCREEN
 * so the XWM publishes the EWMH state. Declined (screen size unavailable,
 * popup, not yet mapped) requests leave the window as it is; a not-yet-mapped
 * window applies the wanted state on its first native sync. */
static void xwayland_apply_fullscreen(struct brook_xwindow *w) {
    struct brook_surface *s=w->surface;
    if (!s || !s->wm_id || !w->native_valid || (w->state.flags&BXWM_OVERRIDE) ||
        !!w->want_fullscreen==!!w->fullscreen) return;
    uint32_t id=s->wm_id;
    if (w->want_fullscreen && wm_set_fullscreen(id,1)==0) {
        // The kernel resizes the native window to the output; the size then
        // reaches the X window through the ordinary CONFIGURE path.
        w->fullscreen=w->kernel_fullscreen=1;xwayland_native_sync(s,0);return;
    }
    if (!w->want_fullscreen && w->kernel_fullscreen) {
        if (wm_set_fullscreen(id,0)<0) { XWM_DROP(w,"leave fullscreen");return; }
        w->fullscreen=w->kernel_fullscreen=0;xwayland_native_sync(s,0);return;
    }
    if (w->want_fullscreen) {
        uint32_t width=0,height=0;
        if (wm_get_screen_info(&width,&height) || !width || !height || width>65535 || height>65535) {
            w->want_fullscreen=0;xwayland_native_sync(s,0);return;
        }
        if (w->native.flags&BROOK_WINDOW_STATE_MAXIMIZED) {
            // The native WM keeps maximized windows in place; restore first
            // and remember to maximize again when fullscreen ends.
            (void)wm_set_maximized(id,0);
            BrookWindowState restored={0};
            if (syscall(BROOK_SYS_WM_WINDOW_STATE,(long)id,(long)w->native.incarnation,(long)&restored,
                (long)sizeof(restored),0L,0L)<0 || restored.version!=BROOK_WINDOW_STATE_VERSION) { XWM_DROP(w,"fullscreen restore state");return; }
            w->native=restored;w->saved_maximized=1;
        } else w->saved_maximized=0;
        w->saved_x=w->native.client_x;w->saved_y=w->native.client_y;
        w->saved_width=w->native.width;w->saved_height=w->native.height;
        if (wm_set_decoration_mode(id,1,0,0,0)<0 ||
            syscall(BROOK_SYS_WM_PLACE_WINDOW,(long)id,(long)w->native.incarnation,0L,0L,0L,0L)<0 ||
            !xwayland_resize_native(w,width,height)) { XWM_DROP(w,"enter fullscreen");return; }
        w->fullscreen=1;
    } else {
        w->fullscreen=0;
        if (wm_set_decoration_mode(id,(w->state.flags&BXWM_CLIENT_CHROME)!=0,0,0,0)<0 ||
            !xwayland_resize_native(w,w->saved_width,w->saved_height) ||
            syscall(BROOK_SYS_WM_PLACE_WINDOW,(long)id,(long)w->native.incarnation,
                (long)w->saved_x,(long)w->saved_y,0L,0L)<0) { XWM_DROP(w,"leave fallback fullscreen");return; }
        if (w->saved_maximized) (void)wm_set_maximized(id,1);
    }
    xwayland_native_sync(s,0);
}
static void xwayland_surface_created(struct brook_surface *s) {
    if (s->xwindow) xwayland_report_client_pid(s->xwindow);
    xwayland_native_sync(s,1);
}
static int xwayland_accept_view(struct brook_surface *s,uint32_t width,uint32_t height) {
    struct brook_xwindow *w=s->xwindow;
    if (w && !w->native_valid && (width!=w->state.width || height!=w->state.height)) return 0;
    if (!w || !w->target_width) return 1;
    const uint64_t scale=xw_scale(w);
    if (width*scale!=w->target_width || height*scale!=w->target_height) return 0;
    w->target_width=w->target_height=0;return 1;
}
static void xwayland_apply_client_geometry(struct brook_xwindow *w,const struct bxwm_message *message) {
    struct brook_surface *s=w->surface;
    if (!s || !s->wm_id || !w->native_valid || message->configure_serial!=w->native_sequence) return;
    int32_t x,y;xw_to_native(w,message->x,message->y,&x,&y);
    if (x!=w->native.client_x || y!=w->native.client_y) {
        if (syscall(BROOK_SYS_WM_PLACE_WINDOW,(long)s->wm_id,(long)w->native.incarnation,
            (long)x,(long)y,0L,0L)<0) { XWM_DROP(w,"client move");return; }
        w->native.client_x=x;w->native.client_y=y;
    }
    const uint64_t scale=xw_scale(w);
    const uint64_t width=message->width*scale,height=message->height*scale;
    if (width>65535 || height>65535) return;
    if (width!=w->native.width || height!=w->native.height) {
        struct brook_wm_create_out out={0};
        if (wm_resize_vfb(s->wm_id,(uint32_t)width,(uint32_t)height,&out) || !out.vfb_user) {
            XWM_DROP(w,"client resize");return;
        }
        s->vfb=(uint32_t *)(uintptr_t)out.vfb_user;s->vfb_stride=out.vfb_stride;
        s->vfb_w=(uint32_t)width;s->vfb_h=(uint32_t)height;
        w->native.width=(uint32_t)width;w->native.height=(uint32_t)height;
        w->target_width=(uint32_t)width;w->target_height=(uint32_t)height;
    }
}
static void xwayland_pair_surfaces(void) {
    if (!g_xwayland_client || g_xwm_failed) return;
    for (struct brook_xwindow *w=g_xwindows;w;w=w->next) {
        if (!(w->state.flags&BXWM_MAPPED) || !w->state.serial) { xwayland_unpair(w);continue; }
        if (w->dropped_serial==w->state.serial || w->drop_reason) continue;
        struct brook_surface *s=xwayland_surface_by_serial(g_xwayland_generation,w->state.serial);
        if (!s) continue;
        if (w->surface && w->surface!=s) xwayland_unpair(w);
        if (s->xwindow && s->xwindow!=w) { XWM_DROP(w,"surface already paired");continue; }
        if (!w->surface) {
            w->surface=s;s->xwindow=w;w->native_valid=0;w->initial_placement=0;
            snprintf(s->app_id,sizeof(s->app_id),"%s",w->app_id);
            snprintf(s->title,sizeof(s->title),"%s",w->state.title[0]?w->state.title:"X11 application");
            if (!surface_repaint(s)) XWM_DROP(w,"native window");
            /* A GPU buffer committed before this pairing waits in the
             * queue (gpu_offer_root_pairing): offer it now. */
            intel_pending_schedule();
        }
    }
}
static int xwayland_accept_message(const struct bxwm_message *message) {
    if (!bxwm_valid(message,g_xwayland_generation,1)) return 0;
    if (message->type==BXWM_READY) { g_xwm_ready=1;return 1; }
    if (message->type==BXWM_ERROR) return 0;
    struct brook_xwindow **link=&g_xwindows;
    while (*link && (*link)->state.window!=message->window) link=&(*link)->next;
    struct brook_xwindow *w=*link;
    if (message->type==BXWM_DESTROY) {
        if (w && w->state.identity==message->identity) { *link=w->next;xwayland_unpair(w);free(w); }
        return 1;
    }
    if (message->type==BXWM_APP_ID) {
        if (!w || w->state.identity!=message->identity || (w->state.flags&BXWM_OVERRIDE)) return 1;
        snprintf(w->app_id,sizeof(w->app_id),"%s",message->title);
        if (w->surface) {
            snprintf(w->surface->app_id,sizeof(w->surface->app_id),"%s",w->app_id);
            if (w->surface->wm_id) wm_set_app_id(w->surface->wm_id,w->app_id);
        }
        return 1;
    }
    if (message->type==BXWM_CLIENT_PID) {
        if (!w || w->state.identity!=message->identity) return 1;
        if (w->client_pid!=(uint32_t)message->x) { w->client_pid=(uint32_t)message->x;w->client_pid_wm=0; }
        xwayland_report_client_pid(w);return 1;
    }
    if (message->type==BXWM_FULLSCREEN_REQUEST) {
        if (!w || w->state.identity!=message->identity || (w->state.flags&BXWM_OVERRIDE)) return 1;
        w->want_fullscreen=message->x==2?!w->want_fullscreen:message->x;
        xwayland_apply_fullscreen(w);return !g_xwm_failed;
    }
    if (message->type==BXWM_BEGIN_MOVE || message->type==BXWM_BEGIN_RESIZE ||
        message->type==BXWM_MAXIMIZE || message->type==BXWM_MINIMIZE) {
        if (!w || w->state.identity!=message->identity || !w->surface || !w->surface->wm_id ||
            !w->native_valid || !(w->state.flags&BXWM_MAPPED) || (w->state.flags&BXWM_OVERRIDE)) return 1;
        // Fullscreen owns the geometry; only minimizing is meaningful.
        if (w->fullscreen && message->type!=BXWM_MINIMIZE) return 1;
        uint32_t id=w->surface->wm_id;
        if (message->type==BXWM_BEGIN_MOVE) (void)wm_begin_move(id);
        if (message->type==BXWM_BEGIN_RESIZE) {
            static const uint32_t edges[]={BROOK_WM_EDGE_TOP|BROOK_WM_EDGE_LEFT,BROOK_WM_EDGE_TOP,
                BROOK_WM_EDGE_TOP|BROOK_WM_EDGE_RIGHT,BROOK_WM_EDGE_RIGHT,
                BROOK_WM_EDGE_BOTTOM|BROOK_WM_EDGE_RIGHT,BROOK_WM_EDGE_BOTTOM,
                BROOK_WM_EDGE_BOTTOM|BROOK_WM_EDGE_LEFT,BROOK_WM_EDGE_LEFT};
            (void)wm_begin_resize(id,edges[message->x]);
        }
        if (message->type==BXWM_MINIMIZE) (void)wm_set_minimized(id);
        if (message->type==BXWM_MAXIMIZE) {
            xwayland_native_sync(w->surface,0);
            int enable=message->x==2?!(w->native.flags&BROOK_WINDOW_STATE_MAXIMIZED):message->x;
            (void)wm_set_maximized(id,enable);
        }
        xwayland_native_sync(w->surface,0);return !g_xwm_failed;
    }
    if (w && w->state.identity!=message->identity) {
        if (message->identity<w->state.identity) return 1;
        *link=w->next;xwayland_unpair(w);free(w);w=NULL;
    }
    if (!w) {
        w=calloc(1,sizeof(*w));if (!w) return 0;
        w->next=g_xwindows;g_xwindows=w;
    } else if (w->state.serial!=message->serial || !(message->flags&BXWM_MAPPED)) xwayland_unpair(w);
    xwayland_apply_client_geometry(w,message);
    unsigned old_flags=w->state.flags;
    w->state=*message;
    if (w->surface && w->surface->wm_id && !w->fullscreen &&
        ((old_flags^message->flags)&BXWM_CLIENT_CHROME) && !(message->flags&BXWM_OVERRIDE)) {
        if (wm_set_decoration_mode(w->surface->wm_id,(message->flags&BXWM_CLIENT_CHROME)!=0,0,0,0)<0)
            XWM_DROP(w,"decoration mode");
        else xwayland_native_sync(w->surface,0);
    }
    if (w->surface && strcmp(w->surface->title,message->title)) {
        snprintf(w->surface->title,sizeof(w->surface->title),"%s",message->title);
        if (w->surface->wm_id) wm_set_title(w->surface->wm_id,message->title);
    }
    xwayland_pair_surfaces();
    if (w->surface && (!w->surface->wm_id || w->target_width))
        if (!surface_repaint(w->surface)) XWM_DROP(w,"native window repaint");
    return !g_xwm_failed;
}
static int xwayland_control_ready(int fd,uint32_t mask,void *data) {
    (void)data;
    if (mask&(WL_EVENT_HANGUP|WL_EVENT_ERROR)) { XWM_FAIL("helper stream hangup");return 0; }
    if (mask&WL_EVENT_READABLE) {
        struct bxwm_message message;int result=0;unsigned work=0;
        while (work++<64 && (result=bxwm_receive(fd,&g_xwm_stream,&message))>0)
            if (!xwayland_accept_message(&message)) {
                if (!g_xwm_failed && !bxwm_valid(&message,g_xwayland_generation,1) &&
                    bxwm_per_window_droppable(&message,g_xwayland_generation)) {
                    fprintf(stderr,"[waylandd] XWM window message dropped type=%u window=0x%x %ux%u%+d%+d flags=0x%x\n",
                            message.type,message.window,message.width,message.height,message.x,message.y,message.flags);
                    continue;
                }
                fprintf(stderr,"[waylandd] XWM message rejected type=%u window=0x%x %ux%u%+d%+d flags=0x%x\n",
                        message.type,message.window,message.width,message.height,message.x,message.y,message.flags);
                XWM_FAIL("helper message");break;
            }
        if (result<0) XWM_FAIL("helper stream read");
    }
    if (bxwm_flush(fd,&g_xwm_stream)<0) XWM_FAIL("helper stream write");
    if (g_xwm_source) wl_event_source_fd_update(g_xwm_source,WL_EVENT_READABLE|
        (g_xwm_stream.count?WL_EVENT_WRITABLE:0));
    return 0;
}
static void xwayland_window_event(struct brook_surface *s,unsigned type) {
    if (!xwayland_surface_ready(s)) return;
    if (type==WM_EVT_CLOSE_REQUESTED) xwayland_send(s->xwindow,BXWM_CLOSE,NULL);
    // Focus goes through focus_reconcile() after the whole pump, which sees
    // the WM's current focus rather than the order windows were read in.
    if (type==WM_EVT_RESIZED) xwayland_native_sync(s,0);
}
/* The natively focused window changed (focus_reconcile): give its X window
 * X input focus and the top of the X stack. */
static void xwayland_focus_reconciled(struct brook_surface *s) {
    if (s->role==4 && xwayland_surface_ready(s)) xwayland_send(s->xwindow,BXWM_FOCUS,NULL);
}
static void xwayland_reap(pid_t *pid) {
    if (*pid<=0) return;
    int status=0;pid_t done=waitpid(*pid,&status,WNOHANG);
    if (done==*pid || (done<0 && errno==ECHILD)) {
        const pid_t reaped=*pid;*pid=0;
        if (g_xwm_fd>=0) {
            fprintf(stderr,"[waylandd] %s pid %d exited status=0x%x\n",pid==&g_xwm_pid?"XWM":"Xwayland",
                    (int)reaped,done>0?status:-1);
            XWM_FAIL("Xwayland or XWM process exited");
        }
    }
}
static int xwayland_shutdown(void) {
    // Final teardown has no subsequent event-loop pump. Prevent a replacement
    // and stop even a child that is stopped or ignores SIGTERM.
    g_xrestart_server=NULL;g_xrestart_pending=0;
    xwayland_generation_lost();
    // Give healthy children a short opportunity to remove their X sockets.
    for(unsigned i=0;i<20 && (g_xwayland_pid || g_xwm_pid);++i) {
        xwayland_reap(&g_xwayland_pid);xwayland_reap(&g_xwm_pid);
        if(g_xwayland_pid || g_xwm_pid)usleep(10000);
    }
    xwayland_reap(&g_xwayland_pid);xwayland_reap(&g_xwm_pid);
    if(g_xwayland_pid>0)kill(g_xwayland_pid,SIGKILL);
    if(g_xwm_pid>0)kill(g_xwm_pid,SIGKILL);
    for(unsigned i=0;i<80 && (g_xwayland_pid || g_xwm_pid);++i) {
        xwayland_reap(&g_xwayland_pid);xwayland_reap(&g_xwm_pid);
        if(g_xwayland_pid || g_xwm_pid)usleep(10000);
    }
    xwayland_reap(&g_xwayland_pid);xwayland_reap(&g_xwm_pid);
    if(g_xwayland_pid || g_xwm_pid) {
        fprintf(stderr,"[waylandd] Xwayland children did not reap before shutdown deadline\n");
        return 0;
    }
    return 1;
}
/* Windows whose own native operation failed: unpair just them. */
static void xwayland_process_drops(void) {
    for (struct brook_xwindow *w=g_xwindows;w;w=w->next) {
        if (!w->drop_reason) continue;
        fprintf(stderr,"[waylandd] X window 0x%x dropped: %s (line %d, errno %d); the generation continues\n",
                w->state.window,w->drop_reason,w->drop_line,w->drop_errno);
        w->dropped_serial=w->state.serial;w->drop_reason=NULL;xwayland_unpair(w);
    }
}
static void xwayland_pump(void) {
    xwayland_reap(&g_xwayland_pid);xwayland_reap(&g_xwm_pid);
    if(g_xretire_active) {
        if(!g_xwayland_pid && !g_xwm_pid)g_xretire_active=0;
        else if(!g_xretire_killed && (uint32_t)(g_now_ms()-g_xretire_started)>=3000) {
            // Children remain ours until waitpid reaps them. Never signal an
            // already reaped PID; escalate once, then continue waiting.
            if(g_xwayland_pid>0)kill(g_xwayland_pid,SIGKILL);
            if(g_xwm_pid>0)kill(g_xwm_pid,SIGKILL);
            g_xretire_killed=1;
        }
    }
    if (g_xdisplay_fd>=0 && !g_xdisplay_ready) {
        ssize_t n=recv(g_xdisplay_fd,g_xdisplay_reply+g_xdisplay_received,
            sizeof(g_xdisplay_reply)-1-g_xdisplay_received,MSG_DONTWAIT);
        if (n>0) {
            g_xdisplay_received+=(size_t)n;g_xdisplay_reply[g_xdisplay_received]=0;
            char *newline=strchr(g_xdisplay_reply,'\n');
            if (newline) {
                *newline=0;
                if (!*g_xdisplay_reply || strspn(g_xdisplay_reply,"0123456789")!=strlen(g_xdisplay_reply) ||
                    atoi(g_xdisplay_reply)!=g_xdisplay_number) XWM_FAIL("display number");
                else g_xdisplay_ready=1;
                close(g_xdisplay_fd);g_xdisplay_fd=-1;
            } else if (g_xdisplay_received==sizeof(g_xdisplay_reply)-1) XWM_FAIL("display reply length");
        } else if (!n || (errno!=EINTR && errno!=EAGAIN && errno!=EWOULDBLOCK)) XWM_FAIL("display reply read");
    }
    if (g_xwm_fd>=0 && (!g_xwm_ready || !g_xdisplay_ready) && (uint32_t)(g_now_ms()-g_xwm_started_ms)>15000) XWM_FAIL("startup timeout");
    xwayland_process_drops();
    if (g_xwm_failed) {
        fprintf(stderr,"[waylandd] owned Xwayland generation retired: %s (line %d, errno %d)\n",
                g_xwm_fail_reason?g_xwm_fail_reason:"unknown",g_xwm_fail_line,g_xwm_fail_errno);
        g_xwm_fail_reason=NULL;
        if (g_nv_xwayland_dri3 && !g_nv_xwayland_dri3_software && !g_xdisplay_ready) {
            g_nv_xwayland_dri3_software=1;
            fprintf(stderr,"[waylandd] Xwayland GPU startup failed; retrying with software GLX\n");
        }
        xwayland_generation_lost();g_xwm_failed=0;return;
    }
    uint32_t now=g_now_ms();
    // Never start a new owner until both old children have been reaped. Keep
    // native Wayland alive while retrying; do not remove stale X socket files.
    if(!g_shutdown && g_xrestart_pending && !g_xwayland_pid && !g_xwm_pid && !g_xwayland_client && g_xwm_fd<0 &&
       (int32_t)(now-g_xrestart_at)>=0 && !xwayland_gpu_hold()) {
        g_xrestart_pending=0;
        if(!xwayland_start(g_xrestart_server,g_xrestart_helper,g_xrestart_display))
            xwayland_schedule_restart();
    }
    if(g_xwm_fd>=0 && g_xwm_ready && g_xdisplay_ready && (uint32_t)(now-g_xwm_started_ms)>=30000)
        g_xrestart_delay=1000;
    if ((uint32_t)(now-g_xwm_last_sync)<50) return;
    g_xwm_last_sync=now;
    for (struct brook_xwindow *w=g_xwindows;w;w=w->next) if (w->surface) xwayland_native_sync(w->surface,0);
}
static int xwayland_inherit_fd(int fd) { return fcntl(fd,F_SETFD,0)>=0; }
static int xwayland_start(const char *server,const char *helper,const char *display) {
    if (g_xwayland_client || g_xwm_fd>=0 || g_xwayland_pid || g_xwm_pid) return 0;
    int wayland[2]={-1,-1},wm[2]={-1,-1},control[2]={-1,-1},display_pipe[2]={-1,-1},clip[2]={-1,-1};
    if (socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,wayland) ||
        socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,wm) ||
        socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,control) ||
        socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,display_pipe)) goto fail;
    /* The clipboard bridge is optional: without the pair X11 has no clipboard
     * link, everything else works. */
    if (socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,clip)) { clip[0]=clip[1]=-1; }
    struct wl_client *client=wl_client_create(g_display,wayland[0]);
    if (!client) goto fail;
    wayland[0]=-1;
    if (!xwayland_attach_client(client)) { wl_client_destroy(client);goto fail; }
    g_xwm_failed=0;g_xwm_ready=0;
    g_xwm_started_ms=g_now_ms();
    g_xdisplay_fd=display_pipe[0];display_pipe[0]=-1;
    g_xdisplay_number=atoi(display+1);g_xdisplay_ready=0;g_xdisplay_received=0;
    g_xwm_fd=control[0];control[0]=-1;
    g_xwm_source=wl_event_loop_add_fd(wl_display_get_event_loop(g_display),g_xwm_fd,WL_EVENT_READABLE,xwayland_control_ready,NULL);
    if (!g_xwm_source) goto fail;
    pid_t child=fork();
    if (child<0) goto fail;
    if (!child) {
        char wayland_fd[24],wm_fd[24],display_fd[24];
        snprintf(wayland_fd,sizeof(wayland_fd),"%d",wayland[1]);snprintf(wm_fd,sizeof(wm_fd),"%d",wm[1]);
        snprintf(display_fd,sizeof(display_fd),"%d",display_pipe[1]);
        if (!xwayland_inherit_fd(wayland[1]) || !xwayland_inherit_fd(wm[1]) || !xwayland_inherit_fd(display_pipe[1])) _exit(126);
        setenv("WAYLAND_SOCKET",wayland_fd,1);
        // -displayfd supplies readiness and avoids Xserver's root-only -nolock
        // option, so the owned server can run as the ordinary desktop user.
        // Diagnostic A/B for Xwayland's smart scheduler: Brook currently lacks
        // ITIMER_REAL. Keep the usual scheduler unless explicitly requested.
        const char *dumb_sched=getenv("BROOK_XWAYLAND_DUMB_SCHED");
        int dumb=dumb_sched && !strcmp(dumb_sched,"1");
        const char *software_glx=getenv("BROOK_XWAYLAND_SOFTWARE_GLX");
        int software=g_nv_xwayland_dri3_software || (software_glx && !strcmp(software_glx,"1"));
        if (g_nv_xwayland_dri3_software && setenv("BROOK_XWAYLAND_SOFTWARE_GLX","1",1)) _exit(126);
        if (software && (setenv("LIBGL_DRIVERS_PATH","/nix/profile/lib/dri",1) ||
                         setenv("LIBGL_ALWAYS_SOFTWARE","1",1))) _exit(126);
        char *args[24];unsigned n=0;
        args[n++]=(char *)server;args[n++]=(char *)display;args[n++]="-rootless";
        args[n++]="-wm";args[n++]=wm_fd;args[n++]="-displayfd";args[n++]=display_fd;
        args[n++]="-nolisten";args[n++]="tcp";args[n++]="-noreset";args[n++]="-ac";
        /* Mesa's software X11 WSI sends a frame as PutImage requests cut at the server's
         * maximum request length (16 MB by default), and Xwayland may commit the window
         * between two pieces: a fixed tear line in a 4K game. With a larger limit a frame up
         * to 64 MB is one request, which the server applies atomically. */
        args[n++]="-maxbigreqsize";args[n++]="64";
        if (software) { args[n++]="-shm";args[n++]="+extension";args[n++]="GLX";args[n++]="+iglx"; }
        else { args[n++]="-glamor";args[n++]="gl"; }
        if (dumb) args[n++]="-dumbSched";
        // The X screen stays at device pixels; give its core DPI the output
        // scale so physical-size users (Tk, xdpyinfo) agree with Xft.dpi.
        char dpi[16];
        if (g_output_scale>1) {
            snprintf(dpi,sizeof(dpi),"%u",96*g_output_scale);
            args[n++]="-dpi";args[n++]=dpi;
        }
        args[n]=NULL;
        execv(server,args);
        _exit(127);
    }
    g_xwayland_pid=child;
    child=fork();if (child<0) goto fail;
    if (!child) {
        char wm_fd[24],control_fd[24],generation[32];
        snprintf(wm_fd,sizeof(wm_fd),"%d",wm[0]);snprintf(control_fd,sizeof(control_fd),"%d",control[1]);
        snprintf(generation,sizeof(generation),"%llu",(unsigned long long)g_xwayland_generation);
        if (!xwayland_inherit_fd(wm[0]) || !xwayland_inherit_fd(control[1])) _exit(126);
        // Environment, not argv: an older helper ignores it. Protocol 2 lets
        // the helper send fullscreen requests and BXWM_SCALED windows.
        char scale[16];snprintf(scale,sizeof(scale),"%u",g_output_scale);
        // BROOK_XWM_CLIENT_PID: this waylandd accepts BXWM_CLIENT_PID (a
        // separate opt-in, so an older helper keeps protocol 2).
        if (setenv("BROOK_XWM_PROTOCOL","2",1) || setenv("BROOK_XWM_SCALE",scale,1) ||
            setenv("BROOK_XWM_CLIENT_PID","1",1) || setenv("BROOK_XWM_APP_ID","1",1)) _exit(126);
        if (g_input_trace && setenv("BROOK_XWM_TRACE","1",1)) _exit(126);
        if (clip[1]>=0) {
            char clip_fd[24];snprintf(clip_fd,sizeof(clip_fd),"%d",clip[1]);
            if (!xwayland_inherit_fd(clip[1]) || setenv("BROOK_XWM_CLIPBOARD_FD",clip_fd,1)) _exit(126);
        }
        execl(helper,helper,wm_fd,control_fd,generation,(char *)NULL);_exit(127);
    }
    g_xwm_pid=child;
    close(wayland[1]);close(wm[0]);close(wm[1]);close(control[1]);close(display_pipe[1]);
    if (clip[1]>=0) close(clip[1]);
    if (clip[0]>=0) clipboard_xwm_attach(clip[0]);
    return 1;
fail:
    for (unsigned i=0;i<2;++i) {
        if (wayland[i]>=0) close(wayland[i]);
        if (wm[i]>=0) close(wm[i]);
        if (control[i]>=0) close(control[i]);
        if (display_pipe[i]>=0) close(display_pipe[i]);
        if (clip[i]>=0) close(clip[i]);
    }
    XWM_FAIL("start");xwayland_generation_lost();return 0;
}
#endif
