/* Clipboard against the production handlers and real libwayland clients:
 * a Wayland client's selection reaching the focused client, brook-clip's
 * control socket (SET/GET/TARGETS/CLEAR, refusals, peer uid rule), the
 * brook-xwm channel in both directions, and the wire format. */
#define _GNU_SOURCE
#include <assert.h>
#include <poll.h>
#include <sys/wait.h>
#include <wayland-client.h>
#include <stdarg.h>
static struct wl_client *g_test_focus;
#define CLIP_TEST_FOCUS g_test_focus
static long test_syscall(long,...);
#define syscall test_syscall
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef syscall
static BrookWmDragSample test_drag_sample;
static uint32_t test_press_token,test_drag_origin;
static unsigned test_drag_ends;
static int test_drag_held;
static long test_drag_cursor=-1;
static unsigned test_drag_cursor_reports;
static long test_syscall(long number,...) {
    va_list args;
    va_start(args,number);
    long result=0;
    if (number==BROOK_SYS_WM_POINTER_CAPTURE) {
        long wm=va_arg(args,long), op=va_arg(args,long), token=va_arg(args,long);
        if (op==BROOK_WM_DRAG_FEEDBACK) {
            long bits=va_arg(args,long);
            if (wm!=test_drag_origin || token!=test_press_token || !test_drag_held ||
                bits>BROOK_WM_DRAG_CURSOR_MASK) result=-1;
            else { test_drag_cursor=bits;++test_drag_cursor_reports; }
        } else if (op==BROOK_WM_DRAG_BEGIN || op==BROOK_WM_DRAG_SAMPLE || op==BROOK_WM_DRAG_END) {
            if (wm!=test_drag_origin || !token || token!=test_press_token) result=-1;
            else if (op==BROOK_WM_DRAG_BEGIN) {
                if (test_drag_held) result=-1;
                else test_drag_held=1;
            } else if (!test_drag_held) result=-1;
            else if (op==BROOK_WM_DRAG_SAMPLE) {
                BrookWmDragSample *sample=(void *)va_arg(args,long);
                *sample=test_drag_sample;
            } else {
                test_drag_held=0;
                ++test_drag_ends;
            }
        }
    } else if (number==BROOK_SYS_WM_WINDOW_STATE) {
        long wm=va_arg(args,long);(void)va_arg(args,long);
        BrookWindowState *state=(void *)va_arg(args,long);
        *state=(BrookWindowState){.version=BROOK_WINDOW_STATE_VERSION,.window=wm,
                                  .incarnation=1000u+wm,.width=400,.height=400};
    }
    va_end(args);
    return result;
}

static struct wl_display *server;
static struct wl_event_loop *loop;
struct peer {
    struct wl_display *display;struct wl_client *server_side;
    struct wl_data_device_manager *manager;struct wl_data_device *device;
    struct wl_seat *seat;
    struct wl_compositor *compositor;
    struct wl_data_offer *pending,*selection,*drag_offer;
    uint32_t drag_serial,drag_action;
    unsigned drag_enters,drag_motions,drag_leaves,drag_drops,drag_finished;
    char offered[8][64];unsigned offered_count;unsigned selections;
    /* As a source: */
    char sent_mime[64];int sent_fd;unsigned cancelled;
};
static void pump(struct peer **peers,unsigned count) {
    for (unsigned round=0;round<8;++round) {
        for (unsigned i=0;i<count;++i) wl_display_flush(peers[i]->display);
        wl_event_loop_dispatch(loop,0);
        wl_display_flush_clients(server);
        for (unsigned i=0;i<count;++i) {
            struct wl_display *d=peers[i]->display;
            while (wl_display_prepare_read(d)) wl_display_dispatch_pending(d);
            struct pollfd p={wl_display_get_fd(d),POLLIN,0};
            if (poll(&p,1,0)>0) wl_display_read_events(d); else wl_display_cancel_read(d);
            wl_display_dispatch_pending(d);
        }
    }
}
static void offer_offer(void *data,struct wl_data_offer *offer,const char *mime) {
    struct peer *p=data;(void)offer;
    if (p->offered_count<8) snprintf(p->offered[p->offered_count++],64,"%s",mime);
}
static void offer_source_actions(void *d,struct wl_data_offer *o,uint32_t a) { (void)d;(void)o;(void)a; }
static void offer_action(void *d,struct wl_data_offer *o,uint32_t a) {
    struct peer *p=d;
    if (o==p->drag_offer) p->drag_action=a;
}
static const struct wl_data_offer_listener offer_listener={offer_offer,offer_source_actions,offer_action};
static void device_data_offer(void *data,struct wl_data_device *device,struct wl_data_offer *offer) {
    struct peer *p=data;(void)device;
    p->pending=offer;p->offered_count=0;
    wl_data_offer_add_listener(offer,&offer_listener,p);
}
static void device_enter(void *d,struct wl_data_device *dev,uint32_t s,struct wl_surface *su,wl_fixed_t x,wl_fixed_t y,struct wl_data_offer *o) {
    struct peer *p=d;
    (void)dev;(void)su;(void)x;(void)y;
    p->drag_offer=o;p->drag_serial=s;p->drag_action=0;++p->drag_enters;
}
static void device_leave(void *d,struct wl_data_device *dev) {
    struct peer *p=d;(void)dev;++p->drag_leaves;
    if (p->drag_offer) wl_data_offer_destroy(p->drag_offer);
    p->drag_offer=NULL;
}
static void device_motion(void *d,struct wl_data_device *dev,uint32_t t,wl_fixed_t x,wl_fixed_t y) {
    struct peer *p=d;
    (void)dev;(void)t;(void)x;(void)y;
    assert(p->drag_offer);
    ++p->drag_motions;
}
static void device_drop(void *d,struct wl_data_device *dev) { ++((struct peer *)d)->drag_drops;(void)dev; }
static void device_selection(void *data,struct wl_data_device *device,struct wl_data_offer *offer) {
    struct peer *p=data;(void)device;
    if (p->selection && p->selection!=offer) wl_data_offer_destroy(p->selection);
    p->selection=offer;++p->selections;
    if (!offer) p->offered_count=0;
}
static const struct wl_data_device_listener device_listener={device_data_offer,device_enter,device_leave,
    device_motion,device_drop,device_selection};
static void source_target(void *d,struct wl_data_source *s,const char *m) { (void)d;(void)s;(void)m; }
static void source_send(void *data,struct wl_data_source *s,const char *mime,int32_t fd) {
    struct peer *p=data;(void)s;snprintf(p->sent_mime,sizeof(p->sent_mime),"%s",mime);p->sent_fd=fd;
}
static void source_cancelled(void *data,struct wl_data_source *s) { struct peer *p=data;++p->cancelled;wl_data_source_destroy(s); }
static void source_dnd_drop(void *d,struct wl_data_source *s) { (void)d;(void)s; }
static void source_dnd_finished(void *d,struct wl_data_source *s) {
    ++((struct peer *)d)->drag_finished;
    wl_data_source_destroy(s);
}
static void source_action(void *d,struct wl_data_source *s,uint32_t a) { (void)d;(void)s;(void)a; }
static const struct wl_data_source_listener source_listener={source_target,source_send,source_cancelled,
    source_dnd_drop,source_dnd_finished,source_action};
static void registry_global(void *data,struct wl_registry *registry,uint32_t name,const char *interface,uint32_t version) {
    struct peer *p=data;(void)version;
    if (!strcmp(interface,"wl_data_device_manager"))
        p->manager=wl_registry_bind(registry,name,&wl_data_device_manager_interface,3);
    if (!strcmp(interface,"wl_seat")) p->seat=wl_registry_bind(registry,name,&wl_seat_interface,1);
    if (!strcmp(interface,"wl_compositor")) p->compositor=wl_registry_bind(registry,name,&wl_compositor_interface,4);
}
static void registry_remove(void *d,struct wl_registry *r,uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener registry_listener={registry_global,registry_remove};
static void connect_peer(struct peer *p) {
    memset(p,0,sizeof(*p));p->sent_fd=-1;
    int sockets[2];assert(socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,sockets)==0);
    p->server_side=wl_client_create(server,sockets[0]);assert(p->server_side);
    p->display=wl_display_connect_to_fd(sockets[1]);assert(p->display);
    struct wl_registry *registry=wl_display_get_registry(p->display);
    wl_registry_add_listener(registry,&registry_listener,p);
    struct peer *one[1]={p};pump(one,1);
    assert(p->manager && p->seat);
    p->device=wl_data_device_manager_get_data_device(p->manager,p->seat);
    wl_data_device_add_listener(p->device,&device_listener,p);
    pump(one,1);
}
static int has_offer(const struct peer *p,const char *mime) {
    for (unsigned i=0;i<p->offered_count;++i) if (!strcmp(p->offered[i],mime)) return 1;
    return 0;
}
/* Reads a pipe to EOF while pumping the server (its writers are async). */
static size_t drain(int fd,char *out,size_t capacity,struct peer **peers,unsigned count) {
    size_t used=0;
    int flags=fcntl(fd,F_GETFL);fcntl(fd,F_SETFL,flags|O_NONBLOCK);
    for (unsigned spins=0;spins<20000;++spins) {
        pump(peers,count);
        ssize_t n=read(fd,out+used,capacity-used);
        if (n==0) break;
        if (n>0) { used+=(size_t)n;continue; }
        if (errno==ECONNRESET) break;   /* refusal closed with request bytes unread */
        if (errno!=EAGAIN) { fprintf(stderr,"drain: %s (used %zu)\n",strerror(errno),used);abort(); }
    }
    close(fd);return used;
}
static int control(const char *request,size_t length,char *reply,size_t capacity,size_t *got,
                   struct peer **peers,unsigned count) {
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);assert(fd>=0);
    struct sockaddr_un a={.sun_family=AF_UNIX};snprintf(a.sun_path,sizeof(a.sun_path),"%s",g_clip.path);
    if (connect(fd,(struct sockaddr *)&a,sizeof(a))) { close(fd);return 0; }
    for (size_t sent=0;sent<length;) {
        pump(peers,count);
        ssize_t n=send(fd,request+sent,length-sent,MSG_DONTWAIT);
        if (n>0) sent+=(size_t)n; else assert(errno==EAGAIN);
    }
    *got=drain(fd,reply,capacity,peers,count);
    return 1;
}

static uint32_t x_test_releases;
static void x_test_button(void *data,struct wl_pointer *pointer,uint32_t serial,
                          uint32_t time,uint32_t button,uint32_t state) {
    (void)data;(void)pointer;(void)serial;(void)time;
    if (button==0x110 && state==WL_POINTER_BUTTON_STATE_RELEASED) ++x_test_releases;
}
static const struct wl_pointer_listener x_pointer_events={.button=x_test_button};
static struct xdnd_packet read_drag_packet(int socket,uint32_t wanted,int *fd) {
    char message[CLIP_WIRE_MAX];
    struct xdnd_packet packet;
    for (;;) {
        const ssize_t n=clip_wire_receive(socket,message,sizeof(message),fd);
        assert(n>0 && xdnd_decode(message,(size_t)n,*fd,&packet));
        if (packet.operation==wanted) return packet;
        assert(*fd<0);
    }
}
static void test_wayland_inbound(struct peer *a,struct peer *b,struct peer **both) {
    int proxy[2];assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,proxy)==0);
    clipboard_xwm_attach(proxy[0]);
    struct wl_surface *source=wl_compositor_create_surface(a->compositor);
    struct wl_surface *target=wl_compositor_create_surface(b->compositor);
    struct wl_pointer *x_pointer=wl_seat_get_pointer(a->seat);
    wl_pointer_add_listener(x_pointer,&x_pointer_events,NULL);
    pump(both,2);
    struct brook_surface *x=wl_resource_get_user_data(
        wl_client_get_object(a->server_side,wl_proxy_get_id((struct wl_proxy *)source)));
    struct brook_surface *native=wl_resource_get_user_data(
        wl_client_get_object(b->server_side,wl_proxy_get_id((struct wl_proxy *)target)));
    struct brook_seat_client *seat=seat_for_resource(
        wl_client_get_object(a->server_side,wl_proxy_get_id((struct wl_proxy *)a->seat)));
    struct brook_xwindow xwindow={.surface=x,.state={.window=202,.flags=BXWM_MAPPED,.serial=42}};
    x->role=4;x->wm_id=3;x->xwindow=&xwindow;x->xwayland_serial=42;
    x->xwayland_generation=g_xwayland_generation;native->wm_id=4;
    g_xwayland_client=a->server_side;
    seat->buttons=1;seat->drag_press_serial=111;seat->drag_press_surface=x->resource;
    seat->drag_press_window=3;seat->drag_press_token=141;
    test_drag_origin=3;test_press_token=141;
    test_drag_sample=(BrookWmDragSample){.target=3,.target_incarnation=1003,.revision=1,
        .state=BROOK_WM_DRAG_HELD,.local_x=20,.local_y=20};

    test_drag_cursor=-1;
    int fd=-1;const uint32_t owner=203;
    assert(xdnd_send(proxy[1],XDND_IN_SOURCE,46,owner,0,0,0,1,-1));pump(both,2);
    struct xdnd_packet packet=read_drag_packet(proxy[1],XDND_IN_CLAIM,&fd);
    assert(packet.peer==202 && packet.window==owner && !dnd_active());
    assert(xdnd_send(proxy[1],XDND_IN_READY,45,owner,0,0,0,1,-1));pump(both,2);
    assert(!dnd_active());
    assert(xdnd_send(proxy[1],XDND_IN_READY,46,owner,0,0,0,1,-1));pump(both,2);
    packet=read_drag_packet(proxy[1],XDND_IN_ROUTE,&fd);
    assert(dnd_active() && !packet.accepted && !x_test_releases);

    test_drag_sample.target=4;test_drag_sample.target_incarnation=1004;
    ++test_drag_sample.revision;
    dnd_pump_route(40);pump(both,2);
    packet=read_drag_packet(proxy[1],XDND_IN_ROUTE,&fd);
    assert(packet.accepted && !b->drag_offer);
    /* Types unknown yet: no drag cursor report (the kernel keeps the grab hand). */
    assert(test_drag_cursor==-1);
    const unsigned motions=b->drag_motions;
    assert(xdnd_send(proxy[1],XDND_IN_TYPES,46,owner,XDND_URI,0,0,0,-1));pump(both,2);
    assert(b->drag_offer && has_offer(b,"text/uri-list") && b->drag_motions==motions+1);
    assert(test_drag_cursor==(BROOK_WM_DRAG_CURSOR_KNOWN|BROOK_WM_DRAG_CURSOR_FILE));
    const uint32_t copy=WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    wl_data_offer_accept(b->drag_offer,b->drag_serial,"text/uri-list");
    wl_data_offer_set_actions(b->drag_offer,copy,copy);
    pump(both,2);
    do packet=read_drag_packet(proxy[1],XDND_IN_ACCEPT,&fd);while (!packet.accepted);
    /* An X file drag over an accepting native target: the copy hand. */
    assert(test_drag_cursor==(BROOK_WM_DRAG_CURSOR_KNOWN|BROOK_WM_DRAG_CURSOR_FILE|BROOK_WM_DRAG_CURSOR_COPY));
    const unsigned drops=b->drag_drops;
    assert(xdnd_send(proxy[1],XDND_IN_DROP,46,owner,0,0,0,0,-1));pump(both,2);
    assert(b->drag_drops==drops && !x_test_releases);

    test_drag_sample.state=BROOK_WM_DRAG_RELEASED;++test_drag_sample.revision;
    dnd_pump_route(41);pump(both,2);
    packet=read_drag_packet(proxy[1],XDND_IN_RELEASE,&fd);
    assert(packet.accepted && x_test_releases==1 && !dnd_pointer_owned());
    assert(xdnd_send(proxy[1],XDND_IN_DROP,46,owner,0,0,0,0,-1));pump(both,2);
    assert(b->drag_drops==drops+1);

    int pipes[2];assert(pipe2(pipes,O_CLOEXEC)==0);
    wl_data_offer_receive(b->drag_offer,"text/uri-list",pipes[1]);close(pipes[1]);pump(both,2);
    packet=read_drag_packet(proxy[1],XDND_IN_FETCH,&fd);
    assert(packet.formats==XDND_URI && fd>=0);
    static const char uri[]="file:///data/home/X%20sender.png\r\n";
    assert(write(fd,uri,sizeof(uri)-1)==sizeof(uri)-1);close(fd);
    char result[128];size_t count=drain(pipes[0],result,sizeof(result),both,2);
    assert(count==sizeof(uri)-1 && !memcmp(result,uri,count));
    wl_data_offer_finish(b->drag_offer);
    wl_data_offer_destroy(b->drag_offer);b->drag_offer=NULL;
    pump(both,2);
    packet=read_drag_packet(proxy[1],XDND_IN_FINISH,&fd);
    assert(packet.accepted && !g_dnd.source && g_clip.kind==CLIP_NONE);
    clipboard_xwm_attach(-1);close(proxy[1]);
    x->wm_id=native->wm_id=0;x->xwindow=NULL;x->role=0;g_xwayland_client=NULL;
    wl_pointer_destroy(x_pointer);
    wl_surface_destroy(source);wl_surface_destroy(target);pump(both,2);
    printf("WAYLAND_XDND_X2W_PASS exact native press binding, pre-release drop rejected, escaped URI transfer\n");
}

static void test_wire(void) {
    const char *mimes[]={"text/plain;charset=utf-8","bad mime","image/png","noslash"};
    char out[CLIP_WIRE_MAX];size_t n=clip_wire_format(out,sizeof(out),CLIP_WIRE_OFFER,mimes,4);
    struct clip_wire_parsed parsed;
    assert(clip_wire_parse(out,n,&parsed) && parsed.type=='O' && parsed.count==2);
    assert(!strcmp(parsed.mimes[0],"text/plain;charset=utf-8") && !strcmp(parsed.mimes[1],"image/png"));
    n=clip_wire_format(out,sizeof(out),CLIP_WIRE_OFFER,NULL,0);
    assert(n==1 && clip_wire_parse(out,n,&parsed) && parsed.count==0);
    n=clip_wire_format(out,12,CLIP_WIRE_OFFER,mimes,4);      /* only what fits, whole */
    assert(n==11 && clip_wire_parse(out,n,&parsed) && parsed.count==1 && !strcmp(parsed.mimes[0],"image/png"));
    assert(!clip_wire_mime_valid("a/") && clip_wire_mime_valid("image/png") && !clip_wire_mime_valid("image/png\n"));
    assert(clip_peer_allowed(1000,1000) && clip_peer_allowed(0,1000) && !clip_peer_allowed(1001,1000));
    assert(!clip_peer_allowed(1000,0) && clip_peer_allowed(0,0));
}

int main(void) {
    signal(SIGPIPE,SIG_IGN);
    test_wire();
    server=wl_display_create();assert(server);g_display=server;
    loop=wl_display_get_event_loop(server);
    assert(wl_global_create(server,&wl_data_device_manager_interface,3,NULL,ddm_bind));
    assert(wl_global_create(server,&wl_seat_interface,1,NULL,seat_bind));
    assert(wl_global_create(server,&wl_compositor_interface,4,NULL,compositor_bind));
    char dir[]="/tmp/brook-clip-test-XXXXXX";assert(mkdtemp(dir));
    assert(clipboard_listen(dir,"wayland-test"));
    struct stat st;assert(stat(g_clip.path,&st)==0 && (st.st_mode&0777)==0600);

    struct peer a,b;connect_peer(&a);connect_peer(&b);
    struct peer *both[2]={&a,&b};
    g_test_focus=b.server_side;

    /* 1. A Wayland client's selection reaches the focused client only. */
    struct wl_data_source *source=wl_data_device_manager_create_data_source(a.manager);
    wl_data_source_add_listener(source,&source_listener,&a);
    wl_data_source_offer(source,"text/plain;charset=utf-8");wl_data_source_offer(source,"text/plain");
    wl_data_device_set_selection(a.device,source,1);
    pump(both,2);
    assert(b.selection && b.selection==b.pending && has_offer(&b,"text/plain") && has_offer(&b,"text/plain;charset=utf-8"));
    assert(!a.selection);
    int pipe_fds[2];assert(pipe2(pipe_fds,O_CLOEXEC)==0);
    wl_data_offer_receive(b.selection,"text/plain",pipe_fds[1]);close(pipe_fds[1]);
    pump(both,2);
    assert(!strcmp(a.sent_mime,"text/plain") && a.sent_fd>=0);
    assert(write(a.sent_fd,"hello",5)==5);close(a.sent_fd);a.sent_fd=-1;
    char buffer[256];size_t got=drain(pipe_fds[0],buffer,sizeof(buffer),both,2);
    assert(got==5 && !memcmp(buffer,"hello",5));
    /* A type that is not offered is refused with EOF. */
    assert(pipe2(pipe_fds,O_CLOEXEC)==0);
    wl_data_offer_receive(b.selection,"image/png",pipe_fds[1]);close(pipe_fds[1]);
    assert(drain(pipe_fds[0],buffer,sizeof(buffer),both,2)==0 && !a.sent_mime[5+5]);

    /* 2. A focus change tells the newly focused client. */
    g_test_focus=a.server_side;clipboard_focus(a.server_side);pump(both,2);
    assert(a.selection && has_offer(&a,"text/plain"));
    g_test_focus=b.server_side;

    /* 3. The brook-xwm channel learns of Wayland-side selections. */
    int xwm[2];assert(socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,xwm)==0);
    clipboard_xwm_attach(xwm[0]);
    char message[CLIP_WIRE_MAX];int passed=-1;
    ssize_t n=clip_wire_receive(xwm[1],message,sizeof(message),&passed);
    struct clip_wire_parsed parsed;
    assert(n>0 && passed<0 && clip_wire_parse(message,(size_t)n,&parsed) && parsed.type=='O' && parsed.count==2);

    /* 4. brook-clip SET replaces it: A's source is cancelled, B and X learn. */
    static const char png[]="\x89PNG\r\n\x1a\nfake-image-bytes";
    char request[256];size_t length=(size_t)snprintf(request,sizeof(request),"SET %zu image/png\n",sizeof(png)-1);
    memcpy(request+length,png,sizeof(png)-1);length+=sizeof(png)-1;
    char reply[512];
    assert(control(request,length,reply,sizeof(reply),&got,both,2) && got==3 && !memcmp(reply,"OK\n",3));
    assert(a.cancelled==1 && g_clip.kind==CLIP_INTERNAL);
    assert(b.selection && has_offer(&b,"image/png") && b.offered_count==1);
    n=clip_wire_receive(xwm[1],message,sizeof(message),&passed);
    assert(n>0 && clip_wire_parse(message,(size_t)n,&parsed) && parsed.type=='O' && parsed.count==1 &&
           !strcmp(parsed.mimes[0],"image/png"));
    assert(pipe2(pipe_fds,O_CLOEXEC)==0);
    wl_data_offer_receive(b.selection,"image/png",pipe_fds[1]);close(pipe_fds[1]);
    got=drain(pipe_fds[0],buffer,sizeof(buffer),both,2);
    assert(got==sizeof(png)-1 && !memcmp(buffer,png,got));
    /* GET and TARGETS over the control socket. */
    assert(control("GET image/png\n",14,reply,sizeof(reply),&got,both,2) && got==sizeof(png)-1 && !memcmp(reply,png,got));
    assert(control("GET text/plain\n",15,reply,sizeof(reply),&got,both,2) && got==0);
    assert(control("TARGETS\n",8,reply,sizeof(reply),&got,both,2) && got==10 && !memcmp(reply,"image/png\n",10));
    /* An X client asks for the PNG (helper "W" with its pipe). */
    assert(pipe2(pipe_fds,O_CLOEXEC)==0);
    const char *one[1]={"image/png"};
    n=(ssize_t)clip_wire_format(message,sizeof(message),CLIP_WIRE_REQUEST,one,1);
    assert(clip_wire_send(xwm[1],message,(size_t)n,pipe_fds[1])==n);close(pipe_fds[1]);
    got=drain(pipe_fds[0],buffer,sizeof(buffer),both,2);
    assert(got==sizeof(png)-1 && !memcmp(buffer,png,got));
    /* Large payloads stream through the non-blocking writer. */
    {
        const size_t big=3u<<20;char *data=malloc(big+64);assert(data);
        size_t header=(size_t)snprintf(data,64,"SET %zu image/png\n",big);
        for (size_t i=0;i<big;++i) data[header+i]=(char)(i*131u>>3);
        char *out=malloc(big+1);assert(out);
        assert(control(data,header+big,reply,sizeof(reply),&got,both,2) && got==3);
        assert(control("GET image/png\n",14,out,big+1,&got,both,2) && got==big && !memcmp(out,data+header,big));
        free(out);free(data);
        n=clip_wire_receive(xwm[1],message,sizeof(message),&passed);assert(n>0);
    }
    /* Refusals. */
    assert(control("SET 999999999999 image/png\n",27,reply,sizeof(reply),&got,both,2) && !memcmp(reply,"ERR size\n",9));
    assert(control("SET 1 notamime\nx",16,reply,sizeof(reply),&got,both,2) && !memcmp(reply,"ERR mime\n",9));
    assert(control("BOGUS\n",6,reply,sizeof(reply),&got,both,2) && !memcmp(reply,"ERR command\n",12));
    assert(g_clip.kind==CLIP_INTERNAL);
    /* Text set as utf-8 is also offered as plain text. */
    assert(control("SET 2 text/plain;charset=utf-8\nhi",33,reply,sizeof(reply),&got,both,2) && got==3);
    assert(has_offer(&b,"text/plain") && has_offer(&b,"text/plain;charset=utf-8"));
    n=clip_wire_receive(xwm[1],message,sizeof(message),&passed);assert(n>0);

    /* 5. An X client takes CLIPBOARD: Wayland clients see its types and the
     * bytes come from the helper ("F" with the pipe). */
    const char *x_types[2]={"text/plain;charset=utf-8","text/plain"};
    n=(ssize_t)clip_wire_format(message,sizeof(message),CLIP_WIRE_X_OWNER,x_types,2);
    assert(clip_wire_send(xwm[1],message,(size_t)n,-1)==n);
    unsigned before=b.selections;pump(both,2);
    assert(g_clip.kind==CLIP_X11 && b.selections>before && has_offer(&b,"text/plain"));
    assert(pipe2(pipe_fds,O_CLOEXEC)==0);
    wl_data_offer_receive(b.selection,"text/plain",pipe_fds[1]);close(pipe_fds[1]);
    pump(both,2);
    n=clip_wire_receive(xwm[1],message,sizeof(message),&passed);
    assert(n>0 && passed>=0 && clip_wire_parse(message,(size_t)n,&parsed) && parsed.type=='F' &&
           parsed.count==1 && !strcmp(parsed.mimes[0],"text/plain"));
    assert(write(passed,"from-x",6)==6);close(passed);
    got=drain(pipe_fds[0],buffer,sizeof(buffer),both,2);
    assert(got==6 && !memcmp(buffer,"from-x",6));
    /* While X owns it, waylandd does not echo an offer back to the helper. */
    assert(clip_wire_receive(xwm[1],message,sizeof(message),&passed)<0 && errno==EAGAIN);
    /* The X owner goes: the selection is empty. */
    message[0]=CLIP_WIRE_X_GONE;assert(clip_wire_send(xwm[1],message,1,-1)==1);
    pump(both,2);
    assert(g_clip.kind==CLIP_NONE && !b.selection);
    /* An X selection dies with its helper generation. */
    n=(ssize_t)clip_wire_format(message,sizeof(message),CLIP_WIRE_X_OWNER,x_types,1);
    assert(clip_wire_send(xwm[1],message,(size_t)n,-1)==n);pump(both,2);
    assert(g_clip.kind==CLIP_X11);
    clipboard_xwm_attach(-1);assert(g_clip.kind==CLIP_NONE && g_clip.xwm_fd<0);
    close(xwm[1]);

    /* 6. Drag between distinct Wayland clients. The kernel route is
     * mocked here, including a non-client terminal and an incarnation change. */
    struct wl_surface *drag_surfaces[2]={wl_compositor_create_surface(a.compositor),
                                         wl_compositor_create_surface(b.compositor)};
    pump(both,2);
    struct broker_drag_test {
        struct brook_surface *a,*b;
        struct brook_seat_client *seat;
    } drag={
        wl_resource_get_user_data(wl_client_get_object(a.server_side,wl_proxy_get_id((struct wl_proxy *)drag_surfaces[0]))),
        wl_resource_get_user_data(wl_client_get_object(b.server_side,wl_proxy_get_id((struct wl_proxy *)drag_surfaces[1]))),
        seat_for_resource(wl_client_get_object(a.server_side,wl_proxy_get_id((struct wl_proxy *)a.seat))),
    };
    assert(drag.a && drag.b && drag.seat);
    drag.a->wm_id=1;drag.b->wm_id=2;
    test_drag_origin=1;
    const char uri[]="file:///data/home/Pictures/Two%20Words.png\r\n";
    const uint32_t copy=WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    for (unsigned arm=0;arm<7;++arm) {
        unsigned cancelled=a.cancelled, ends=test_drag_ends, drops=b.drag_drops;
        uint64_t selection_generation=g_clip.generation;
        source=wl_data_device_manager_create_data_source(a.manager);
        wl_data_source_add_listener(source,&source_listener,&a);
        wl_data_source_offer(source,"text/uri-list");
        wl_data_source_set_actions(source,copy);
        drag.seat->buttons=1;
        drag.seat->drag_press_serial=89+arm;
        drag.seat->drag_press_token=100+arm;
        drag.seat->drag_press_window=1;
        drag.seat->drag_press_surface=drag.a->resource;
        test_press_token=100+arm;
        test_drag_sample=(BrookWmDragSample){.target=1,.target_incarnation=1001,
            .revision=1,.state=BROOK_WM_DRAG_HELD,.local_x=10,.local_y=20};
        wl_data_device_start_drag(a.device,source,drag_surfaces[0],NULL,arm==0?1:89+arm);
        pump(both,2);
        if (arm==0) {
            assert(a.cancelled==cancelled+1 && !test_drag_held && !dnd_active());
            continue;
        }
        assert(dnd_active() && test_drag_held && a.drag_offer);
        /* Over its own source, which has not accepted: a file hand, no drop. */
        assert(test_drag_cursor==(BROOK_WM_DRAG_CURSOR_KNOWN|BROOK_WM_DRAG_CURSOR_FILE));
        test_drag_sample.target=2;
        test_drag_sample.target_incarnation=arm==5?2002:1002;
        ++test_drag_sample.revision;
        dnd_pump_route(30);
        pump(both,2);
        if (arm!=5) {
            assert(b.drag_offer && has_offer(&b,"text/uri-list"));
            wl_data_offer_accept(b.drag_offer,b.drag_serial,arm==3?"image/png":"text/uri-list");
            uint32_t action=arm==4?WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE:copy;
            wl_data_offer_set_actions(b.drag_offer,action,action);
            pump(both,2);
            if (arm==1) assert(b.drag_action==copy);
            /* Copy accepted (arm 1); a refused MIME (3) or an unsupported move (4) stays no-drop. */
            const long accepted=BROOK_WM_DRAG_CURSOR_KNOWN|BROOK_WM_DRAG_CURSOR_FILE|BROOK_WM_DRAG_CURSOR_COPY;
            if (arm==1) assert(test_drag_cursor==accepted);
            if (arm==3 || arm==4)
                assert(test_drag_cursor==(BROOK_WM_DRAG_CURSOR_KNOWN|BROOK_WM_DRAG_CURSOR_FILE));
        }
        if (arm==2) test_drag_sample.target=0; /* Release in shell or other provider. */
        if (arm==6) {
            wl_surface_destroy(drag_surfaces[1]);
            pump(both,2);
            assert(!dnd_active() && !test_drag_held && a.cancelled==cancelled+1);
            assert(test_drag_ends==ends+1 && b.drag_drops==drops);
            continue;
        }
        test_drag_sample.state=BROOK_WM_DRAG_RELEASED;
        ++test_drag_sample.revision;
        dnd_pump_route(31);
        pump(both,2);
        assert(!dnd_active() && !test_drag_held && test_drag_ends==ends+1);
        assert(g_clip.generation==selection_generation);
        if (arm!=1) {
            assert(b.drag_drops==drops && a.cancelled==cancelled+1);
            continue;
        }
        assert(b.drag_drops==drops+1 && a.cancelled==cancelled);
        assert(pipe2(pipe_fds,O_CLOEXEC)==0);
        wl_data_offer_receive(b.drag_offer,"text/uri-list",pipe_fds[1]);close(pipe_fds[1]);
        pump(both,2);
        assert(!strcmp(a.sent_mime,"text/uri-list") && a.sent_fd>=0);
        assert(write(a.sent_fd,uri,sizeof(uri)-1)==(ssize_t)(sizeof(uri)-1));close(a.sent_fd);a.sent_fd=-1;
        got=drain(pipe_fds[0],buffer,sizeof(buffer),both,2);
        assert(got==sizeof(uri)-1 && !memcmp(buffer,uri,got));
        wl_data_offer_finish(b.drag_offer);
        wl_data_offer_destroy(b.drag_offer);b.drag_offer=NULL;
        pump(both,2);
        assert(a.drag_finished==1 && !g_dnd.source);
    }
    drag.a->wm_id=0;
    wl_surface_destroy(drag_surfaces[0]);
    pump(both,2);
    printf("WAYLAND_DND_TEST_PASS uri-list, accepted drop, stale press, outside release, incompatible offer, recycled and destroyed targets\n");

    test_wayland_inbound(&a,&b,both);

    /* 7. CLEAR, and a Wayland source that goes away clears its selection. */
    assert(control("SET 1 text/plain\nz",18,reply,sizeof(reply),&got,both,2) && got==3);
    assert(control("CLEAR\n",6,reply,sizeof(reply),&got,both,2) && got==3 && g_clip.kind==CLIP_NONE);
    source=wl_data_device_manager_create_data_source(a.manager);
    wl_data_source_add_listener(source,&source_listener,&a);
    wl_data_source_offer(source,"text/plain");wl_data_device_set_selection(a.device,source,2);
    pump(both,2);assert(g_clip.kind==CLIP_CLIENT && b.selection);
    wl_data_source_destroy(source);pump(both,2);
    assert(g_clip.kind==CLIP_NONE && !b.selection);
    /* A client that disconnects with the selection clears it too. */
    source=wl_data_device_manager_create_data_source(a.manager);
    wl_data_source_offer(source,"text/plain");wl_data_device_set_selection(a.device,source,3);
    pump(both,2);assert(g_clip.kind==CLIP_CLIENT);
    wl_display_disconnect(a.display);
    for (unsigned i=0;i<20 && g_clip.kind!=CLIP_NONE;++i) { struct peer *only[1]={&b};pump(only,1); }
    assert(g_clip.kind==CLIP_NONE);

    /* 8. The brook-clip CLI (built beside this test) end to end. */
    if (access("./brook-clip",X_OK)==0) {
        char file[300];snprintf(file,sizeof(file),"%s/shot.png",dir);
        FILE *f=fopen(file,"wb");assert(f && fwrite(png,1,sizeof(png)-1,f)==sizeof(png)-1);fclose(f);
        struct peer *only[1]={&b};
        const char *argv_set[]={"./brook-clip","--file",file,NULL};
        const char *argv_get[]={"./brook-clip","--get","image/png",NULL};
        for (unsigned step=0;step<2;++step) {
            int out[2];assert(pipe2(out,O_CLOEXEC)==0);
            pid_t child=fork();assert(child>=0);
            if (!child) {
                dup2(out[1],1);
                setenv("XDG_RUNTIME_DIR",dir,1);setenv("WAYLAND_DISPLAY","wayland-test",1);
                execv("./brook-clip",(char *const *)(step?argv_get:argv_set));_exit(127);
            }
            close(out[1]);
            got=drain(out[0],buffer,sizeof(buffer),only,1);
            int status=0;assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
            if (step) assert(got==sizeof(png)-1 && !memcmp(buffer,png,got));
            else assert(g_clip.kind==CLIP_INTERNAL && has_offer(&b,"image/png") && b.offered_count==1);
        }
        unlink(file);
        printf("BROOK_CLIP_CLI_PASS set from a .png file, get\n");
    }

    wl_display_disconnect(b.display);
    clipboard_unlink();rmdir(dir);
    printf("CLIPBOARD_TEST_PASS selection, control socket, X11 channel, wire\n");
    return 0;
}
