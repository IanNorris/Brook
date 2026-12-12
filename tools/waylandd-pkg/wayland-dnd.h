/* Transient wl_data_device drag, independent of clipboard ownership. */
#ifndef BROOK_WAYLANDD_DND_H
#define BROOK_WAYLANDD_DND_H
#include "xdnd-wire.h"

#define DND_ACTIONS (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE)
#define DND_WIRE_ACTIONS (DND_ACTIONS | WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

/* A drag owns references through the resource destruction hooks. The offer
 * resource itself belongs to the target and may outlive the transaction. */
static struct {
    struct clip_source_rec *source;
    struct wl_resource *origin, *origin_device, *seat, *target, *target_device, *offer_resource;
    const char *mime;
    uint32_t enter_serial, action, actions, preferred;
    uint32_t last_ms;
    uint32_t route_window,route_token;
    uint64_t route_revision,x_generation;
    uint32_t x_target,x_formats;
    uint64_t in_generation;
    uint32_t in_owner, in_hover_window, in_offer_window;
    uint64_t in_hover_incarnation, in_offer_incarnation;
    struct wl_resource *in_hover;
    wl_fixed_t in_x,in_y;
    int in_released,in_native;
    int dropped;
    uint32_t cursor_sent; /* last BROOK_WM_DRAG_CURSOR_* reported; 0 none yet */
} g_dnd;

static uint64_t g_dnd_x_generation;
static struct clip_source_rec g_dnd_in_source;
static struct {
    uint64_t generation;
    uint32_t owner,window,token;
} g_dnd_in_claim;

static int dnd_in_send(uint32_t op,uint32_t formats,int32_t x,int32_t y,int accepted,int fd)
{
    return xdnd_send(g_clip.xwm_fd,op,g_dnd.in_generation,g_dnd.in_owner,formats,x,y,accepted,fd);
}
/* The kernel draws the drag cursor: a hand, holding a sheet for files, with
 * a copy badge when the target accepts a copy and a no-drop badge when
 * nothing under the pointer accepts. Reported only on change. */
static void dnd_publish_cursor(void)
{
    if (!g_dnd.source || g_dnd.dropped || !g_dnd.route_window || !g_dnd.route_token) return;
    // An X source names its types after the drag starts: until then the
    // kernel keeps the plain grab hand rather than guess file or not.
    if (g_dnd.in_generation && !g_dnd_in_source.mimes.count) return;
    uint32_t bits=BROOK_WM_DRAG_CURSOR_KNOWN;
    if (clip_mimes_has(&g_dnd.source->mimes,"text/uri-list")) bits|=BROOK_WM_DRAG_CURSOR_FILE;
    if (g_dnd.mime && g_dnd.action==WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) bits|=BROOK_WM_DRAG_CURSOR_COPY;
    else if (g_dnd.mime && g_dnd.action==WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) bits|=BROOK_WM_DRAG_CURSOR_MOVE;
    if (bits==g_dnd.cursor_sent) return;
    g_dnd.cursor_sent=bits;
    const int ok=wm_drag_feedback(g_dnd.route_window,g_dnd.route_token,bits);
    if (g_input_trace) fprintf(stderr,"[waylandd] dnd cursor wm=%u file=%u copy=%u move=%u ok=%d\n",
        g_dnd.route_window,!!(bits&BROOK_WM_DRAG_CURSOR_FILE),!!(bits&BROOK_WM_DRAG_CURSOR_COPY),
        !!(bits&BROOK_WM_DRAG_CURSOR_MOVE),ok);
}

static void dnd_source_target(const char *mime)
{
    if (g_dnd.in_generation) {
        const int accepted=mime && g_dnd.action==WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY &&
            g_dnd.in_offer_window && g_dnd.in_offer_window==g_dnd.in_hover_window &&
            g_dnd.in_offer_incarnation==g_dnd.in_hover_incarnation;
        if (g_input_trace && g_dnd.in_offer_window)
            fprintf(stderr,"[waylandd] dnd X source offer wm=%u incarnation=%llu generation=%llu serial=%u accepted=%u\n",
                g_dnd.in_offer_window,(unsigned long long)g_dnd.in_offer_incarnation,
                (unsigned long long)g_dnd.in_generation,g_dnd.enter_serial,accepted);
        (void)dnd_in_send(XDND_IN_ACCEPT,0,0,0,accepted,-1);
    } else wl_data_source_send_target(g_dnd.source->resource,mime);
    dnd_publish_cursor();
}
static void dnd_source_action(void)
{
    if (g_dnd.in_generation) dnd_source_target(g_dnd.mime);
    else if (wl_resource_get_version(g_dnd.source->resource)>=WL_DATA_SOURCE_ACTION_SINCE_VERSION)
        wl_data_source_send_action(g_dnd.source->resource,g_dnd.action);
}
static void dnd_source_send(const char *mime,int fd)
{
    if (g_dnd.in_generation) {
        uint32_t format=xdnd_format(mime);
        if (g_dnd.mime && g_dnd.action && format)
            (void)dnd_in_send(XDND_IN_FETCH,format,0,0,0,fd);
    } else {
        wl_data_source_send_send(g_dnd.source->resource,mime,fd);
        wl_client_flush(wl_resource_get_client(g_dnd.source->resource));
    }
}
static void dnd_in_release_button(uint32_t now)
{
    struct brook_seat_client *seat=g_dnd.seat?seat_for_resource(g_dnd.seat):NULL;
    if (seat && seat->pointer && (seat->buttons&1u)) {
        seat->buttons&=~1u;
        wl_pointer_send_button(seat->pointer,next_serial(),now,0x110,WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(seat->pointer)>=WL_POINTER_FRAME_SINCE_VERSION)
            wl_pointer_send_frame(seat->pointer);
        pointer_enter_if_needed(seat,NULL,0,0);
    }
}
static void dnd_invalidate_offer(int leave)
{
    if (g_dnd.x_generation) {
        (void)xdnd_send(g_clip.xwm_fd,XDND_LEAVE,g_dnd.x_generation,g_dnd.x_target,0,0,0,0,-1);
        g_dnd.x_generation=0;g_dnd.x_target=g_dnd.x_formats=0;
    }
    if (leave && g_dnd.target_device) wl_data_device_send_leave(g_dnd.target_device);
    g_dnd.target = g_dnd.target_device = g_dnd.offer_resource = NULL;
    g_dnd.mime = NULL;
    g_dnd.action = g_dnd.actions = g_dnd.preferred = g_dnd.enter_serial = 0;
    if (g_dnd.in_generation && !g_dnd.dropped) {
        if (g_input_trace && g_dnd.in_offer_window)
            fprintf(stderr,"[waylandd] dnd X source offer invalidated wm=%u incarnation=%llu generation=%llu\n",
                g_dnd.in_offer_window,(unsigned long long)g_dnd.in_offer_incarnation,
                (unsigned long long)g_dnd.in_generation);
        (void)dnd_in_send(XDND_IN_ACCEPT,0,0,0,0,-1);
    }
    g_dnd.in_offer_window=0;
    g_dnd.in_offer_incarnation=0;
}

static void dnd_release_route(void)
{
    if (g_dnd.route_window && g_dnd.route_token)
        (void)wm_drag_route(g_dnd.route_window,BROOK_WM_DRAG_END,g_dnd.route_token,NULL);
    g_dnd.route_window=g_dnd.route_token=0;
}

static void dnd_end(int successful, int notify_source)
{
    if (!g_dnd.source) return;
    struct wl_resource *source = g_dnd.source->resource;
    dnd_release_route();
    dnd_invalidate_offer(!g_dnd.dropped);
    if (g_dnd.in_generation) {
        dnd_in_release_button(g_now_ms());
        (void)dnd_in_send(XDND_IN_FINISH,0,0,0,successful && g_dnd.dropped,-1);
        clip_mimes_clear(&g_dnd_in_source.mimes);
    }
    memset(&g_dnd,0,sizeof(g_dnd));
    if (!notify_source || !source) return;
    if (!successful) wl_data_source_send_cancelled(source);
    else if (wl_resource_get_version(source) >= WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION)
        wl_data_source_send_dnd_finished(source);
}

static void dnd_resource_gone(struct wl_resource *resource)
{
    if (!g_dnd.source) return;
    if (resource == g_dnd.source->resource) {
        dnd_end(0,0);
    } else if (resource == g_dnd.target_device) {
        g_dnd.target_device = NULL;
        dnd_end(0,1);
    } else if (resource == g_dnd.origin || resource == g_dnd.origin_device ||
               resource == g_dnd.seat || resource == g_dnd.target || resource == g_dnd.in_hover) {
        if (resource==g_dnd.seat) g_dnd.seat=NULL;
        dnd_end(0,1);
    } else if (resource == g_dnd.offer_resource) {
        const int legacy = g_dnd.dropped && g_dnd.target_device &&
                           wl_resource_get_version(g_dnd.target_device) < WL_DATA_OFFER_FINISH_SINCE_VERSION;
        if (g_dnd.dropped) dnd_end(legacy,1);
        else dnd_invalidate_offer(1);
    }
}

static void dnd_update_action(void)
{
    const uint32_t supported = g_dnd.actions & g_dnd.source->actions & DND_ACTIONS;
    const uint32_t next = supported & g_dnd.preferred ? g_dnd.preferred : supported & (0u - supported);
    if (next == g_dnd.action) return;
    g_dnd.action = next;
    if (wl_resource_get_version(g_dnd.offer_resource) >= WL_DATA_OFFER_ACTION_SINCE_VERSION)
        wl_data_offer_send_action(g_dnd.offer_resource,next);
    dnd_source_action();
    dnd_publish_cursor();
}

static void dnd_offer_accept(struct wl_resource *resource,uint32_t serial,const char *mt)
{
    if (resource != g_dnd.offer_resource || serial != g_dnd.enter_serial || g_dnd.dropped) return;
    g_dnd.mime = NULL;
    for (unsigned i=0; mt && i<g_dnd.source->mimes.count; ++i)
        if (!strcmp(mt,g_dnd.source->mimes.names[i])) {
            g_dnd.mime = g_dnd.source->mimes.names[i];
            break;
        }
    dnd_source_target(g_dnd.mime);
}

static void dnd_offer_receive(struct wl_resource *resource,const char *mt,int fd)
{
    if (resource == g_dnd.offer_resource && mt && clip_mimes_has(&g_dnd.source->mimes,mt))
        dnd_source_send(mt,fd);
    close(fd);
}

static void dnd_offer_actions(struct wl_resource *resource,uint32_t actions,uint32_t preferred)
{
    if (resource != g_dnd.offer_resource || g_dnd.dropped) return;
    if (actions & ~DND_WIRE_ACTIONS) {
        wl_resource_post_error(resource,WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,"invalid drag action mask");
        return;
    }
    if (preferred && (!(actions & preferred) || (preferred & (preferred-1)))) {
        wl_resource_post_error(resource,WL_DATA_OFFER_ERROR_INVALID_ACTION,"invalid preferred drag action");
        return;
    }
    g_dnd.actions = actions;
    g_dnd.preferred = preferred;
    dnd_update_action();
}

static void dnd_offer_finish(struct wl_resource *resource)
{
    if (resource != g_dnd.offer_resource || !g_dnd.dropped || !g_dnd.mime || !g_dnd.action) {
        wl_resource_post_error(resource,WL_DATA_OFFER_ERROR_INVALID_FINISH,"no accepted drop to finish");
        return;
    }
    dnd_end(1,1);
}

static int dnd_active(void) { return g_dnd.source && !g_dnd.dropped; }
static int dnd_pointer_owned(void) { return dnd_active() && !g_dnd.in_released; }

static void dnd_motion(struct wl_resource *surface,uint32_t now,wl_fixed_t x,wl_fixed_t y)
{
    if (!dnd_active()) return;
    g_dnd.last_ms = now;
    if (g_dnd.target==surface && (!surface || !g_dnd.in_generation ||
        (g_dnd.in_offer_window==g_dnd.in_hover_window &&
         g_dnd.in_offer_incarnation==g_dnd.in_hover_incarnation))) {
        if (g_dnd.target_device) wl_data_device_send_motion(g_dnd.target_device,now,x,y);
        return;
    }
    dnd_invalidate_offer(1);
    dnd_source_target(NULL);
    if (!surface) return;
    struct wl_client *client = wl_resource_get_client(surface);
    struct clip_device *device;
    wl_list_for_each(device,&g_clip.devices,link) {
        if (!device->seat || wl_resource_get_client(device->resource) != client) continue;
        struct clip_offer *state = calloc(1,sizeof(*state));
        const int version = wl_resource_get_version(device->resource);
        struct wl_resource *offer = state ? wl_resource_create(client,&wl_data_offer_interface,version,0) : NULL;
        if (!offer) { free(state);wl_client_post_no_memory(client);return; }
        state->drag = 1;
        wl_resource_set_implementation(offer,&data_offer_impl,state,clip_offer_free);
        g_dnd.target = surface;
        g_dnd.target_device = device->resource;
        g_dnd.offer_resource = offer;
        g_dnd.enter_serial = next_serial();
        g_dnd.in_offer_window=g_dnd.in_hover_window;
        g_dnd.in_offer_incarnation=g_dnd.in_hover_incarnation;
        wl_data_device_send_data_offer(device->resource,offer);
        for (unsigned i=0;i<g_dnd.source->mimes.count;++i)
            wl_data_offer_send_offer(offer,g_dnd.source->mimes.names[i]);
        if (version >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION)
            wl_data_offer_send_source_actions(offer,g_dnd.source->actions & DND_ACTIONS);
        wl_data_device_send_enter(device->resource,g_dnd.enter_serial,surface,x,y,offer);
        // Destinations such as GTK select their widget and accept on motion,
        // even when the pointer stops at the first position in the surface.
        wl_data_device_send_motion(device->resource,now,x,y);
        if (version < WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
            g_dnd.actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
            dnd_update_action();
        }
        return;
    }
}

static void dnd_xmotion(struct brook_surface *target,uint32_t now,int32_t x,int32_t y)
{
    if (!dnd_active() || !xwayland_surface_ready(target)) return;
    const uint32_t xid=target->xwindow->state.window;
    if (g_dnd.x_target!=xid || g_dnd.target!=target->resource) {
        dnd_invalidate_offer(1);
        wl_data_source_send_target(g_dnd.source->resource,NULL);
        const uint32_t copy=WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        if (!(g_dnd.source->actions&copy) || g_dnd_x_generation==UINT64_MAX) return;
        for (unsigned i=0;i<g_dnd.source->mimes.count;++i)
            g_dnd.x_formats|=xdnd_format(g_dnd.source->mimes.names[i]);
        if (!g_dnd.x_formats) return;
        const uint64_t generation=++g_dnd_x_generation;
        if (!xdnd_send(g_clip.xwm_fd,XDND_ENTER,generation,xid,g_dnd.x_formats,0,0,0,-1)) return;
        g_dnd.x_target=xid;g_dnd.x_generation=generation;g_dnd.target=target->resource;
        if (g_input_trace) fprintf(stderr,"[waylandd] dnd X target enter xid=0x%x\n",xid);
    }
    if (x>=INT16_MIN && x<=INT16_MAX && y>=INT16_MIN && y<=INT16_MAX)
        (void)xdnd_send(g_clip.xwm_fd,XDND_MOVE,g_dnd.x_generation,xid,0,x,y,0,-1);
    g_dnd.last_ms=now;
}

static struct brook_seat_client *dnd_in_origin(uint32_t window,uint32_t token)
{
    for (struct brook_seat_client *seat=g_seat_clients;seat;seat=seat->next)
        if (seat->client==g_xwayland_client && seat->seat && seat->pointer &&
            seat->drag_press_window && seat->drag_press_token && seat->drag_press_surface &&
            (!window || (seat->drag_press_window==window && seat->drag_press_token==token)) &&
            (seat->buttons&1u)) return seat;
    return NULL;
}
static void dnd_in_motion(struct brook_surface *target,const BrookWindowState *geometry,
                          const BrookWmDragSample *sample,uint32_t now)
{
    const int over_x=target && xwayland_surface_ready(target);
    int32_t x=target?geometry->client_x+sample->local_x:0;
    int32_t y=target?geometry->client_y+sample->local_y:0;
    if (over_x) xw_to_x(target->xwindow,x,y,&x,&y);
    if (x < INT16_MIN || x > INT16_MAX) x=0;
    if (y < INT16_MIN || y > INT16_MAX) y=0;
    if (!dnd_in_send(XDND_IN_ROUTE,0,x,y,!over_x,-1)) { dnd_end(0,1);return; }

    struct brook_surface *native=NULL;
    if (target && !over_x)
        native=pointer_target(target,NULL,sample->local_x,sample->local_y,&g_dnd.in_x,&g_dnd.in_y);
    g_dnd.in_native=native!=NULL;
    g_dnd.in_hover=native?native->resource:NULL;
    g_dnd.in_hover_window=native?sample->target:0;
    g_dnd.in_hover_incarnation=native?sample->target_incarnation:0;
    if (g_dnd_in_source.mimes.count)
        dnd_motion(g_dnd.in_hover,now,g_dnd.in_x,g_dnd.in_y);
    else g_dnd.last_ms=now;
    dnd_publish_cursor();
    if (sample->state!=BROOK_WM_DRAG_RELEASED) return;
    g_dnd.in_released=1;
    const int accepted=g_dnd.in_native && g_dnd.target==g_dnd.in_hover &&
        g_dnd.in_offer_window==sample->target && g_dnd.in_offer_incarnation==sample->target_incarnation &&
        g_dnd.mime && g_dnd.action==WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
    if (g_input_trace)
        fprintf(stderr,"[waylandd] dnd X source release target_wm=%u incarnation=%llu generation=%llu accepted=%u\n",
                sample->target,(unsigned long long)sample->target_incarnation,
                (unsigned long long)g_dnd.in_generation,accepted);
    (void)dnd_in_send(XDND_IN_RELEASE,0,0,0,accepted,-1);
    dnd_release_route();
    dnd_in_release_button(now);
    if (!accepted) dnd_end(0,1);
}
static void dnd_drop(uint32_t now);
static void dnd_in_message(const struct xdnd_packet *packet)
{
    if (packet->operation==XDND_IN_SOURCE) {
        if (!packet->accepted) {
            if (packet->generation==g_dnd.in_generation && packet->window==g_dnd.in_owner)
                dnd_end(0,1);
            if (packet->generation==g_dnd_in_claim.generation) g_dnd_in_claim.generation=0;
            return;
        }
        if (g_dnd.source) return;
        struct brook_seat_client *seat=dnd_in_origin(0,0);
        struct brook_surface *root=seat?find_surface_by_wm_id(seat->drag_press_window):NULL;
        if (!root || !xwayland_surface_ready(root)) {
            if (g_input_trace) fprintf(stderr,"[waylandd] dnd X source refused owner=0x%x no X press origin\n",
                                       packet->window);
            return;
        }
        if (xdnd_claim(g_clip.xwm_fd,packet->generation,packet->window,root->xwindow->state.window)) {
            g_dnd_in_claim.generation=packet->generation;g_dnd_in_claim.owner=packet->window;
            g_dnd_in_claim.window=seat->drag_press_window;g_dnd_in_claim.token=seat->drag_press_token;
        }
        return;
    }
    if (packet->operation==XDND_IN_READY && packet->generation==g_dnd_in_claim.generation &&
        packet->window==g_dnd_in_claim.owner) {
        struct brook_seat_client *seat=dnd_in_origin(g_dnd_in_claim.window,g_dnd_in_claim.token);
        g_dnd_in_claim.generation=0;
        if (!packet->accepted) return;
        if (g_dnd.source || !seat || !wm_drag_route(seat->drag_press_window,BROOK_WM_DRAG_BEGIN,
                                                    seat->drag_press_token,NULL)) {
            if (g_input_trace) fprintf(stderr,"[waylandd] dnd X source refused owner=0x%x route BEGIN\n",
                                       packet->window);
            (void)xdnd_send(g_clip.xwm_fd,XDND_IN_FINISH,packet->generation,packet->window,0,0,0,0,-1);
            return;
        }
        g_dnd.source=&g_dnd_in_source;
        g_dnd_in_source.actions=WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
        g_dnd.origin=seat->drag_press_surface;g_dnd.seat=seat->seat;
        g_dnd.route_window=seat->drag_press_window;g_dnd.route_token=seat->drag_press_token;
        g_dnd.in_generation=packet->generation;g_dnd.in_owner=packet->window;
        if (g_input_trace) fprintf(stderr,"[waylandd] dnd X source accepted wm=%u owner=0x%x generation=%llu\n",
                                   g_dnd.route_window,packet->window,(unsigned long long)packet->generation);
        g_dnd.last_ms=g_now_ms();
        seat->drag_press_serial=0;seat->drag_press_token=0;seat->drag_press_surface=NULL;
        dnd_pump_route(g_dnd.last_ms);
        return;
    }
    if (!g_dnd.in_generation || packet->generation!=g_dnd.in_generation || packet->window!=g_dnd.in_owner)
        return;
    if (packet->operation==XDND_IN_TYPES && !g_dnd.in_released) {
        dnd_invalidate_offer(1);
        clip_mimes_clear(&g_dnd_in_source.mimes);
        for (uint32_t bit=1;bit<=XDND_PLAIN;bit<<=1)
            if (packet->formats&bit) clip_mimes_add(&g_dnd_in_source.mimes,xdnd_mime(bit));
        dnd_motion(g_dnd.in_hover,g_now_ms(),g_dnd.in_x,g_dnd.in_y);
        dnd_publish_cursor();
    } else if (packet->operation==XDND_IN_DROP && g_dnd.in_released)
        dnd_drop(g_now_ms());
}

static int dnd_xwm_message(const char *message,size_t length,int fd)
{
    if (!length || (unsigned char)message[0]!=(XDND_WIRE_MAGIC&0xffu)) return 0;
    struct xdnd_packet packet;
    const int valid=xdnd_decode(message,length,fd,&packet);
    if (valid && packet.operation>=XDND_IN_SOURCE) dnd_in_message(&packet);
    else if (valid && g_dnd.source && g_dnd.x_generation &&
             packet.generation==g_dnd.x_generation && packet.window==g_dnd.x_target) {
        if (packet.operation==XDND_STATUS && !g_dnd.dropped) {
            if (g_input_trace) fprintf(stderr,"[waylandd] dnd X target status xid=0x%x accepted=%u\n",
                                       g_dnd.x_target,packet.accepted);
            g_dnd.action=packet.accepted?WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY:0;
            g_dnd.mime=packet.accepted?xdnd_mime(g_dnd.x_formats & (0u-g_dnd.x_formats)):NULL;
            wl_data_source_send_target(g_dnd.source->resource,g_dnd.mime);
            if (wl_resource_get_version(g_dnd.source->resource)>=WL_DATA_SOURCE_ACTION_SINCE_VERSION)
                wl_data_source_send_action(g_dnd.source->resource,g_dnd.action);
            dnd_publish_cursor();
        } else if (packet.operation==XDND_FINISH) {
            if (g_dnd.dropped) dnd_end(packet.accepted,1);
            else dnd_invalidate_offer(0);
        } else if (packet.operation==XDND_REQUEST && g_dnd.action && (g_dnd.x_formats&packet.formats)) {
            wl_data_source_send_send(g_dnd.source->resource,xdnd_mime(packet.formats),fd);
            wl_client_flush(wl_resource_get_client(g_dnd.source->resource));
        }
    }
    if (fd>=0) close(fd);
    return 1;
}

static void dnd_drop(uint32_t now)
{
    if (!dnd_active()) return;
    if ((!g_dnd.target_device && !g_dnd.x_generation) || !g_dnd.mime || !g_dnd.action) {
        dnd_end(0,1);return;
    }
    if (g_dnd.x_generation && !xdnd_send(g_clip.xwm_fd,XDND_DROP,g_dnd.x_generation,
        g_dnd.x_target,0,0,0,0,-1)) { dnd_end(0,1);return; }
    g_dnd.dropped = 1;
    dnd_release_route();
    g_dnd.last_ms = now;
    if (g_dnd.target_device) wl_data_device_send_drop(g_dnd.target_device);
    if (!g_dnd.in_generation &&
        wl_resource_get_version(g_dnd.source->resource) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION)
        wl_data_source_send_dnd_drop_performed(g_dnd.source->resource);
}

static void dnd_pump_route(uint32_t now)
{
    if (!dnd_active() || g_dnd.in_released) return;
    BrookWmDragSample sample={0};
    if (!wm_drag_route(g_dnd.route_window,BROOK_WM_DRAG_SAMPLE,g_dnd.route_token,&sample) ||
        (sample.state!=BROOK_WM_DRAG_HELD && sample.state!=BROOK_WM_DRAG_RELEASED)) {
        dnd_end(0,1);
        return;
    }
    if (g_dnd.route_revision!=sample.revision || sample.state==BROOK_WM_DRAG_RELEASED) {
        struct brook_surface *target=sample.target?find_surface_by_wm_id(sample.target):NULL;
        BrookWindowState geometry={0};
        wl_fixed_t x=0,y=0;
        if (!target || !target->resource || !wm_read_geometry(sample.target,&geometry) ||
            geometry.incarnation!=sample.target_incarnation)
            target=NULL;
        if (g_dnd.in_generation) {
            g_dnd.route_revision=sample.revision;
            dnd_in_motion(target,&geometry,&sample,now);
            return;
        }
        if (target && xwayland_surface_ready(target)) {
            int32_t x_root,y_root;
            xw_to_x(target->xwindow,geometry.client_x+sample.local_x,geometry.client_y+sample.local_y,
                    &x_root,&y_root);
            dnd_xmotion(target,now,x_root,y_root);
        } else {
            if (g_dnd.x_generation) dnd_invalidate_offer(0);
            if (target) target=pointer_target(target,NULL,sample.local_x,sample.local_y,&x,&y);
            // A new target on the terminal sample cannot inherit the
            // previous surface's accepted MIME or action.
            dnd_motion(target?target->resource:NULL,now,x,y);
        }
        g_dnd.route_revision=sample.revision;
    }
    dnd_publish_cursor();
    if (sample.state==BROOK_WM_DRAG_RELEASED) {
        if (g_input_trace) fprintf(stderr,"[waylandd] dnd release target_wm=%u accepted=%u\n",
                                   sample.target,!!(g_dnd.mime && g_dnd.action));
        dnd_drop(now);
    }
}

static void dnd_sweep(uint32_t now)
{
    if (g_dnd.source && now - g_dnd.last_ms >= 60000) dnd_end(0,1);
}

#endif
