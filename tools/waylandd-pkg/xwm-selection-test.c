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

static xcb_connection_t *c;
static xcb_window_t root,win;
static int clip;
static xcb_atom_t CLIPBOARD,TARGETS,UTF8,INCR,PNG,PROP;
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
    if (e->target==TARGETS) {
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
    /* A Wayland offer again, then cleared: the helper gives CLIPBOARD up. */
    offer(types,1);
    for (uint64_t end=now_ms()+5000;owner()!=helper;) { xcb_generic_event_t *e=wait_x(0xff,50);free(e);assert(now_ms()<end); }
    offer(NULL,0);
    for (uint64_t end=now_ms()+5000;owner()!=XCB_WINDOW_NONE;) { xcb_generic_event_t *e=wait_x(0xff,50);free(e);assert(now_ms()<end); }
    printf("XWM_SELECTION_PASS release on X clear and on Wayland clear\n");
    xcb_disconnect(c);return 0;
}
