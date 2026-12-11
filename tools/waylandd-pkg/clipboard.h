/* Clipboard (CLIPBOARD selection only; no primary selection).
 *
 * waylandd keeps one current selection, from one of three sources:
 *   CLIP_CLIENT    a Wayland client's wl_data_source (set_selection);
 *   CLIP_INTERNAL  bytes waylandd holds itself, set over the control socket
 *                  by brook-clip (the snip worker's screenshot, Photos' Copy).
 *                  It outlives the program that set it, as on Windows;
 *   CLIP_X11       an X client owns CLIPBOARD; brook-xwm fetches on demand.
 *
 * The focused Wayland client gets a wl_data_offer for it on every change and
 * on keyboard enter. brook-xwm mirrors a Wayland-side selection into X11
 * CLIPBOARD (it owns the selection and asks waylandd for the bytes) and
 * reports X owners back, over a private SOCK_SEQPACKET pair (CLIP_WIRE_*).
 *
 * Control socket: <runtime dir>/<WAYLAND_DISPLAY>-clipboard (an absolute
 * WAYLAND_DISPLAY: that path + "-clipboard"), mode 0600, and
 * every connection's SO_PEERCRED uid must be waylandd's own or root. One
 * command per connection, a header line then raw bytes:
 *   SET <size> <mime> [<mime>...]\n<size bytes>  -> "OK\n" | "ERR <why>\n"
 *   GET <mime>\n                                 -> the bytes, then EOF
 *   TARGETS\n                                    -> one mime per line, EOF
 *   CLEAR\n                                      -> "OK\n"
 */
#ifndef BROOK_WAYLANDD_CLIPBOARD_H
#define BROOK_WAYLANDD_CLIPBOARD_H
#include <sys/un.h>
#include "clipboard-wire.h"

enum { CLIP_NONE, CLIP_CLIENT, CLIP_INTERNAL, CLIP_X11 };
#define CLIP_MAX_BYTES (96u<<20)
#define CLIP_MAX_WRITERS 32
#define CLIP_MAX_CONNECTIONS 8

struct clip_buffer { unsigned refs; size_t size; uint8_t data[]; };
static struct clip_buffer *clip_buffer_new(size_t size) {
    struct clip_buffer *b=malloc(sizeof(*b)+(size?size:1));
    if (b) { b->refs=1;b->size=size; }
    return b;
}
static void clip_buffer_unref(struct clip_buffer *b) { if (b && !--b->refs) free(b); }

struct clip_mimes { char *names[CLIP_WIRE_MAX_MIMES]; unsigned count; };
static void clip_mimes_clear(struct clip_mimes *m) {
    for (unsigned i=0;i<m->count;++i) free(m->names[i]);
    m->count=0;
}
static int clip_mimes_has(const struct clip_mimes *m,const char *mime) {
    for (unsigned i=0;i<m->count;++i) if (!strcmp(m->names[i],mime)) return 1;
    return 0;
}
static int clip_mimes_add(struct clip_mimes *m,const char *mime) {
    if (!clip_wire_mime_valid(mime) || clip_mimes_has(m,mime)) return 1;
    if (m->count==CLIP_WIRE_MAX_MIMES) return 0;
    char *copy=strdup(mime);if (!copy) return 0;
    m->names[m->count++]=copy;return 1;
}

struct clip_source_rec {
    struct wl_resource *resource;
    struct clip_mimes mimes;
    uint32_t actions;
    int actions_set, used_for_drag;
};
struct clip_device {
    struct wl_list link;
    struct wl_resource *resource, *seat;
    struct wl_listener seat_destroy;
};
struct clip_offer { uint64_t generation; int drag; };
static struct {
    int kind;
    uint64_t generation;
    struct clip_source_rec *client;  /* CLIP_CLIENT */
    struct clip_mimes mimes;         /* CLIP_INTERNAL, CLIP_X11 */
    struct clip_buffer *buffer;      /* CLIP_INTERNAL */
    struct wl_list devices;
    int devices_ready;
    unsigned writers;
    int listen_fd;
    struct wl_event_source *listen_source;
    unsigned connections;
    char path[108];
    /* brook-xwm channel (xwayland-xwm.h opens and closes it). */
    int xwm_fd;
    struct wl_event_source *xwm_source;
} g_clip={.listen_fd=-1,.xwm_fd=-1};

static void clip_devices_init(void) {
    if (!g_clip.devices_ready) { wl_list_init(&g_clip.devices);g_clip.devices_ready=1; }
}
static const struct clip_mimes *clip_current_mimes(void) {
    static const struct clip_mimes none;
    if (g_clip.kind==CLIP_CLIENT && g_clip.client) return &g_clip.client->mimes;
    if (g_clip.kind==CLIP_INTERNAL || g_clip.kind==CLIP_X11) return &g_clip.mimes;
    return &none;
}

/* ---- writing waylandd-held bytes into a receiver's pipe or socket ---- */
struct clip_writer { int fd; struct clip_buffer *buffer; size_t offset; struct wl_event_source *source; };
static void clip_writer_done(struct clip_writer *w) {
    if (w->source) wl_event_source_remove(w->source);
    close(w->fd);clip_buffer_unref(w->buffer);free(w);--g_clip.writers;
}
static int clip_writer_ready(int fd,uint32_t mask,void *data) {
    (void)fd;struct clip_writer *w=data;
    if (mask&(WL_EVENT_HANGUP|WL_EVENT_ERROR)) { clip_writer_done(w);return 0; }
    for (unsigned rounds=0;rounds<16 && w->offset<w->buffer->size;++rounds) {
        size_t chunk=w->buffer->size-w->offset;if (chunk>(1u<<20)) chunk=1u<<20;
        ssize_t n=write(w->fd,w->buffer->data+w->offset,chunk);
        if (n<0 && errno==EINTR) continue;
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) return 0;
        if (n<=0) { clip_writer_done(w);return 0; }
        w->offset+=(size_t)n;
    }
    if (w->offset>=w->buffer->size) clip_writer_done(w);
    return 0;
}
static void clip_write_buffer(struct clip_buffer *buffer,int fd) {
    if (!buffer || g_clip.writers>=CLIP_MAX_WRITERS) { close(fd);return; }
    struct clip_writer *w=calloc(1,sizeof(*w));
    if (!w) { close(fd);return; }
    int flags=fcntl(fd,F_GETFL);
    if (flags>=0) (void)fcntl(fd,F_SETFL,flags|O_NONBLOCK);
    w->fd=fd;w->buffer=buffer;++buffer->refs;++g_clip.writers;
    w->source=wl_event_loop_add_fd(wl_display_get_event_loop(g_display),fd,WL_EVENT_WRITABLE,clip_writer_ready,w);
    if (!w->source) { clip_writer_done(w);return; }
    clip_writer_ready(fd,WL_EVENT_WRITABLE,w);
}

/* ---- the brook-xwm channel ---- */
static void clip_xwm_send(const char *message,size_t length,int fd) {
    if (g_clip.xwm_fd<0) { if (fd>=0) close(fd);return; }
    if (clip_wire_send(g_clip.xwm_fd,message,length,fd)<0)
        fprintf(stderr,"[waylandd] clipboard: XWM message dropped (%s)\n",strerror(errno));
    if (fd>=0) close(fd);
}
static void clip_xwm_offer(void) {
    if (g_clip.xwm_fd<0 || g_clip.kind==CLIP_X11) return;
    char message[CLIP_WIRE_MAX];
    const size_t length=clip_wire_format(message,sizeof(message),CLIP_WIRE_OFFER,
        (const char *const *)clip_current_mimes()->names,clip_current_mimes()->count);
    clip_xwm_send(message,length,-1);
}

/* Data for one mime type of the current selection, into fd (always consumed). */
static void clip_serve(const char *mime,int fd) {
    if (!mime || !clip_mimes_has(clip_current_mimes(),mime)) { close(fd);return; }
    switch (g_clip.kind) {
    case CLIP_CLIENT:
        wl_data_source_send_send(g_clip.client->resource,mime,fd);
        wl_client_flush(wl_resource_get_client(g_clip.client->resource));
        close(fd);return;
    case CLIP_INTERNAL: clip_write_buffer(g_clip.buffer,fd);return;
    case CLIP_X11: {
        char message[CLIP_WIRE_MAX];const char *one[1]={mime};
        clip_xwm_send(message,clip_wire_format(message,sizeof(message),CLIP_WIRE_FETCH,one,1),fd);
        return;
    }
    default: close(fd);return;
    }
}

/* ---- wl_data_offer / wl_data_source / wl_data_device ---- */
static const struct wl_data_offer_interface data_offer_impl;
static void clip_offer_free(struct wl_resource *);
#include "wayland-dnd.h"
static void data_offer_accept(struct wl_client *c,struct wl_resource *r,uint32_t serial,const char *mt) {
    (void)c;
    struct clip_offer *offer=wl_resource_get_user_data(r);
    if (offer && offer->drag) dnd_offer_accept(r,serial,mt);
}
static void data_offer_receive(struct wl_client *c,struct wl_resource *r,const char *mt,int32_t fd) {
    (void)c;struct clip_offer *offer=wl_resource_get_user_data(r);
    if (offer && offer->drag) { dnd_offer_receive(r,mt,fd);return; }
    if (!offer || offer->generation!=g_clip.generation) { close(fd);return; }
    clip_serve(mt,fd);
}
static void data_offer_destroy(struct wl_client *c,struct wl_resource *r) { (void)c;wl_resource_destroy(r); }
static void data_offer_finish(struct wl_client *c,struct wl_resource *r) {
    (void)c;dnd_offer_finish(r);
}
static void data_offer_set_actions(struct wl_client *c,struct wl_resource *r,uint32_t da,uint32_t pa) {
    (void)c;
    struct clip_offer *offer=wl_resource_get_user_data(r);
    if (offer && offer->drag) dnd_offer_actions(r,da,pa);
}
static const struct wl_data_offer_interface data_offer_impl = {
    .accept      = data_offer_accept,
    .receive     = data_offer_receive,
    .destroy     = data_offer_destroy,
    .finish      = data_offer_finish,
    .set_actions = data_offer_set_actions,
};
static void clip_offer_free(struct wl_resource *r) {
    dnd_resource_gone(r);free(wl_resource_get_user_data(r));
}

static void clip_advertise_device(struct wl_resource *device) {
    struct wl_client *client=wl_resource_get_client(device);
    if (g_clip.kind==CLIP_NONE) { wl_data_device_send_selection(device,NULL);return; }
    struct clip_offer *state=calloc(1,sizeof(*state));
    struct wl_resource *offer=state?wl_resource_create(client,&wl_data_offer_interface,
        wl_resource_get_version(device),0):NULL;
    if (!offer) { free(state);wl_client_post_no_memory(client);return; }
    state->generation=g_clip.generation;
    wl_resource_set_implementation(offer,&data_offer_impl,state,clip_offer_free);
    wl_data_device_send_data_offer(device,offer);
    const struct clip_mimes *mimes=clip_current_mimes();
    for (unsigned i=0;i<mimes->count;++i) wl_data_offer_send_offer(offer,mimes->names[i]);
    wl_data_device_send_selection(device,offer);
}
static void clip_advertise_client(struct wl_client *client) {
    if (!client) return;
    clip_devices_init();
    struct clip_device *d;
    wl_list_for_each(d,&g_clip.devices,link)
        if (wl_resource_get_client(d->resource)==client) clip_advertise_device(d->resource);
}
#ifndef CLIP_TEST_FOCUS
/* Clients holding keyboard focus (the Wayland protocol sends selections to
 * the focused client only; others learn on their next keyboard enter). */
static void clip_advertise_focused(void) {
    for (struct brook_seat_client *sc=g_seat_clients;sc;sc=sc->next) {
        if (!sc->kb_focus) continue;
        int seen=0;
        for (struct brook_seat_client *o=g_seat_clients;o!=sc;o=o->next) if (o->kb_focus && o->client==sc->client) seen=1;
        if (!seen) clip_advertise_client(sc->client);
    }
}
#else
static void clip_advertise_focused(void) { clip_advertise_client(CLIP_TEST_FOCUS); }
#endif
/* Called after keyboard enter: the newly focused client learns the selection. */
static void clipboard_focus(struct wl_client *client) { clip_advertise_client(client); }

static void clip_changed(void) {
    ++g_clip.generation;
    clip_advertise_focused();
    clip_xwm_offer();
}
static void clip_drop_current(void) {
    if (g_clip.kind==CLIP_CLIENT && g_clip.client)
        wl_data_source_send_cancelled(g_clip.client->resource);
    g_clip.client=NULL;clip_mimes_clear(&g_clip.mimes);
    clip_buffer_unref(g_clip.buffer);g_clip.buffer=NULL;
    g_clip.kind=CLIP_NONE;
}
static void clip_set_client(struct clip_source_rec *source) {
    if (g_clip.kind==CLIP_CLIENT && g_clip.client==source) return;
    clip_drop_current();
    if (source) { g_clip.kind=CLIP_CLIENT;g_clip.client=source; }
    clip_changed();
}
/* Takes the buffer reference. */
static void clip_set_internal(struct clip_buffer *buffer,const struct clip_mimes *mimes) {
    clip_drop_current();
    g_clip.kind=CLIP_INTERNAL;g_clip.buffer=buffer;
    for (unsigned i=0;i<mimes->count;++i) clip_mimes_add(&g_clip.mimes,mimes->names[i]);
    /* Text set as utf-8 is also plain text, as toolkits ask for either. */
    if (clip_mimes_has(&g_clip.mimes,"text/plain;charset=utf-8")) clip_mimes_add(&g_clip.mimes,"text/plain");
    clip_changed();
}
static void clip_clear(void) { clip_drop_current();clip_changed(); }

static void data_source_offer(struct wl_client *c,struct wl_resource *r,const char *mt) {
    (void)c;struct clip_source_rec *s=wl_resource_get_user_data(r);
    if (s && !s->used_for_drag && !clip_mimes_add(&s->mimes,mt)) wl_client_post_no_memory(c);
}
static void data_source_destroy(struct wl_client *c,struct wl_resource *r) { (void)c;wl_resource_destroy(r); }
static void data_source_set_actions(struct wl_client *c,struct wl_resource *r,uint32_t da) {
    (void)c;
    struct clip_source_rec *s=wl_resource_get_user_data(r);
    if (da & ~DND_WIRE_ACTIONS) {
        wl_resource_post_error(r,WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,"invalid source drag actions");
        return;
    }
    if (s && (s->actions_set || s->used_for_drag || s==g_clip.client)) {
        wl_resource_post_error(r,WL_DATA_SOURCE_ERROR_INVALID_SOURCE,"data source already used");
        return;
    }
    if (s) { s->actions=da;s->actions_set=1; }
}
static const struct wl_data_source_interface data_source_impl = {
    .offer       = data_source_offer,
    .destroy     = data_source_destroy,
    .set_actions = data_source_set_actions,
};
static void clip_source_free(struct wl_resource *r) {
    struct clip_source_rec *s=wl_resource_get_user_data(r);
    if (!s) return;
    dnd_resource_gone(r);
    if (g_clip.kind==CLIP_CLIENT && g_clip.client==s) {
        g_clip.client=NULL;g_clip.kind=CLIP_NONE;clip_changed();
    }
    clip_mimes_clear(&s->mimes);free(s);
}

static void data_device_start_drag(struct wl_client *c,struct wl_resource *r,struct wl_resource *src,
                                   struct wl_resource *origin,struct wl_resource *icon,uint32_t serial) {
    const struct clip_device *device=wl_resource_get_user_data(r);
    struct clip_source_rec *source=src?wl_resource_get_user_data(src):NULL;
    struct brook_seat_client *seat=device && device->seat ? seat_for_resource(device->seat) : NULL;
    if (!source || source==g_clip.client || source->used_for_drag || !source->mimes.count ||
        !seat || seat->client!=c || !serial || seat->drag_press_serial!=serial ||
        seat->drag_press_surface!=origin || !(seat->buttons & 1u) ||
        wl_resource_get_client(origin)!=c || wl_resource_get_client(src)!=c) {
        if (g_input_trace)
            fprintf(stderr,"[waylandd] dnd start refused: press/source/seat serial=%u press_serial=%u\n",
                    serial,seat?seat->drag_press_serial:0);
        if (source && source!=g_clip.client && !source->used_for_drag) wl_data_source_send_cancelled(src);
        return;
    }
    struct brook_surface *icon_surface=icon?wl_resource_get_user_data(icon):NULL;
    if (icon_surface && (icon_surface->role && icon_surface->role!=5)) {
        wl_resource_post_error(r,WL_DATA_DEVICE_ERROR_ROLE,"drag icon already has a surface role");
        return;
    }
    if (!seat->drag_press_window || !seat->drag_press_token ||
        !wm_drag_route(seat->drag_press_window,BROOK_WM_DRAG_BEGIN,seat->drag_press_token,NULL)) {
        if (g_input_trace) fprintf(stderr,"[waylandd] dnd start refused: WM route wm=%u errno=%d\n",
                                   seat->drag_press_window,errno);
        wl_data_source_send_cancelled(src);
        return;
    }
    if (icon_surface) icon_surface->role=5;
    dnd_end(0,1);
    source->used_for_drag=1;
    g_dnd.source=source;g_dnd.origin=origin;g_dnd.origin_device=r;g_dnd.seat=device->seat;
    g_dnd.route_window=seat->drag_press_window;g_dnd.route_token=seat->drag_press_token;
    if (g_input_trace) fprintf(stderr,"[waylandd] dnd start accepted wm=%u serial=%u\n",g_dnd.route_window,serial);
    g_dnd.last_ms=g_now_ms();
    for (struct brook_seat_client *sc=g_seat_clients;sc;sc=sc->next) {
        sc->buttons &= ~1u;
        sc->drag_press_serial=0;sc->drag_press_surface=NULL;
        if (sc->client==c) pointer_enter_if_needed(sc,NULL,0,0);
    }
    dnd_pump_route(g_dnd.last_ms);
}
static void data_device_set_selection(struct wl_client *c,struct wl_resource *r,
                                      struct wl_resource *src,uint32_t serial) {
    (void)c;(void)serial;
    struct clip_source_rec *source=src?wl_resource_get_user_data(src):NULL;
    if (source && (source->used_for_drag || source->actions_set)) {
        wl_resource_post_error(r,WL_DATA_DEVICE_ERROR_USED_SOURCE,"a drag source cannot be selected");
        return;
    }
    clip_set_client(source);
}
static void data_device_release(struct wl_client *c,struct wl_resource *r) { (void)c;wl_resource_destroy(r); }
static const struct wl_data_device_interface data_device_impl = {
    .start_drag    = data_device_start_drag,
    .set_selection = data_device_set_selection,
    .release       = data_device_release,
};
static void clip_seat_gone(struct wl_listener *listener,void *data) {
    struct clip_device *d=wl_container_of(listener,d,seat_destroy);
    dnd_resource_gone(data);
    wl_list_remove(&d->seat_destroy.link);
    d->seat=NULL;
}
static void clip_device_free(struct wl_resource *r) {
    struct clip_device *d=wl_resource_get_user_data(r);
    if (d) {
        dnd_resource_gone(r);
        if (d->seat) wl_list_remove(&d->seat_destroy.link);
        wl_list_remove(&d->link);free(d);
    }
}
static int clip_client_focused(struct wl_client *client);

static void ddm_create_data_source(struct wl_client *c,struct wl_resource *r,uint32_t id) {
    struct clip_source_rec *s=calloc(1,sizeof(*s));
    struct wl_resource *res=s?wl_resource_create(c,&wl_data_source_interface,wl_resource_get_version(r),id):NULL;
    if (!res) { free(s);wl_client_post_no_memory(c);return; }
    s->resource=res;s->actions=WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    wl_resource_set_implementation(res,&data_source_impl,s,clip_source_free);
}
static void ddm_get_data_device(struct wl_client *c,struct wl_resource *r,uint32_t id,struct wl_resource *seat) {
    clip_devices_init();
    struct clip_device *d=calloc(1,sizeof(*d));
    struct wl_resource *res=d?wl_resource_create(c,&wl_data_device_interface,wl_resource_get_version(r),id):NULL;
    if (!res) { free(d);wl_client_post_no_memory(c);return; }
    d->resource=res;d->seat=seat;
    d->seat_destroy.notify=clip_seat_gone;
    wl_resource_add_destroy_listener(seat,&d->seat_destroy);
    wl_list_insert(&g_clip.devices,&d->link);
    wl_resource_set_implementation(res,&data_device_impl,d,clip_device_free);
    if (clip_client_focused(c)) clip_advertise_device(res);
}
static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_create_data_source,
    .get_data_device    = ddm_get_data_device,
};
static void ddm_bind(struct wl_client *client,void *data,uint32_t version,uint32_t id) {
    (void)data;
    struct wl_resource *r=wl_resource_create(client,&wl_data_device_manager_interface,(int)version,id);
    if (!r) { wl_client_post_no_memory(client);return; }
    wl_resource_set_implementation(r,&ddm_impl,NULL,NULL);
}
#ifndef CLIP_TEST_FOCUS
static int clip_client_focused(struct wl_client *client) {
    for (struct brook_seat_client *sc=g_seat_clients;sc;sc=sc->next)
        if (sc->client==client && sc->kb_focus) return 1;
    return 0;
}
#else
static int clip_client_focused(struct wl_client *client) { return client==CLIP_TEST_FOCUS; }
#endif

/* ---- messages from brook-xwm ---- */
static void clip_xwm_message(const char *message,size_t length,int fd) {
    if (dnd_xwm_message(message,length,fd)) return;
    struct clip_wire_parsed parsed;
    if (!clip_wire_parse(message,length,&parsed)) { if (fd>=0) close(fd);return; }
    switch (parsed.type) {
    case CLIP_WIRE_X_OWNER: {   /* an X client owns CLIPBOARD */
        if (fd>=0) close(fd);
        clip_drop_current();
        g_clip.kind=CLIP_X11;
        for (unsigned i=0;i<parsed.count;++i) clip_mimes_add(&g_clip.mimes,parsed.mimes[i]);
        if (!g_clip.mimes.count) g_clip.kind=CLIP_NONE;
        ++g_clip.generation;clip_advertise_focused();
        return;
    }
    case CLIP_WIRE_X_GONE:      /* the X owner went away */
        if (fd>=0) close(fd);
        if (g_clip.kind==CLIP_X11) clip_clear();
        return;
    case CLIP_WIRE_REQUEST:     /* an X client wants the Wayland-side bytes */
        if (fd<0) return;
        if (g_clip.kind==CLIP_X11 || parsed.count!=1) { close(fd);return; }
        clip_serve(parsed.mimes[0],fd);
        return;
    default: if (fd>=0) close(fd);return;
    }
}
static int clip_xwm_ready(int fd,uint32_t mask,void *data) {
    (void)data;
    for (unsigned rounds=0;rounds<32;++rounds) {
        char message[CLIP_WIRE_MAX];int passed=-1;
        ssize_t n=clip_wire_receive(fd,message,sizeof(message),&passed);
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) break;
        if (n<0 && errno==EMSGSIZE) continue;
        if (n<=0) {
            /* The helper went away; xwayland-xwm.h notices and restarts it. */
            if (g_clip.xwm_source) { wl_event_source_remove(g_clip.xwm_source);g_clip.xwm_source=NULL; }
            break;
        }
        clip_xwm_message(message,(size_t)n,passed);
    }
    (void)mask;return 0;
}
/* xwayland-xwm.h: a new helper generation (fd >= 0) or its loss (-1). */
static void clipboard_xwm_attach(int fd) {
    if (g_clip.xwm_source) { wl_event_source_remove(g_clip.xwm_source);g_clip.xwm_source=NULL; }
    if (g_clip.xwm_fd>=0) close(g_clip.xwm_fd);
    g_clip.xwm_fd=fd;
    if (fd<0) {
        if (g_dnd.x_generation || g_dnd.in_generation) dnd_end(0,1);
        g_dnd_in_claim.generation=0;
        if (g_clip.kind==CLIP_X11) clip_clear();
        return;
    }
    g_clip.xwm_source=wl_event_loop_add_fd(wl_display_get_event_loop(g_display),fd,WL_EVENT_READABLE,clip_xwm_ready,NULL);
    if (g_clip.kind!=CLIP_NONE) clip_xwm_offer();
}

/* ---- the control socket ---- */
static int clip_peer_allowed(uid_t peer,uid_t self) { return peer==0 || peer==self; }
struct clip_connection {
    int fd;struct wl_event_source *source;
    char header[1024];size_t header_length;
    int reading_body,handed_off;
    struct clip_buffer *body;size_t received;
    struct clip_mimes mimes;
};
static void clip_connection_close(struct clip_connection *c) {
    if (c->source) wl_event_source_remove(c->source);
    if (c->fd>=0 && c->handed_off) close(c->fd);   /* GET: the source writes to a dup */
    else if (c->fd>=0) {
        /* Discard what the peer already sent, so the close is a FIN, not a
         * reset that could lose an error reply. */
        shutdown(c->fd,SHUT_WR);
        char sink[4096];
        for (unsigned i=0;i<16 && recv(c->fd,sink,sizeof(sink),MSG_DONTWAIT)>0;++i) {}
        close(c->fd);
    }
    clip_buffer_unref(c->body);clip_mimes_clear(&c->mimes);free(c);--g_clip.connections;
}
static void clip_reply(struct clip_connection *c,const char *text) {
    (void)!send(c->fd,text,strlen(text),MSG_DONTWAIT|MSG_NOSIGNAL);
}
/* Returns 1 to keep reading (SET body follows), 0 when the connection is done. */
static int clip_command(struct clip_connection *c) {
    char *words[2+CLIP_WIRE_MAX_MIMES];unsigned count=0;
    for (char *p=c->header;*p && count<2+CLIP_WIRE_MAX_MIMES;) {
        while (*p==' ') ++p;
        if (!*p) break;
        words[count++]=p;
        while (*p && *p!=' ') ++p;
        if (*p) *p++=0;
    }
    if (!count) { clip_reply(c,"ERR empty\n");return 0; }
    if (!strcmp(words[0],"TARGETS") && count==1) {
        const struct clip_mimes *m=clip_current_mimes();
        for (unsigned i=0;i<m->count;++i) { clip_reply(c,m->names[i]);clip_reply(c,"\n"); }
        return 0;
    }
    if (!strcmp(words[0],"CLEAR") && count==1) { clip_clear();clip_reply(c,"OK\n");return 0; }
    if (!strcmp(words[0],"GET") && count==2) {
        if (!clip_mimes_has(clip_current_mimes(),words[1])) return 0;
        int fd=dup(c->fd);
        if (fd>=0) { c->handed_off=1;clip_serve(words[1],fd); }
        return 0;
    }
    if (!strcmp(words[0],"SET") && count>=3) {
        char *end=NULL;errno=0;
        unsigned long long size=strtoull(words[1],&end,10);
        if (errno || !end || *end || words[1][0]<'0' || words[1][0]>'9' || size>CLIP_MAX_BYTES) {
            clip_reply(c,"ERR size\n");return 0;
        }
        for (unsigned i=2;i<count;++i)
            if (!clip_wire_mime_valid(words[i]) || !clip_mimes_add(&c->mimes,words[i])) {
                clip_reply(c,"ERR mime\n");return 0;
            }
        c->body=clip_buffer_new((size_t)size);
        if (!c->body) { clip_reply(c,"ERR memory\n");return 0; }
        c->reading_body=1;c->received=0;
        return 1;
    }
    clip_reply(c,"ERR command\n");return 0;
}
static int clip_connection_ready(int fd,uint32_t mask,void *data) {
    struct clip_connection *c=data;
    for (unsigned rounds=0;rounds<64;++rounds) {
        if (!c->reading_body) {
            if (c->header_length>=sizeof(c->header)-1) { clip_reply(c,"ERR header\n");clip_connection_close(c);return 0; }
            ssize_t n=recv(fd,c->header+c->header_length,1,MSG_DONTWAIT);
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) break;
            if (n<=0) { clip_connection_close(c);return 0; }
            if (c->header[c->header_length]!='\n') { ++c->header_length;continue; }
            c->header[c->header_length]=0;
            if (!clip_command(c)) { clip_connection_close(c);return 0; }
            if (c->body->size) continue;
        } else if (c->received<c->body->size) {
            ssize_t n=recv(fd,c->body->data+c->received,c->body->size-c->received,MSG_DONTWAIT);
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) break;
            if (n<=0) { clip_connection_close(c);return 0; }
            c->received+=(size_t)n;
        }
        if (c->reading_body && c->received==c->body->size) {
            struct clip_buffer *body=c->body;c->body=NULL;
            clip_set_internal(body,&c->mimes);
            fprintf(stderr,"[waylandd] clipboard: set %zu bytes (%s%s)\n",body->size,
                    c->mimes.count?c->mimes.names[0]:"",c->mimes.count>1?", ...":"");
            clip_reply(c,"OK\n");clip_connection_close(c);return 0;
        }
    }
    if (mask&(WL_EVENT_HANGUP|WL_EVENT_ERROR)) clip_connection_close(c);
    return 0;
}
static int clip_accept(int fd,uint32_t mask,void *data) {
    (void)mask;(void)data;
    for (;;) {
        int client=accept(fd,NULL,NULL);
        if (client<0) break;
        (void)fcntl(client,F_SETFD,FD_CLOEXEC);
        { int flags=fcntl(client,F_GETFL);if (flags>=0) (void)fcntl(client,F_SETFL,flags|O_NONBLOCK); }
        /* struct ucred, without depending on _GNU_SOURCE. */
        struct { pid_t pid;uid_t uid;gid_t gid; } cred;socklen_t len=sizeof(cred);
        if (getsockopt(client,SOL_SOCKET,SO_PEERCRED,&cred,&len) || len<sizeof(cred) ||
            !clip_peer_allowed(cred.uid,geteuid())) {
            fprintf(stderr,"[waylandd] clipboard: refused a connection (uid %d)\n",len>=sizeof(cred)?(int)cred.uid:-1);
            close(client);continue;
        }
        if (g_clip.connections>=CLIP_MAX_CONNECTIONS) { close(client);continue; }
        struct clip_connection *c=calloc(1,sizeof(*c));
        if (!c) { close(client);continue; }
        c->fd=client;++g_clip.connections;
        c->source=wl_event_loop_add_fd(wl_display_get_event_loop(g_display),client,WL_EVENT_READABLE,clip_connection_ready,c);
        if (!c->source) clip_connection_close(c);
    }
    return 0;
}
static void clipboard_unlink(void) { if (g_clip.path[0]) unlink(g_clip.path); }
/* Listens beside the Wayland socket. Failure only loses brook-clip. */
static int clipboard_listen(const char *dir,const char *display_name) {
    struct sockaddr_un a;memset(&a,0,sizeof(a));a.sun_family=AF_UNIX;
    /* An absolute WAYLAND_DISPLAY names the socket itself (brook-run's fallback). */
    if (!dir || !display_name || (display_name[0]!='/' && strchr(display_name,'/'))) return 0;
    const int n=display_name[0]=='/'?snprintf(a.sun_path,sizeof(a.sun_path),"%s-clipboard",display_name):
        snprintf(a.sun_path,sizeof(a.sun_path),"%s/%s-clipboard",dir,display_name);
    if (n<0 || (size_t)n>=sizeof(a.sun_path)) return 0;
    int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    if (fd<0) return 0;
    unlink(a.sun_path);
    if (bind(fd,(struct sockaddr *)&a,sizeof(a)) || chmod(a.sun_path,0600) || listen(fd,8)) {
        fprintf(stderr,"[waylandd] clipboard: cannot listen on %s: %s\n",a.sun_path,strerror(errno));
        close(fd);return 0;
    }
    g_clip.listen_source=wl_event_loop_add_fd(wl_display_get_event_loop(g_display),fd,WL_EVENT_READABLE,clip_accept,NULL);
    if (!g_clip.listen_source) { close(fd);unlink(a.sun_path);return 0; }
    g_clip.listen_fd=fd;memcpy(g_clip.path,a.sun_path,sizeof(g_clip.path));
    atexit(clipboard_unlink);
    fprintf(stderr,"[waylandd] clipboard: control socket %s\n",g_clip.path);
    return 1;
}
#endif
