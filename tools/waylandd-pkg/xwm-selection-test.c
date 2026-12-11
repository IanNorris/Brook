/* brook-xwm's CLIPBOARD bridge against an isolated Xvfb. This fixture plays
 * waylandd on the clipboard channel and ordinary X clients on the display:
 *   Wayland -> X: TARGETS, UTF8_STRING text, a 3 MiB image/png (appended
 *   property pieces), refusal of an unoffered type, release on clear;
 *   X -> Wayland: owner report with mime types, UTF8 text fetch, an INCR
 *   image fetch, owner gone.
 * Usage: xwm-selection-test :N <control fd> <clipboard fd> */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include "clipboard-wire.h"
#include "xdnd-wire.h"

static xcb_connection_t *c;
static xcb_window_t root,win;
static int clip;
static xcb_atom_t CLIPBOARD,TARGETS,UTF8,INCR,PNG,PROP,XDND_SELECTION,XDND_URI_TYPE;
static const char inbound_uri[]="file:///data/home/from%20x11.txt\r\n";
static xcb_atom_t intern(const char *name) {
    xcb_intern_atom_reply_t *r=xcb_intern_atom_reply(c,xcb_intern_atom(c,0,(uint16_t)strlen(name),name),NULL);
    assert(r);xcb_atom_t a=r->atom;free(r);return a;
}
static uint64_t now_ms(void) { struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+t.tv_nsec/1000000; }

/* What this fixture serves while it owns CLIPBOARD as an X client. */
static const char *x_text="text from X";
static uint8_t *x_png;static size_t x_png_size;
static int incr_stage;static xcb_window_t incr_requestor;static xcb_atom_t incr_property;static size_t incr_sent;
static void answer(xcb_selection_request_event_t *e) {
    xcb_atom_t property=e->property;
    if (e->selection==XDND_SELECTION && e->target==XDND_URI_TYPE) {
        xcb_change_property(c,XCB_PROP_MODE_REPLACE,e->requestor,property,e->target,8,sizeof(inbound_uri)-1,inbound_uri);
    } else if (e->target==TARGETS) {
        xcb_atom_t list[3]={TARGETS,UTF8,PNG};
        xcb_change_property(c,XCB_PROP_MODE_REPLACE,e->requestor,property,XCB_ATOM_ATOM,32,3,list);
    } else if (e->target==UTF8) {
        xcb_change_property(c,XCB_PROP_MODE_REPLACE,e->requestor,property,UTF8,8,(uint32_t)strlen(x_text),x_text);
    } else if (e->target==PNG) {
        /* INCR: announce, then pieces as the requestor deletes each one. */
        const uint32_t size=(uint32_t)x_png_size;
        uint32_t mask=XCB_EVENT_MASK_PROPERTY_CHANGE;
        xcb_change_window_attributes(c,e->requestor,XCB_CW_EVENT_MASK,&mask);
        xcb_change_property(c,XCB_PROP_MODE_REPLACE,e->requestor,property,INCR,32,1,&size);
        incr_stage=1;incr_requestor=e->requestor;incr_property=property;incr_sent=0;
    } else property=XCB_ATOM_NONE;
    xcb_selection_notify_event_t n={.response_type=XCB_SELECTION_NOTIFY,.time=e->time,.requestor=e->requestor,
        .selection=e->selection,.target=e->target,.property=property};
    xcb_send_event(c,0,e->requestor,0,(const char *)&n);xcb_flush(c);
}
static void incr_next(xcb_property_notify_event_t *e) {
    if (!incr_stage || e->window!=incr_requestor || e->atom!=incr_property || e->state!=XCB_PROPERTY_DELETE) return;
    size_t piece=x_png_size-incr_sent;if (piece>200000) piece=200000;
    xcb_change_property(c,XCB_PROP_MODE_REPLACE,incr_requestor,incr_property,PNG,8,(uint32_t)piece,x_png+incr_sent);
    incr_sent+=piece;
    if (!piece) incr_stage=0;
    xcb_flush(c);
}
/* Pumps X events (answering requests) until one of `type` for win arrives. */
static xcb_generic_event_t *wait_x(uint8_t type,int timeout_ms) {
    const uint64_t end=now_ms()+(uint64_t)timeout_ms;
    for (;;) {
        xcb_generic_event_t *e;
        while ((e=xcb_poll_for_event(c))) {
            const uint8_t t=e->response_type&0x7f;
            if (t==XCB_SELECTION_REQUEST) answer((void *)e);
            else if (t==XCB_PROPERTY_NOTIFY) incr_next((void *)e);
            if (t==type) return e;
            free(e);
        }
        assert(!xcb_connection_has_error(c));
        if (now_ms()>end) return NULL;
        struct pollfd p={xcb_get_file_descriptor(c),POLLIN,0};poll(&p,1,20);
    }
}
/* Pumps X while waiting for one clipboard-channel record. */
static ssize_t wait_clip(char *message,int *fd,int timeout_ms) {
    const uint64_t end=now_ms()+(uint64_t)timeout_ms;
    for (;;) {
        ssize_t n=clip_wire_receive(clip,message,CLIP_WIRE_MAX,fd);
        if (n>0) return n;
        assert(n<0 && errno==EAGAIN);
        if (now_ms()>end) return -1;
        xcb_generic_event_t *e=wait_x(0xff,20);free(e);
    }
}
static void offer(const char *const *mimes,unsigned count) {
    char m[CLIP_WIRE_MAX];size_t n=clip_wire_format(m,sizeof(m),CLIP_WIRE_OFFER,mimes,count);
    assert(clip_wire_send(clip,m,n,-1)==(ssize_t)n);
}
static xcb_window_t owner(void) {
    xcb_get_selection_owner_reply_t *r=xcb_get_selection_owner_reply(c,xcb_get_selection_owner(c,CLIPBOARD),NULL);
    assert(r);xcb_window_t o=r->owner;free(r);return o;
}
/* Converts as an X requestor; the helper asks "waylandd" (us) for the bytes
 * with W, which `serve` answers. Returns the property bytes or NULL (refused). */
static uint8_t *convert(xcb_atom_t target,const void *serve,size_t serve_size,size_t *size,xcb_atom_t *type) {
    xcb_delete_property(c,win,PROP);
    xcb_convert_selection(c,win,CLIPBOARD,target,PROP,XCB_CURRENT_TIME);xcb_flush(c);
    if (serve) {
        char m[CLIP_WIRE_MAX];int fd=-1;ssize_t n=wait_clip(m,&fd,5000);
        struct clip_wire_parsed p;
        assert(n>0 && fd>=0 && clip_wire_parse(m,(size_t)n,&p) && p.type=='W' && p.count==1);
        const uint8_t *b=serve;
        for (size_t at=0;at<serve_size;) {
            ssize_t w=write(fd,b+at,serve_size-at);
            if (w>0) at+=(size_t)w; else { assert(errno==EAGAIN);xcb_generic_event_t *e=wait_x(0xff,5);free(e); }
        }
        close(fd);
    }
    xcb_selection_notify_event_t *e=(void *)wait_x(XCB_SELECTION_NOTIFY,8000);
    assert(e && e->target==target);
    const xcb_atom_t property=e->property;free(e);
    if (property==XCB_ATOM_NONE) return NULL;
    xcb_get_property_reply_t *r=xcb_get_property_reply(c,xcb_get_property(c,1,win,PROP,XCB_GET_PROPERTY_TYPE_ANY,0,1u<<24),NULL);
    assert(r && !r->bytes_after);
    *size=(size_t)xcb_get_property_value_length(r)*(r->format/8);*type=r->type;
    uint8_t *out=malloc(*size+1);memcpy(out,xcb_get_property_value(r),*size);free(r);
    return out;
}

static xcb_client_message_event_t wait_client_message(xcb_atom_t atom) {
    const uint64_t end=now_ms()+5000;
    for (;;) {
        xcb_generic_event_t *e=wait_x(XCB_CLIENT_MESSAGE,200);
        if (e) {
            const xcb_client_message_event_t out=*(xcb_client_message_event_t *)e;
            free(e);
            if (out.type==atom)return out;
        }
        assert(now_ms()<end);
    }
}
static void send_drag_response(xcb_window_t source,xcb_window_t target,xcb_atom_t kind,
                               xcb_atom_t copy,int finished) {
    xcb_client_message_event_t message={.response_type=XCB_CLIENT_MESSAGE,.format=32,
        .window=source,.type=kind};
    message.data.data32[0]=target;message.data.data32[1]=1;
    message.data.data32[finished?2:4]=copy;
    xcb_send_event(c,0,source,0,(const char *)&message);
    xcb_flush(c);
}
static void test_xdnd_outbound(xcb_window_t clipboard_owner) {
    const xcb_atom_t aware=intern("XdndAware"),selection=intern("XdndSelection");
    const xcb_atom_t enter=intern("XdndEnter"),position=intern("XdndPosition"),status=intern("XdndStatus");
    const xcb_atom_t drop=intern("XdndDrop"),finished=intern("XdndFinished"),copy=intern("XdndActionCopy");
    const xcb_atom_t uri=intern("text/uri-list");
    const uint32_t version=5;
    const xcb_window_t target=xcb_generate_id(c);
    const uint32_t mask=1;
    xcb_create_window(c,XCB_COPY_FROM_PARENT,target,root,20,20,100,100,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      XCB_COPY_FROM_PARENT,XCB_CW_OVERRIDE_REDIRECT,&mask);
    xcb_change_property(c,XCB_PROP_MODE_REPLACE,target,aware,XCB_ATOM_ATOM,32,1,&version);
    xcb_map_window(c,target);xcb_flush(c);
    xcb_generic_event_t *init=wait_x(0xff,50);free(init);

    assert(xdnd_send(clip,XDND_ENTER,17,target,XDND_URI,0,0,0,-1));
    xcb_client_message_event_t e=wait_client_message(enter);
    const xcb_window_t source=e.data.data32[0];
    assert(e.window==target && source && e.data.data32[1]==(5u<<24) && e.data.data32[2]==uri);
    assert(xdnd_send(clip,XDND_MOVE,17,target,0,50,60,0,-1));
    e=wait_client_message(position);
    assert(e.window==target && e.data.data32[0]==source && e.data.data32[2]==(50u<<16|60u) && e.data.data32[4]==copy);
    send_drag_response(source,target,status,copy,0);
    char wire[CLIP_WIRE_MAX];struct xdnd_packet packet;int fd=-1;
    ssize_t n=wait_clip(wire,&fd,5000);
    assert(n>0 && xdnd_decode(wire,(size_t)n,fd,&packet) && packet.operation==XDND_STATUS && packet.accepted);
    assert(xdnd_send(clip,XDND_DROP,16,target,0,0,0,0,-1)); /* stale */
    assert(xdnd_send(clip,XDND_DROP,17,target,0,0,0,0,-1));
    e=wait_client_message(drop);
    assert(e.window==target && e.data.data32[0]==source);

    xcb_convert_selection(c,target,selection,uri,PROP,XCB_CURRENT_TIME);
    xcb_flush(c);
    n=wait_clip(wire,&fd,5000);
    assert(n>0 && xdnd_decode(wire,(size_t)n,fd,&packet) && packet.operation==XDND_REQUEST &&
           packet.generation==17 && packet.formats==XDND_URI);
    static const char bytes[]="file:///data/home/with%20spaces.txt\r\n";
    assert(write(fd,bytes,sizeof(bytes)-1)==sizeof(bytes)-1);
    close(fd);
    xcb_selection_notify_event_t *notify=(void *)wait_x(XCB_SELECTION_NOTIFY,8000);
    assert(notify && notify->requestor==target && notify->selection==selection && notify->property==PROP);
    free(notify);
    xcb_get_property_reply_t *property=xcb_get_property_reply(c,xcb_get_property(c,1,target,PROP,uri,0,32),NULL);
    assert(property && property->type==uri && property->format==8 &&
           xcb_get_property_value_length(property)==sizeof(bytes)-1 &&
           !memcmp(xcb_get_property_value(property),bytes,sizeof(bytes)-1));
    free(property);
    send_drag_response(source,target,finished,copy,1);
    n=wait_clip(wire,&fd,5000);
    assert(n>0 && xdnd_decode(wire,(size_t)n,fd,&packet) && packet.operation==XDND_FINISH && packet.accepted);
    assert(owner()==clipboard_owner);
    xcb_destroy_window(c,target);xcb_flush(c);
    printf("XWM_XDND_W2X_PASS URI, copy negotiation, stale drop refused, clipboard owner unchanged\n");
}

static void send_xdnd(xcb_window_t target,xcb_window_t source,xcb_atom_t op,
                      uint32_t a,uint32_t b,uint32_t c0,uint32_t d) {
    xcb_client_message_event_t e={.response_type=XCB_CLIENT_MESSAGE,.window=target,.format=32,.type=op};
    e.data.data32[0]=source;e.data.data32[1]=a;e.data.data32[2]=b;
    e.data.data32[3]=c0;e.data.data32[4]=d;
    xcb_send_event(c,0,target,0,(const char *)&e);xcb_flush(c);
}
static struct xdnd_packet dnd_packet(uint32_t operation) {
    char data[CLIP_WIRE_MAX];int fd=-1;
    const ssize_t n=wait_clip(data,&fd,5000);
    struct xdnd_packet p;
    assert(n>0 && xdnd_decode(data,(size_t)n,fd,&p) && p.operation==operation);
    return p;
}
static void test_xdnd_inbound(xcb_window_t clipboard_owner) {
    XDND_SELECTION=intern("XdndSelection");XDND_URI_TYPE=intern("text/uri-list");
    const xcb_atom_t enter=intern("XdndEnter"),position=intern("XdndPosition"),status=intern("XdndStatus");
    const xcb_atom_t drop=intern("XdndDrop"),finished=intern("XdndFinished"),copy=intern("XdndActionCopy");
    const uint32_t override=1;
    const xcb_window_t source=xcb_generate_id(c);
    xcb_create_window(c,XCB_COPY_FROM_PARENT,source,root,20,20,100,100,0,XCB_WINDOW_CLASS_INPUT_OUTPUT,
                      XCB_COPY_FROM_PARENT,XCB_CW_OVERRIDE_REDIRECT,&override);
    xcb_map_window(c,source);
    xcb_set_selection_owner(c,source,XDND_SELECTION,XCB_CURRENT_TIME);xcb_flush(c);
    struct xdnd_packet p=dnd_packet(XDND_IN_SOURCE);
    assert(p.window==source && p.accepted);
    const uint64_t id=p.generation;
    assert(xdnd_claim(clip,id,source,root));
    p=dnd_packet(XDND_IN_READY);assert(!p.accepted);
    assert(xdnd_claim(clip,id,source,source));
    p=dnd_packet(XDND_IN_READY);assert(p.accepted);
    assert(xdnd_send(clip,XDND_IN_ROUTE,id,source,0,400,350,1,-1));
    xcb_window_t proxy=0;
    for (uint64_t end=now_ms()+5000;!proxy;) {
        xcb_query_pointer_reply_t *pointer=xcb_query_pointer_reply(c,xcb_query_pointer(c,root),NULL);
        if (pointer && pointer->root_x==400 && pointer->root_y==350) proxy=pointer->child;
        free(pointer);assert(now_ms()<end);
        struct timespec delay={.tv_nsec=1000000};nanosleep(&delay,NULL);
    }
    assert(proxy!=source);
    send_xdnd(proxy,source,enter,5u<<24,XDND_URI_TYPE,0,0);
    p=dnd_packet(XDND_IN_TYPES);
    assert(p.generation==id && p.formats==XDND_URI);
    assert(xdnd_send(clip,XDND_IN_ACCEPT,id,source,0,0,0,0,-1));
    assert(!wait_x(XCB_CLIENT_MESSAGE,100)); /* Enter and a native refusal aren't Position. */
    send_xdnd(proxy,source,position,0,400u<<16|350u,0,copy);
    xcb_client_message_event_t e=wait_client_message(status);
    assert(e.window==source && !(e.data.data32[1]&1u));
    assert(xdnd_send(clip,XDND_IN_ACCEPT,id,source,0,0,0,1,-1));
    e=wait_client_message(status);
    assert(e.window==source && (e.data.data32[1]&1u) && e.data.data32[4]==copy);

    send_xdnd(proxy,source,drop,0,0,0,0);
    char data[CLIP_WIRE_MAX];int fd=-1;
    assert(wait_clip(data,&fd,100)<0); /* protocol drop cannot forge a routed release */
    assert(xdnd_send(clip,XDND_IN_RELEASE,id,source,0,0,0,1,-1));
    p=dnd_packet(XDND_IN_DROP);assert(p.generation==id);
    int pipes[2];assert(pipe2(pipes,O_CLOEXEC|O_NONBLOCK)==0);
    assert(xdnd_send(clip,XDND_IN_FETCH,id,source,XDND_URI,0,0,0,pipes[1]));
    close(pipes[1]);
    size_t used=0;
    for (uint64_t end=now_ms()+5000;;) {
        ssize_t read_n=read(pipes[0],data+used,sizeof(data)-used);
        if (!read_n) break;
        if (read_n>0) { used+=(size_t)read_n;continue; }
        assert(errno==EAGAIN && now_ms()<end);
        xcb_generic_event_t *event=wait_x(0xff,20);free(event);
    }
    close(pipes[0]);
    assert(used==sizeof(inbound_uri)-1 && !memcmp(data,inbound_uri,used));
    assert(xdnd_send(clip,XDND_IN_FINISH,id,source,0,0,0,1,-1));
    e=wait_client_message(finished);
    assert(e.window==source && e.data.data32[0]==proxy && (e.data.data32[1]&1u) &&
           e.data.data32[2]==copy && owner()==clipboard_owner);
    xcb_destroy_window(c,source);xcb_flush(c);
    printf("XWM_XDND_X2W_PASS proxy, origin refusal, actual release required, URI fetch, clipboard unchanged\n");
}

int main(int argc,char **argv) {
    assert(argc==4);
    clip=atoi(argv[3]);(void)argv[2];
    c=xcb_connect(argv[1],NULL);assert(!xcb_connection_has_error(c));
    root=xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;
    win=xcb_generate_id(c);
    uint32_t mask=XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(c,XCB_COPY_FROM_PARENT,win,root,0,0,1,1,0,XCB_WINDOW_CLASS_INPUT_ONLY,XCB_COPY_FROM_PARENT,XCB_CW_EVENT_MASK,&mask);
    CLIPBOARD=intern("CLIPBOARD");TARGETS=intern("TARGETS");UTF8=intern("UTF8_STRING");
    INCR=intern("INCR");PNG=intern("image/png");PROP=intern("FIXTURE_PROP");
    x_png_size=700000;x_png=malloc(x_png_size);
    for (size_t i=0;i<x_png_size;++i) x_png[i]=(uint8_t)(i*7u+(i>>9));

    /* Wayland -> X: the helper takes CLIPBOARD for the offer. */
    const char *types[2]={"text/plain;charset=utf-8","image/png"};
    for (uint64_t end=now_ms()+10000;owner()==XCB_WINDOW_NONE;) {
        offer(types,2);
        xcb_generic_event_t *e=wait_x(0xff,200);free(e);
        assert(now_ms()<end);
    }
    const xcb_window_t helper=owner();assert(helper!=win);
    size_t size;xcb_atom_t type;
    uint8_t *data=convert(TARGETS,NULL,0,&size,&type);
    assert(data && type==XCB_ATOM_ATOM);
    int utf8=0,png=0;
    for (size_t i=0;i<size/4;++i) { xcb_atom_t a;memcpy(&a,data+i*4,4);utf8|=a==UTF8;png|=a==PNG; }
    assert(utf8 && png);free(data);
    data=convert(UTF8,"hello from wayland",18,&size,&type);
    assert(data && size==18 && type==UTF8 && !memcmp(data,"hello from wayland",18));free(data);
    const size_t big=3u<<20;uint8_t *image=malloc(big);
    for (size_t i=0;i<big;++i) image[i]=(uint8_t)(i*131u>>3);
    data=convert(PNG,image,big,&size,&type);
    assert(data && size==big && type==PNG && !memcmp(data,image,big));free(data);free(image);
    assert(!convert(intern("image/jpeg"),NULL,0,&size,&type));   /* not offered: refused */
    printf("XWM_SELECTION_W2X_PASS targets, utf8, 3 MiB png, refusal\n");

    /* X -> Wayland: an X client takes CLIPBOARD; waylandd hears its types. */
    xcb_set_selection_owner(c,win,CLIPBOARD,XCB_CURRENT_TIME);xcb_flush(c);
    char m[CLIP_WIRE_MAX];int fd=-1;struct clip_wire_parsed p;ssize_t n;
    do {
        n=wait_clip(m,&fd,5000);
        assert(n>0 && clip_wire_parse(m,(size_t)n,&p));
    } while (p.type!='X');
    assert(p.count==3 && !strcmp(p.mimes[0],"text/plain;charset=utf-8") && !strcmp(p.mimes[1],"text/plain") &&
           !strcmp(p.mimes[2],"image/png"));
    /* Fetches: text, then a 700 kB INCR image. */
    const char *want[2]={"text/plain","image/png"};
    const void *expect[2]={x_text,x_png};const size_t expect_size[2]={strlen(x_text),x_png_size};
    for (unsigned k=0;k<2;++k) {
        int pipe_fds[2];assert(pipe2(pipe_fds,O_CLOEXEC|O_NONBLOCK)==0);
        n=(ssize_t)clip_wire_format(m,sizeof(m),CLIP_WIRE_FETCH,want+k,1);
        assert(clip_wire_send(clip,m,(size_t)n,pipe_fds[1])==n);close(pipe_fds[1]);
        uint8_t *got=malloc(expect_size[k]+1);size_t used=0;
        for (uint64_t end=now_ms()+10000;;) {
            ssize_t r=read(pipe_fds[0],got+used,expect_size[k]+1-used);
            if (r==0) break;
            if (r>0) { used+=(size_t)r;continue; }
            assert(errno==EAGAIN && now_ms()<end);
            xcb_generic_event_t *e=wait_x(0xff,10);free(e);
        }
        close(pipe_fds[0]);
        assert(used==expect_size[k] && !memcmp(got,expect[k],used));free(got);
    }
    printf("XWM_SELECTION_X2W_PASS owner types, utf8 fetch, INCR image fetch\n");

    /* The X owner releases it: waylandd hears "x". */
    xcb_set_selection_owner(c,XCB_WINDOW_NONE,CLIPBOARD,XCB_CURRENT_TIME);xcb_flush(c);
    n=wait_clip(m,&fd,5000);assert(n==1 && m[0]=='x');
    /* A Wayland offer again, then the independent XDND selection. */
    offer(types,1);
    for (uint64_t end=now_ms()+5000;owner()!=helper;) { xcb_generic_event_t *e=wait_x(0xff,50);free(e);assert(now_ms()<end); }
    test_xdnd_outbound(helper);
    test_xdnd_inbound(helper);
    offer(NULL,0);
    for (uint64_t end=now_ms()+5000;owner()!=XCB_WINDOW_NONE;) { xcb_generic_event_t *e=wait_x(0xff,50);free(e);assert(now_ms()<end); }
    printf("XWM_SELECTION_PASS release on X clear and on Wayland clear\n");
    xcb_disconnect(c);return 0;
}
