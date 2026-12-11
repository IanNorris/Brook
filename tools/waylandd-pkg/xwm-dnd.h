#ifndef BROOK_XWM_DND_H
#define BROOK_XWM_DND_H
#include "xdnd-wire.h"

static void xwm_dnd_initialize(struct xwm *wm) {
    struct xwm_dnd *d=&wm->dnd;
#define XDND_ATOM(field,name) d->field=atom(wm,name)
    XDND_ATOM(selection,"XdndSelection");XDND_ATOM(aware,"XdndAware");
    XDND_ATOM(proxy_property,"XdndProxy");XDND_ATOM(enter,"XdndEnter");
    XDND_ATOM(position,"XdndPosition");XDND_ATOM(leave,"XdndLeave");XDND_ATOM(drop,"XdndDrop");
    XDND_ATOM(status,"XdndStatus");XDND_ATOM(finished,"XdndFinished");
    XDND_ATOM(copy,"XdndActionCopy");XDND_ATOM(uri,"text/uri-list");
#undef XDND_ATOM
}

static void xwm_dnd_client_message(struct xwm *wm,xcb_atom_t type,
                                   uint32_t a,uint32_t b,uint32_t c,uint32_t d) {
    struct xwm_dnd *source=&wm->dnd;
    xcb_client_message_event_t e={.response_type=XCB_CLIENT_MESSAGE,.format=32,
        .window=source->target,.type=type};
    e.data.data32[0]=source->transfer.window;
    e.data.data32[1]=a;e.data.data32[2]=b;e.data.data32[3]=c;e.data.data32[4]=d;
    xcb_send_event(wm->xcb,0,source->proxy,XCB_EVENT_MASK_NO_EVENT,(const char *)&e);
}

static void xwm_dnd_clear(struct xwm *wm,int notify,int succeeded) {
    struct xwm_dnd *d=&wm->dnd;
    if (!d->generation) return;
    if (!d->dropped && d->proxy) xwm_dnd_client_message(wm,d->leave,0,0,0,0);
    if (notify) (void)xdnd_send(wm->clip.fd,XDND_FINISH,d->generation,d->target,0,0,0,succeeded,-1);
    while (d->transfer.serves) xclip_serve_finish(wm->xcb,&d->transfer,d->transfer.serves,0);
    if (d->transfer.window) xcb_destroy_window(wm->xcb,d->transfer.window);
    d->transfer=(struct xclip){.fd=-1};
    d->generation=d->deadline=0;d->target=d->proxy=0;
    d->version=d->formats=0;d->accepted=d->dropped=0;
}

static int xwm_dnd_file_request(void *context,const char *mime,int fd) {
    struct xwm *wm=context;
    struct xwm_dnd *d=&wm->dnd;
    uint32_t format=xdnd_format(mime);
    return d->accepted && (d->formats&format) &&
        xdnd_send(wm->clip.fd,XDND_REQUEST,d->generation,d->target,format,0,0,0,fd);
}

static void xwm_dnd_begin(struct xwm *wm,const struct xdnd_packet *packet) {
    struct xwm_dnd *d=&wm->dnd;
    xwm_dnd_clear(wm,0,0);
    struct window *window=find(wm,packet->window);
    if (!window || !(window->state.flags&BXWM_MAPPED) || !d->selection) return;
    d->generation=packet->generation;d->target=packet->window;d->formats=packet->formats;
    xcb_window_t proxy=property_word(wm,d->target,d->proxy_property,0);
    if (proxy && property_word(wm,proxy,d->proxy_property,0)!=proxy) proxy=0;
    xcb_window_t receiver=proxy?proxy:d->target;
    const uint32_t version=property_word(wm,receiver,d->aware,0);
    if (version<3) { xwm_dnd_clear(wm,1,0);return; }
    d->proxy=receiver;d->version=version>5?5:version;
    d->deadline=xclip_now_ms()+60000;
    d->transfer=(struct xclip){
        .fd=-1,.window=xcb_generate_id(wm->xcb),.clipboard=d->selection,
        .targets=wm->clip.targets,.timestamp=wm->clip.timestamp,.incr=wm->clip.incr,
        .text=wm->clip.text,.utf8=wm->clip.utf8,.multiple=wm->clip.multiple,
        .request=xwm_dnd_file_request,.request_context=wm,.requestor_target=d->target,
        .requestor_proxy=proxy,.requestor_client_mask=wm->client_mask,.owns=1};
    const uint32_t values[]={1};
    xcb_create_window(wm->xcb,XCB_COPY_FROM_PARENT,d->transfer.window,wm->root,-5,-5,1,1,0,
        XCB_WINDOW_CLASS_INPUT_ONLY,XCB_COPY_FROM_PARENT,XCB_CW_OVERRIDE_REDIRECT,values);
    uint32_t atoms[3]={0};unsigned count=0;
    for (uint32_t bit=1;bit<=XDND_PLAIN;bit<<=1) if (d->formats&bit) {
        const char *mime=xdnd_mime(bit);
        strcpy(d->transfer.offer[d->transfer.offer_count++],mime);
        if (bit==XDND_URI) atoms[count++]=d->uri;
        else if (!(d->formats&XDND_UTF8) || bit==XDND_UTF8) {
            atoms[count++]=wm->clip.utf8;
            atoms[count++]=xclip_intern(wm->xcb,mime);
        }
    }
    xcb_set_selection_owner(wm->xcb,d->transfer.window,d->selection,XCB_CURRENT_TIME);
    xwm_dnd_client_message(wm,d->enter,d->version<<24,atoms[0],atoms[1],atoms[2]);
}

static int xwm_dnd_command(void *context,const char *message,size_t length,int fd) {
    if (!length || (unsigned char)message[0]!=(XDND_WIRE_MAGIC&0xffu)) return 0;
    struct xwm *wm=context;struct xwm_dnd *d=&wm->dnd;
    struct xdnd_packet packet;
    const int valid=xdnd_decode(message,length,fd,&packet);
    if (fd>=0) close(fd);
    if (!valid) return 1;
    if (packet.operation==XDND_ENTER) { xwm_dnd_begin(wm,&packet);return 1; }
    if (packet.generation!=d->generation || packet.window!=d->target) return 1;
    if (packet.operation==XDND_MOVE && !d->dropped) {
        uint32_t xy=(uint32_t)(uint16_t)packet.x<<16 | (uint16_t)packet.y;
        d->deadline=xclip_now_ms()+60000;
        xwm_dnd_client_message(wm,d->position,0,xy,XCB_CURRENT_TIME,d->copy);
    } else if (packet.operation==XDND_DROP && d->accepted && !d->dropped) {
        d->dropped=1;
        d->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
        xwm_dnd_client_message(wm,d->drop,0,XCB_CURRENT_TIME,0,0);
    } else if (packet.operation==XDND_LEAVE) xwm_dnd_clear(wm,0,0);
    return 1;
}

static int xwm_dnd_event(struct xwm *wm,xcb_generic_event_t *generic) {
    struct xwm_dnd *d=&wm->dnd;
    const uint8_t type=generic->response_type&127;
    if (!d->generation) return 0;
    if (type==XCB_CLIENT_MESSAGE) {
        const xcb_client_message_event_t *e=(const void *)generic;
        if (e->type!=d->status && e->type!=d->finished) return 0;
        if (e->format!=32 || e->window!=d->transfer.window ||
            (e->data.data32[0]!=d->target && e->data.data32[0]!=d->proxy)) return 1;
        if (e->type==d->status && !d->dropped) {
            d->accepted=(e->data.data32[1]&1u) && e->data.data32[4]==d->copy;
            (void)xdnd_send(wm->clip.fd,XDND_STATUS,d->generation,d->target,0,0,0,d->accepted,-1);
        } else if (e->type==d->finished && d->dropped)
            xwm_dnd_clear(wm,1,d->version<5 || ((e->data.data32[1]&1u) && e->data.data32[2]==d->copy));
        return 1;
    }
    if (type==XCB_SELECTION_REQUEST) {
        xcb_selection_request_event_t *e=(void *)generic;
        if (e->selection!=d->selection || e->owner!=d->transfer.window) return 0;
        xclip_selection_request(wm->xcb,&d->transfer,e);
        return 1;
    }
    if (type==XCB_SELECTION_CLEAR) {
        const xcb_selection_clear_event_t *e=(const void *)generic;
        if (e->selection==d->selection && e->owner==d->transfer.window) {
            xwm_dnd_clear(wm,1,0);
            return 1;
        }
    }
    if (type==XCB_DESTROY_NOTIFY || type==XCB_UNMAP_NOTIFY) {
        xcb_window_t window=type==XCB_DESTROY_NOTIFY
            ?((xcb_destroy_notify_event_t *)generic)->window:((xcb_unmap_notify_event_t *)generic)->window;
        if (window==d->target || window==d->proxy) xwm_dnd_clear(wm,1,0);
    }
    return 0;
}

static void xwm_dnd_service(struct xwm *wm) {
    if (!wm->dnd.generation) return;
    if (wm->clip.fd<0 || xclip_now_ms()>wm->dnd.deadline) xwm_dnd_clear(wm,1,0);
    else xclip_service_io(wm->xcb,&wm->dnd.transfer);
}
#endif
