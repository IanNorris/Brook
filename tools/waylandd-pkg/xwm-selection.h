/* brook-xwm's X11 CLIPBOARD bridge (see clipboard-wire.h for the channel).
 *
 * Wayland -> X: while waylandd's selection comes from a Wayland client or
 * from brook-clip, this helper owns CLIPBOARD with a private window and
 * answers TARGETS itself; for data it hands waylandd a pipe ("W") and, at
 * EOF, writes the bytes to the requestor's property (appended in pieces so
 * no request exceeds the server's limit) before SelectionNotify.
 * X -> Wayland: XFixes reports a new X owner; its TARGETS become mime types
 * ("X"). waylandd forwards a Wayland receive as "F" with the pipe; the helper
 * converts the selection (INCR too) and writes the bytes into it.
 * Every transfer is non-blocking and has a deadline: a stuck peer costs that
 * transfer only, never window management. */
#ifndef BROOK_XWM_SELECTION_H
#define BROOK_XWM_SELECTION_H
#include <xcb/xfixes.h>
#include "clipboard-wire.h"

#define XCLIP_MAX_BYTES (96u<<20)
#define XCLIP_PIECE (1u<<20)
#define XCLIP_DEADLINE_MS 8000
#define XCLIP_MAX_SERVES 16

struct xclip_buffer { uint8_t *data; size_t size,capacity; };
static int xclip_append(struct xclip_buffer *b,const void *data,size_t n) {
    if (!n) return 1;
    if (b->size+n>XCLIP_MAX_BYTES) return 0;
    if (b->size+n>b->capacity) {
        size_t capacity=b->capacity?b->capacity:65536;
        while (capacity<b->size+n) capacity*=2;
        uint8_t *grown=realloc(b->data,capacity);
        if (!grown) return 0;
        b->data=grown;b->capacity=capacity;
    }
    memcpy(b->data+b->size,data,n);b->size+=n;return 1;
}
static uint64_t xclip_now_ms(void) {
    struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec*1000+(uint64_t)ts.tv_nsec/1000000;
}
/* An X client asked for Wayland-side data: read the pipe, then answer. */
struct xclip_serve {
    struct xclip_serve *next;
    xcb_window_t requestor;xcb_atom_t property,target,type;xcb_timestamp_t time;
    int fd;struct xclip_buffer bytes;uint64_t deadline;
};
/* waylandd asked for X-owned data: convert, collect (INCR), write the pipe. */
struct xclip_fetch {
    struct xclip_fetch *next;
    xcb_atom_t target;int fd;
    int state;   /* 0 queued, 1 converting, 2 receiving INCR, 3 writing */
    struct xclip_buffer bytes;size_t written;uint64_t deadline;
};
struct xclip {
    int fd;                       /* channel to waylandd, -1: no bridge */
    xcb_window_t window;
    xcb_atom_t clipboard,targets,timestamp,incr,text,utf8,multiple,targets_property,data_property;
    uint8_t xfixes_event;
    int owns;
    int (*request)(void *context,const char *mime,int fd);
    void *request_context;
    xcb_window_t requestor_target,requestor_proxy,expected_owner;
    uint32_t requestor_client_mask;
    xcb_timestamp_t owned_at;
    char offer[CLIP_WIRE_MAX_MIMES][CLIP_WIRE_MIME_MAX+1];unsigned offer_count;
    struct xclip_serve *serves;unsigned serve_count;
    struct xclip_fetch *fetches;
};

static xcb_atom_t xclip_intern(xcb_connection_t *c,const char *name) {
    xcb_intern_atom_reply_t *reply=xcb_intern_atom_reply(c,xcb_intern_atom(c,0,(uint16_t)strlen(name),name),NULL);
    if (!reply) return XCB_ATOM_NONE;
    xcb_atom_t atom=reply->atom;free(reply);return atom;
}
static int xclip_atom_name(xcb_connection_t *c,xcb_atom_t atom,char *out,size_t capacity) {
    xcb_get_atom_name_reply_t *reply=xcb_get_atom_name_reply(c,xcb_get_atom_name(c,atom),NULL);
    if (!reply) return 0;
    const int length=xcb_get_atom_name_name_length(reply);
    const int ok=length>0 && (size_t)length<capacity;
    if (ok) { memcpy(out,xcb_get_atom_name_name(reply),(size_t)length);out[length]=0; }
    free(reply);return ok;
}
static int xclip_is_text_target(const struct xclip *x,xcb_atom_t target) {
    return target==x->utf8 || target==x->text || target==XCB_ATOM_STRING;
}
static int xclip_offers(const struct xclip *x,const char *mime) {
    for (unsigned i=0;i<x->offer_count;++i) if (!strcmp(x->offer[i],mime)) return 1;
    return 0;
}
static const char *xclip_text_mime(const struct xclip *x) {
    if (xclip_offers(x,"text/plain;charset=utf-8")) return "text/plain;charset=utf-8";
    if (xclip_offers(x,"text/plain")) return "text/plain";
    if (xclip_offers(x,"UTF8_STRING")) return "UTF8_STRING";
    return NULL;
}
static void xclip_send(struct xclip *x,const char *message,size_t length,int fd) {
    if (x->fd>=0 && clip_wire_send(x->fd,message,length,fd)<0)
        fprintf(stderr,"[brook-xwm] clipboard: message to waylandd dropped (%s)\n",strerror(errno));
}

static void xclip_notify(xcb_connection_t *c,xcb_window_t requestor,xcb_atom_t selection,xcb_atom_t target,
                         xcb_atom_t property,xcb_timestamp_t time) {
    xcb_selection_notify_event_t notify={.response_type=XCB_SELECTION_NOTIFY,.time=time,.requestor=requestor,
        .selection=selection,.target=target,.property=property};
    xcb_send_event(c,0,requestor,XCB_EVENT_MASK_NO_EVENT,(const char *)&notify);
}
static void xclip_serve_free(struct xclip *x,struct xclip_serve *s) {
    struct xclip_serve **link=&x->serves;
    while (*link && *link!=s) link=&(*link)->next;
    if (*link) *link=s->next;
    if (s->fd>=0) close(s->fd);
    free(s->bytes.data);free(s);--x->serve_count;
}
static void xclip_serve_finish(xcb_connection_t *c,struct xclip *x,struct xclip_serve *s,int ok) {
    xcb_atom_t property=XCB_ATOM_NONE;
    if (ok) {
        size_t at=0;
        do {
            const size_t piece=s->bytes.size-at>XCLIP_PIECE?XCLIP_PIECE:s->bytes.size-at;
            xcb_change_property(c,at?XCB_PROP_MODE_APPEND:XCB_PROP_MODE_REPLACE,s->requestor,s->property,
                                s->type,8,(uint32_t)piece,piece?s->bytes.data+at:NULL);
            at+=piece;
        } while (at<s->bytes.size);
        property=s->property;
    }
    xclip_notify(c,s->requestor,x->clipboard,s->target,property,s->time);
    xclip_serve_free(x,s);
}

static void xclip_targets_reply(xcb_connection_t *c,struct xclip *x,xcb_window_t requestor,xcb_atom_t property) {
    xcb_atom_t atoms[CLIP_WIRE_MAX_MIMES+8];uint32_t count=0;
    atoms[count++]=x->targets;atoms[count++]=x->timestamp;
    if (xclip_text_mime(x)) { atoms[count++]=x->utf8;atoms[count++]=XCB_ATOM_STRING;atoms[count++]=x->text; }
    for (unsigned i=0;i<x->offer_count && count<sizeof(atoms)/sizeof(atoms[0]);++i) {
        xcb_atom_t a=xclip_intern(c,x->offer[i]);
        if (a && a!=x->utf8) atoms[count++]=a;
    }
    xcb_change_property(c,XCB_PROP_MODE_REPLACE,requestor,property,XCB_ATOM_ATOM,32,count,atoms);
}
static void xclip_selection_request(xcb_connection_t *c,struct xclip *x,xcb_selection_request_event_t *e) {
    xcb_atom_t property=e->property?e->property:e->target;  /* obsolete requestors pass None */
    if (e->selection!=x->clipboard || !x->owns || e->target==x->multiple ||
        (x->requestor_target && ((e->requestor^x->requestor_target)&~x->requestor_client_mask) &&
         (!x->requestor_proxy || ((e->requestor^x->requestor_proxy)&~x->requestor_client_mask)))) {
        xclip_notify(c,e->requestor,e->selection,e->target,XCB_ATOM_NONE,e->time);return;
    }
    if (e->target==x->targets) {
        xclip_targets_reply(c,x,e->requestor,property);
        xclip_notify(c,e->requestor,e->selection,e->target,property,e->time);return;
    }
    if (e->target==x->timestamp) {
        uint32_t when=x->owned_at;
        xcb_change_property(c,XCB_PROP_MODE_REPLACE,e->requestor,property,XCB_ATOM_INTEGER,32,1,&when);
        xclip_notify(c,e->requestor,e->selection,e->target,property,e->time);return;
    }
    char name[CLIP_WIRE_MIME_MAX+1];const char *mime=NULL;
    xcb_atom_t type=e->target;
    if (xclip_is_text_target(x,e->target)) { mime=xclip_text_mime(x);type=e->target==x->text?x->utf8:e->target; }
    else if (xclip_atom_name(c,e->target,name,sizeof(name)) && xclip_offers(x,name)) mime=name;
    int pipe_fds[2];
    if (!mime || x->serve_count>=XCLIP_MAX_SERVES || pipe2(pipe_fds,O_CLOEXEC|O_NONBLOCK)) {
        xclip_notify(c,e->requestor,e->selection,e->target,XCB_ATOM_NONE,e->time);return;
    }
    struct xclip_serve *s=calloc(1,sizeof(*s));
    if (!s) {
        close(pipe_fds[0]);close(pipe_fds[1]);
        xclip_notify(c,e->requestor,e->selection,e->target,XCB_ATOM_NONE,e->time);return;
    }
    s->requestor=e->requestor;s->property=property;s->target=e->target;s->type=type;s->time=e->time;
    s->fd=pipe_fds[0];s->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
    s->next=x->serves;x->serves=s;++x->serve_count;
    if (x->request) {
        if (!x->request(x->request_context,mime,pipe_fds[1]))
            xclip_serve_finish(c,x,s,0);
    } else {
        char message[CLIP_WIRE_MAX];const char *one[1]={mime};
        xclip_send(x,message,clip_wire_format(message,sizeof(message),CLIP_WIRE_REQUEST,one,1),pipe_fds[1]);
    }
    close(pipe_fds[1]);
}

/* ---- X -> Wayland ---- */
static void xclip_fetch_free(struct xclip *x) {
    struct xclip_fetch *f=x->fetches;if (!f) return;
    x->fetches=f->next;
    if (f->fd>=0) close(f->fd);
    free(f->bytes.data);free(f);
}
static void xclip_fetch_start(xcb_connection_t *c,struct xclip *x) {
    while (x->fetches && x->fetches->state==0) {
        struct xclip_fetch *f=x->fetches;
        if (!f->target) { xclip_fetch_free(x);continue; }
        if (x->expected_owner) {
            /* Enqueue conversion under the same short local server grab as
             * the owner check, including a resumed queued fetch. */
            xcb_grab_server(c);
            xcb_get_selection_owner_reply_t *owner=xcb_get_selection_owner_reply(c,
                xcb_get_selection_owner(c,x->clipboard),NULL);
            const int matches=owner && owner->owner==x->expected_owner;
            free(owner);
            if (!matches) { xcb_ungrab_server(c);xclip_fetch_free(x);continue; }
        }
        xcb_delete_property(c,x->window,x->data_property);
        xcb_convert_selection(c,x->window,x->clipboard,f->target,x->data_property,XCB_CURRENT_TIME);
        if (x->expected_owner) xcb_ungrab_server(c);
        f->state=1;f->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
    }
}
static void xclip_fetch_queue_target(xcb_connection_t *c,struct xclip *x,xcb_atom_t target,int fd) {
    struct xclip_fetch *f=calloc(1,sizeof(*f));
    if (!f) { close(fd);return; }
    int flags=fcntl(fd,F_GETFL);
    if (flags>=0) (void)fcntl(fd,F_SETFL,flags|O_NONBLOCK);
    f->fd=fd;
    f->target=target;
    struct xclip_fetch **link=&x->fetches;
    while (*link) link=&(*link)->next;
    *link=f;
    xclip_fetch_start(c,x);
}
static void xclip_fetch_queue(xcb_connection_t *c,struct xclip *x,const char *mime,int fd) {
    xclip_fetch_queue_target(c,x,!strncmp(mime,"text/plain",10)?x->utf8:xclip_intern(c,mime),fd);
}
/* Reads (and deletes) data_property; 1 ok, 0 failure. *incr set for INCR. */
static int xclip_read_property(xcb_connection_t *c,struct xclip *x,struct xclip_buffer *out,int *incr) {
    xcb_get_property_reply_t *reply=xcb_get_property_reply(c,xcb_get_property(c,1,x->window,x->data_property,
        XCB_GET_PROPERTY_TYPE_ANY,0,(XCLIP_MAX_BYTES/4)+1),NULL);
    if (!reply) return 0;
    if (incr) *incr=reply->type==x->incr;
    int ok=reply->type!=XCB_ATOM_NONE && !reply->bytes_after;
    if (ok && reply->type!=x->incr)
        ok=xclip_append(out,xcb_get_property_value(reply),(size_t)xcb_get_property_value_length(reply)*(reply->format/8));
    free(reply);return ok;
}
static void xclip_fetch_received(struct xclip *x) {
    struct xclip_fetch *f=x->fetches;
    f->state=3;f->written=0;f->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
    (void)x;
}
static void xclip_report_owner(xcb_connection_t *c,struct xclip *x) {
    xcb_get_property_reply_t *reply=xcb_get_property_reply(c,xcb_get_property(c,1,x->window,x->targets_property,
        XCB_ATOM_ATOM,0,256),NULL);
    const char *mimes[CLIP_WIRE_MAX_MIMES];char names[CLIP_WIRE_MAX_MIMES][CLIP_WIRE_MIME_MAX+1];unsigned count=0;
    int text=0;
    if (reply && reply->type==XCB_ATOM_ATOM && reply->format==32) {
        const xcb_atom_t *atoms=xcb_get_property_value(reply);
        const int n=xcb_get_property_value_length(reply)/4;
        for (int i=0;i<n && count<CLIP_WIRE_MAX_MIMES-2;++i) {
            if (xclip_is_text_target(x,atoms[i])) { text=1;continue; }
            if (!xclip_atom_name(c,atoms[i],names[count],sizeof(names[count]))) continue;
            if (!clip_wire_mime_valid(names[count])) continue;   /* only real mime types */
            mimes[count]=names[count];++count;
        }
    }
    free(reply);
    /* Text first: toolkits pick the first type they understand. */
    const char *ordered[CLIP_WIRE_MAX_MIMES];unsigned total=0;
    if (text) { ordered[total++]="text/plain;charset=utf-8";ordered[total++]="text/plain"; }
    for (unsigned i=0;i<count && total<CLIP_WIRE_MAX_MIMES;++i)
        if (strcmp(mimes[i],"text/plain;charset=utf-8") && strcmp(mimes[i],"text/plain")) ordered[total++]=mimes[i];
    char message[CLIP_WIRE_MAX];
    if (total) xclip_send(x,message,clip_wire_format(message,sizeof(message),CLIP_WIRE_X_OWNER,ordered,total),-1);
    else { message[0]=CLIP_WIRE_X_GONE;xclip_send(x,message,1,-1); }
}
static void xclip_selection_notify(xcb_connection_t *c,struct xclip *x,xcb_selection_notify_event_t *e) {
    if (e->requestor!=x->window || e->selection!=x->clipboard) return;
    if (e->target==x->targets && (e->property==x->targets_property || e->property==XCB_ATOM_NONE)) {
        if (e->property==XCB_ATOM_NONE) {
            /* No TARGETS (very old client): assume text, the common case. */
            const char *text[2]={"text/plain;charset=utf-8","text/plain"};char message[CLIP_WIRE_MAX];
            xclip_send(x,message,clip_wire_format(message,sizeof(message),CLIP_WIRE_X_OWNER,text,2),-1);
        } else xclip_report_owner(c,x);
        return;
    }
    struct xclip_fetch *f=x->fetches;
    if (!f || f->state!=1 || e->target!=f->target) return;
    if (e->property==XCB_ATOM_NONE) { xclip_fetch_free(x);xclip_fetch_start(c,x);return; }
    int incr=0;
    if (!xclip_read_property(c,x,&f->bytes,&incr)) { xclip_fetch_free(x);xclip_fetch_start(c,x);return; }
    if (incr) { f->state=2;f->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;return; }
    xclip_fetch_received(x);
}
static void xclip_property_notify(xcb_connection_t *c,struct xclip *x,xcb_property_notify_event_t *e) {
    struct xclip_fetch *f=x->fetches;
    if (!f || f->state!=2 || e->window!=x->window || e->atom!=x->data_property ||
        e->state!=XCB_PROPERTY_NEW_VALUE) return;
    const size_t before=f->bytes.size;
    if (!xclip_read_property(c,x,&f->bytes,NULL)) { xclip_fetch_free(x);xclip_fetch_start(c,x);return; }
    f->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
    if (f->bytes.size==before) xclip_fetch_received(x);   /* a zero-length piece ends INCR */
}
static void xclip_owner_changed(xcb_connection_t *c,struct xclip *x,xcb_xfixes_selection_notify_event_t *e) {
    if (e->selection!=x->clipboard) return;
    if (e->owner==x->window) return;           /* our own SetSelectionOwner */
    x->owns=0;
    if (e->owner==XCB_WINDOW_NONE) {
        char gone=CLIP_WIRE_X_GONE;xclip_send(x,&gone,1,-1);return;
    }
    xcb_delete_property(c,x->window,x->targets_property);
    xcb_convert_selection(c,x->window,x->clipboard,x->targets,x->targets_property,e->selection_timestamp);
}

/* ---- waylandd's messages ---- */
static void xclip_command(xcb_connection_t *c,struct xclip *x,const char *message,size_t length,int fd) {
    struct clip_wire_parsed parsed;
    if (!clip_wire_parse(message,length,&parsed)) { if (fd>=0) close(fd);return; }
    if (parsed.type==CLIP_WIRE_OFFER) {
        if (fd>=0) close(fd);
        x->offer_count=0;
        for (unsigned i=0;i<parsed.count;++i) {
            strncpy(x->offer[x->offer_count],parsed.mimes[i],CLIP_WIRE_MIME_MAX);
            x->offer[x->offer_count++][CLIP_WIRE_MIME_MAX]=0;
        }
        if (x->offer_count) {
            x->owned_at=XCB_CURRENT_TIME;
            xcb_set_selection_owner(c,x->window,x->clipboard,XCB_CURRENT_TIME);
            x->owns=1;
        } else if (x->owns) {
            xcb_set_selection_owner(c,XCB_WINDOW_NONE,x->clipboard,XCB_CURRENT_TIME);
            x->owns=0;
        }
        return;
    }
    if (parsed.type==CLIP_WIRE_FETCH && fd>=0 && parsed.count==1) { xclip_fetch_queue(c,x,parsed.mimes[0],fd);return; }
    if (fd>=0) close(fd);
}

/* ---- integration with the helper's loop ---- */
static int xclip_init(xcb_connection_t *c,struct xclip *x,xcb_window_t root,int fd) {
    memset(x,0,sizeof(*x));x->fd=-1;
    if (fd<0) return 1;
    const xcb_query_extension_reply_t *ext=xcb_get_extension_data(c,&xcb_xfixes_id);
    if (!ext || !ext->present) { fprintf(stderr,"[brook-xwm] clipboard: no XFixes, bridge off\n");close(fd);return 1; }
    xcb_xfixes_query_version_reply_t *version=xcb_xfixes_query_version_reply(c,xcb_xfixes_query_version(c,5,0),NULL);
    if (!version) { close(fd);return 1; }
    free(version);
    x->fd=fd;x->xfixes_event=ext->first_event;
    x->clipboard=xclip_intern(c,"CLIPBOARD");x->targets=xclip_intern(c,"TARGETS");
    x->timestamp=xclip_intern(c,"TIMESTAMP");x->incr=xclip_intern(c,"INCR");
    x->text=xclip_intern(c,"TEXT");x->utf8=xclip_intern(c,"UTF8_STRING");x->multiple=xclip_intern(c,"MULTIPLE");
    x->targets_property=xclip_intern(c,"_BROOK_CLIP_TARGETS");x->data_property=xclip_intern(c,"_BROOK_CLIP_DATA");
    x->window=xcb_generate_id(c);
    const uint32_t values[]={1,XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_create_window(c,XCB_COPY_FROM_PARENT,x->window,root,-10,-10,1,1,0,XCB_WINDOW_CLASS_INPUT_ONLY,
                      XCB_COPY_FROM_PARENT,XCB_CW_OVERRIDE_REDIRECT|XCB_CW_EVENT_MASK,values);
    xcb_xfixes_select_selection_input(c,x->window,x->clipboard,
        XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER|XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY|
        XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
    return 1;
}
/* 1: the event was the bridge's. */
static int xclip_event(xcb_connection_t *c,struct xclip *x,xcb_generic_event_t *generic) {
    if (x->fd<0) return 0;
    const uint8_t type=generic->response_type&0x7f;
    if (type==x->xfixes_event+XCB_XFIXES_SELECTION_NOTIFY) {
        xclip_owner_changed(c,x,(xcb_xfixes_selection_notify_event_t *)generic);return 1;
    }
    switch (type) {
    case XCB_SELECTION_REQUEST: xclip_selection_request(c,x,(xcb_selection_request_event_t *)generic);return 1;
    case XCB_SELECTION_NOTIFY: xclip_selection_notify(c,x,(xcb_selection_notify_event_t *)generic);return 1;
    case XCB_SELECTION_CLEAR:
        if (((xcb_selection_clear_event_t *)generic)->selection==x->clipboard) x->owns=0;
        return 1;
    case XCB_PROPERTY_NOTIFY:
        if (((xcb_property_notify_event_t *)generic)->window!=x->window) return 0;
        xclip_property_notify(c,x,(xcb_property_notify_event_t *)generic);return 1;
    default: return 0;
    }
}
/* Adds the bridge's descriptors; returns the count added. */
static unsigned xclip_io_fds(struct xclip *x,struct pollfd *fds,unsigned capacity) {
    unsigned n=0;
    for (struct xclip_serve *s=x->serves;s && n<capacity;s=s->next) fds[n++]=(struct pollfd){s->fd,POLLIN,0};
    if (x->fetches && x->fetches->state==3 && n<capacity) fds[n++]=(struct pollfd){x->fetches->fd,POLLOUT,0};
    return n;
}
static unsigned xclip_poll_fds(struct xclip *x,struct pollfd *fds,unsigned capacity) {
    if (x->fd<0 || !capacity) return 0;
    fds[0]=(struct pollfd){x->fd,POLLIN,0};
    return 1+xclip_io_fds(x,fds+1,capacity-1);
}
static int xclip_timeout_ms(const struct xclip *x) {
    return x->serves || x->fetches?250:-1;
}
/* Services everything without blocking: channel, pipes, deadlines. 0: the
 * channel to waylandd failed (the bridge turns itself off, the WM goes on). */
static void xclip_service_io(xcb_connection_t *c,struct xclip *x) {
    const uint64_t now=xclip_now_ms();
    for (struct xclip_serve *s=x->serves,*next;s;s=next) {
        next=s->next;
        for (;;) {
            char chunk[65536];
            ssize_t n=read(s->fd,chunk,sizeof(chunk));
            if (n>0) { if (!xclip_append(&s->bytes,chunk,(size_t)n)) { xclip_serve_finish(c,x,s,0);break; } continue; }
            if (n==0) { xclip_serve_finish(c,x,s,1);break; }
            if (errno==EINTR) continue;
            if (errno!=EAGAIN && errno!=EWOULDBLOCK) { xclip_serve_finish(c,x,s,0);break; }
            if (now>s->deadline) xclip_serve_finish(c,x,s,0);
            break;
        }
    }
    struct xclip_fetch *f=x->fetches;
    if (f && f->state==3) {
        while (f->written<f->bytes.size) {
            ssize_t n=write(f->fd,f->bytes.data+f->written,f->bytes.size-f->written);
            if (n>0) { f->written+=(size_t)n;continue; }
            if (n<0 && errno==EINTR) continue;
            if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK) && now<=f->deadline) return;
            break;
        }
        xclip_fetch_free(x);xclip_fetch_start(c,x);
    } else if (f && now>f->deadline) {
        fprintf(stderr,"[brook-xwm] clipboard: X owner did not answer, transfer dropped\n");
        xclip_fetch_free(x);xclip_fetch_start(c,x);
    }
}
static void xclip_service(xcb_connection_t *c,struct xclip *x,
                          int (*route)(void *,const char *,size_t,int),void *context) {
    if (x->fd<0) return;
    for (unsigned rounds=0;rounds<32;++rounds) {
        char message[CLIP_WIRE_MAX];int fd=-1;
        ssize_t n=clip_wire_receive(x->fd,message,sizeof(message),&fd);
        if (n<0 && errno==EMSGSIZE) continue;
        if (n<0) break;
        if (n==0) { close(x->fd);x->fd=-1;return; }
        if (!route || !route(context,message,(size_t)n,fd))
            xclip_command(c,x,message,(size_t)n,fd);
    }
    xclip_service_io(c,x);
}
#endif
