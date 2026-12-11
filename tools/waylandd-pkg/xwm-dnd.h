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
    XDND_ATOM(type_list,"XdndTypeList");XDND_ATOM(incoming_property,"_BROOK_XDND_DATA");
#undef XDND_ATOM
    const xcb_query_extension_reply_t *ext=xcb_get_extension_data(wm->xcb,&xcb_test_id);
    d->xtest=ext && ext->present;
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source monitor xtest=%u xfixes=%u\n",
                           d->xtest,wm->clip.xfixes_event);
    if (d->xtest)
        xcb_xfixes_select_selection_input(wm->xcb,wm->clip.window,d->selection,
            XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
            XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
            XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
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
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd target xid=0x%x aware_version=%u\n",d->target,version);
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
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd enter xid=0x%x version=%u\n",d->target,d->version);
}

static int xwm_dnd_in_send(struct xwm *wm,uint32_t operation,uint32_t formats,int accepted) {
    const struct xwm_dnd_in *in=&wm->dnd.incoming;
    return xdnd_send(wm->clip.fd,operation,in->generation,in->owner,formats,0,0,accepted,-1);
}
static void xwm_dnd_in_response(struct xwm *wm,xcb_atom_t type,int accepted) {
    struct xwm_dnd *d=&wm->dnd;
    const struct xwm_dnd_in *in=&d->incoming;
    if (!in->source) return;
    xcb_client_message_event_t event={.response_type=XCB_CLIENT_MESSAGE,.format=32,
        .window=in->source,.type=type};
    event.data.data32[0]=in->proxy;
    if (type==d->status) {
        /* Always request position updates; the Wayland hit can change while
         * the private X proxy continues covering the pointer. */
        event.data.data32[1]=2u|!!accepted;
        event.data.data32[4]=accepted?d->copy:0;
    } else if (in->version>=5) {
        event.data.data32[1]=!!accepted;
        event.data.data32[2]=accepted?d->copy:0;
    }
    xcb_send_event(wm->xcb,0,in->source,XCB_EVENT_MASK_NO_EVENT,(const char *)&event);
}
static void xwm_dnd_in_clear(struct xwm *wm,int notify,int accepted) {
    struct xwm_dnd *d=&wm->dnd;
    struct xwm_dnd_in *in=&d->incoming;
    if (!in->generation) return;
    if (in->drop_pending) xwm_dnd_in_response(wm,d->finished,accepted);
    if (notify) (void)xwm_dnd_in_send(wm,XDND_IN_SOURCE,0,0);
    while (in->transfer.fetches) xclip_fetch_free(&in->transfer);
    if (in->proxy) xcb_destroy_window(wm->xcb,in->proxy);
    *in=(struct xwm_dnd_in){.transfer={.fd=-1}};
}
static void xwm_dnd_in_owner(struct xwm *wm,xcb_window_t owner) {
    struct xwm_dnd *d=&wm->dnd;
    xwm_dnd_in_clear(wm,1,0);
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source selection owner=0x%x\n",owner);
    if (!owner || owner==d->transfer.window || d->next_incoming==UINT64_MAX) return;
    d->incoming.generation=++d->next_incoming;
    d->incoming.owner=owner;
    d->incoming.deadline=xclip_now_ms()+2000;
    (void)xwm_dnd_in_send(wm,XDND_IN_SOURCE,0,1);
}
static void xwm_dnd_in_claim(struct xwm *wm,uint32_t candidate) {
    struct xwm_dnd *d=&wm->dnd;
    struct xwm_dnd_in *in=&d->incoming;
    const struct window *origin=find(wm,candidate);
    if (in->armed || !origin || !(origin->state.flags&BXWM_MAPPED) ||
        ((candidate^in->owner)&~wm->client_mask)) {
        if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source claim refused owner=0x%x origin=0x%x\n",
                               in->owner,candidate);
        (void)xwm_dnd_in_send(wm,XDND_IN_READY,0,0);
        return;
    }
    xcb_get_selection_owner_reply_t *owner=xcb_get_selection_owner_reply(wm->xcb,
        xcb_get_selection_owner(wm->xcb,d->selection),NULL);
    const int matches=owner && owner->owner==in->owner;
    free(owner);
    if (!matches) {
        if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source claim became stale owner=0x%x\n",in->owner);
        (void)xwm_dnd_in_send(wm,XDND_IN_READY,0,0);
        return;
    }

    in->proxy=xcb_generate_id(wm->xcb);
    const uint32_t values[]={1,XCB_EVENT_MASK_PROPERTY_CHANGE};
    xcb_create_window(wm->xcb,XCB_COPY_FROM_PARENT,in->proxy,wm->root,0,0,1,1,0,
        XCB_WINDOW_CLASS_INPUT_ONLY,XCB_COPY_FROM_PARENT,XCB_CW_OVERRIDE_REDIRECT|XCB_CW_EVENT_MASK,values);
    const uint32_t version=5;
    xcb_change_property(wm->xcb,XCB_PROP_MODE_REPLACE,in->proxy,d->aware,XCB_ATOM_ATOM,32,1,&version);
    in->transfer=(struct xclip){.fd=-1,.window=in->proxy,.clipboard=d->selection,.expected_owner=in->owner,
         .incr=wm->clip.incr,.data_property=d->incoming_property};
    in->armed=1;in->deadline=xclip_now_ms()+60000;
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source proxy ready owner=0x%x origin=0x%x proxy=0x%x\n",
                           in->owner,candidate,in->proxy);
    (void)xwm_dnd_in_send(wm,XDND_IN_READY,0,1);
}
static void xwm_dnd_in_route(struct xwm *wm,const struct xdnd_packet *packet) {
    struct xwm_dnd_in *in=&wm->dnd.incoming;
    if (in->released) return;
    const int16_t x=packet->x<0?0:packet->x>=wm->screen->width_in_pixels?
        wm->screen->width_in_pixels-1:packet->x;
    const int16_t y=packet->y<0?0:packet->y>=wm->screen->height_in_pixels?
        wm->screen->height_in_pixels-1:packet->y;
    if (packet->accepted) {
        const uint32_t configuration[]={x,y,XCB_STACK_MODE_ABOVE};
        xcb_configure_window(wm->xcb,in->proxy,XCB_CONFIG_WINDOW_X|XCB_CONFIG_WINDOW_Y|
            XCB_CONFIG_WINDOW_STACK_MODE,configuration);
        if (!in->visible) {
            xcb_map_window(wm->xcb,in->proxy);
            if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source proxy shown xid=0x%x at=%d,%d\n",
                                   in->proxy,x,y);
        }
        in->visible=1;
    } else if (in->visible) {
        xcb_unmap_window(wm->xcb,in->proxy);
        in->visible=0;in->source=0;in->positioned=0;in->accept=0;in->wants_copy=0;
    }
    in->deadline=xclip_now_ms()+60000;
    /* This motion updates the isolated X server's existing grab without
     * releasing the original Wayland pointer or injecting a new button. */
    xcb_test_fake_input(wm->xcb,XCB_MOTION_NOTIFY,0,XCB_CURRENT_TIME,wm->root,x,y,0);
}
static void xwm_dnd_in_types(struct xwm *wm,const xcb_client_message_event_t *e) {
    struct xwm_dnd *d=&wm->dnd;
    struct xwm_dnd_in *in=&d->incoming;
    uint32_t *atoms=(uint32_t *)e->data.data32+2;
    unsigned count=3;
    xcb_get_property_reply_t *reply=NULL;
    if (e->data.data32[1]&1u) {
        reply=property(wm,in->source,d->type_list,32);
        if (!reply || reply->format!=32 || reply->type!=XCB_ATOM_ATOM || reply->bytes_after) {
            free(reply);return;
        }
        atoms=xcb_get_property_value(reply);
        count=(unsigned)xcb_get_property_value_length(reply)/4;
    }
    memset(in->types,0,sizeof(in->types));in->formats=0;
    for (unsigned i=0;i<count;++i) {
        char name[CLIP_WIRE_MIME_MAX+1];
        uint32_t format=atoms[i]==wm->clip.utf8?XDND_UTF8:
            xclip_atom_name(wm->xcb,atoms[i],name,sizeof(name))?xdnd_format(name):0;
        if (format) {
            in->formats|=format;
            in->types[format==XDND_URI?0:format==XDND_UTF8?1:2]=atoms[i];
        }
    }
    free(reply);
    if (in->formats) (void)xwm_dnd_in_send(wm,XDND_IN_TYPES,in->formats,0);
}
static void xwm_dnd_in_drop(struct xwm *wm) {
    struct xwm_dnd_in *in=&wm->dnd.incoming;
    if (!in->drop_pending || !in->released || in->drop_sent) return;
    if (!in->accept || !in->wants_copy || !in->visible) { xwm_dnd_in_clear(wm,1,0);return; }
    in->drop_sent=1;
    if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source drop forwarded source=0x%x\n",in->source);
    in->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
    (void)xwm_dnd_in_send(wm,XDND_IN_DROP,0,0);
}
static void xwm_dnd_in_command(struct xwm *wm,const struct xdnd_packet *packet,int fd) {
    struct xwm_dnd_in *in=&wm->dnd.incoming;
    if (packet->generation!=in->generation || packet->window!=in->owner) {
        if (fd>=0) close(fd);
        return;
    }
    if (packet->operation==XDND_IN_CLAIM) { xwm_dnd_in_claim(wm,packet->peer);return; }
    if (!in->armed) { if (fd>=0) close(fd);return; }
    switch (packet->operation) {
    case XDND_IN_ROUTE: xwm_dnd_in_route(wm,packet);break;
    case XDND_IN_ACCEPT: {
        const int accept=packet->accepted && in->visible && in->formats;
        if (in->accept!=accept) {
            in->accept=accept;
            if (in->positioned && !in->drop_pending && !in->released) {
                xwm_dnd_in_response(wm,wm->dnd.status,in->accept && in->wants_copy);
                if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source proxy status accepted=%u\n",
                                       in->accept && in->wants_copy);
            }
        }
        break;
    }
    case XDND_IN_RELEASE:
        in->released=1;in->accept=in->accept && packet->accepted;
        in->deadline=xclip_now_ms()+XCLIP_DEADLINE_MS;
        xwm_dnd_in_drop(wm);
        break;
    case XDND_IN_FETCH: {
        unsigned queued=0;
        for (struct xclip_fetch *next=in->transfer.fetches;next;next=next->next) ++queued;
        const xcb_atom_t type=in->types[packet->formats==XDND_URI?0:packet->formats==XDND_UTF8?1:2];
        if (!type || !in->accept || queued>=16) { close(fd);return; }
        xclip_fetch_queue_target(wm->xcb,&in->transfer,type,fd);
        return;
    }
    case XDND_IN_FINISH: xwm_dnd_in_clear(wm,0,packet->accepted && in->drop_sent);break;
    default: break;
    }
    if (fd>=0) close(fd);
}
static int xwm_dnd_in_event(struct xwm *wm,xcb_generic_event_t *generic) {
    struct xwm_dnd *d=&wm->dnd;
    struct xwm_dnd_in *in=&d->incoming;
    const unsigned type=generic->response_type&127;
    if (d->xtest && type==wm->clip.xfixes_event+XCB_XFIXES_SELECTION_NOTIFY) {
        const xcb_xfixes_selection_notify_event_t *e=(const void *)generic;
        if (e->selection!=d->selection) return 0;
        xwm_dnd_in_owner(wm,e->owner);
        return 1;
    }
    if (!in->armed) return 0;
    if (type==XCB_SELECTION_NOTIFY) {
        xcb_selection_notify_event_t *e=(void *)generic;
        if (e->selection!=d->selection || e->requestor!=in->proxy) return 0;
        xclip_selection_notify(wm->xcb,&in->transfer,e);return 1;
    }
    if (type==XCB_PROPERTY_NOTIFY) {
        xcb_property_notify_event_t *e=(void *)generic;
        if (e->window!=in->proxy || e->atom!=d->incoming_property) return 0;
        xclip_property_notify(wm->xcb,&in->transfer,e);return 1;
    }
    if (type!=XCB_CLIENT_MESSAGE) return 0;
    const xcb_client_message_event_t *e=(const void *)generic;
    if (e->window!=in->proxy || e->format!=32) return 0;
    const xcb_window_t source=e->data.data32[0];
    if (!source || ((source^in->owner)&~wm->client_mask)) return 1;
    if (e->type==d->enter && in->visible && !in->drop_pending) {
        const uint32_t version=e->data.data32[1]>>24;
        if (version<3) return 1;
        in->source=source;in->version=version>5?5:version;
        xwm_dnd_in_types(wm,e);
        if (wm->trace) fprintf(stderr,"[brook-xwm] dnd X source proxy enter source=0x%x formats=0x%x\n",
                               source,in->formats);
    } else if (source==in->source && e->type==d->position) {
        const int wants_copy=e->data.data32[4]==d->copy;
        if (wm->trace && (!in->positioned || wants_copy!=in->wants_copy))
            fprintf(stderr,"[brook-xwm] dnd X source proxy position copy=%u status_accepted=%u\n",
                    wants_copy,in->accept && wants_copy);
        in->positioned=1;
        in->wants_copy=wants_copy;
        xwm_dnd_in_response(wm,d->status,in->accept && in->wants_copy);
    } else if (source==in->source && e->type==d->leave) {
        in->source=0;in->positioned=0;in->accept=0;in->wants_copy=0;
    } else if (source==in->source && e->type==d->drop) {
        in->drop_pending=1;
        if (wm->trace) fprintf(stderr,
            "[brook-xwm] dnd X source proxy drop source=0x%x released=%u accept=%u copy=%u visible=%u\n",
            source,in->released,in->accept,in->wants_copy,in->visible);
        xwm_dnd_in_drop(wm);
    }
    return 1;
}

static int xwm_dnd_command(void *context,const char *message,size_t length,int fd) {
    if (!length || (unsigned char)message[0]!=(XDND_WIRE_MAGIC&0xffu)) return 0;
    struct xwm *wm=context;struct xwm_dnd *d=&wm->dnd;
    struct xdnd_packet packet;
    const int valid=xdnd_decode(message,length,fd,&packet);
    if (valid && packet.operation>=XDND_IN_SOURCE) {
        xwm_dnd_in_command(wm,&packet,fd);return 1;
    }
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
    if (xwm_dnd_in_event(wm,generic)) return 1;
    if (!d->generation) return 0;
    if (type==XCB_CLIENT_MESSAGE) {
        const xcb_client_message_event_t *e=(const void *)generic;
        if (e->type!=d->status && e->type!=d->finished) return 0;
        if (e->format!=32 || e->window!=d->transfer.window ||
            (e->data.data32[0]!=d->target && e->data.data32[0]!=d->proxy)) return 1;
        if (e->type==d->status && !d->dropped) {
            d->accepted=(e->data.data32[1]&1u) && e->data.data32[4]==d->copy;
            if (wm->trace) fprintf(stderr,"[brook-xwm] dnd status xid=0x%x accepted=%u\n",
                                   d->target,(unsigned)d->accepted);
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
    const uint64_t now=xclip_now_ms();
    if (wm->dnd.generation) {
        if (wm->clip.fd<0 || now>wm->dnd.deadline) xwm_dnd_clear(wm,1,0);
        else xclip_service_io(wm->xcb,&wm->dnd.transfer);
    }
    if (wm->dnd.incoming.generation) {
        if (wm->clip.fd<0 || now>wm->dnd.incoming.deadline) xwm_dnd_in_clear(wm,1,0);
        else xclip_service_io(wm->xcb,&wm->dnd.incoming.transfer);
    }
}
#endif
