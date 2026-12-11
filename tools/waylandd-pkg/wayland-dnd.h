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
    int dropped;
} g_dnd;

static uint64_t g_dnd_x_generation;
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
    memset(&g_dnd,0,sizeof(g_dnd));
    if (!notify_source) return;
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
               resource == g_dnd.seat || resource == g_dnd.target) {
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
    if (wl_resource_get_version(g_dnd.source->resource) >= WL_DATA_SOURCE_ACTION_SINCE_VERSION)
        wl_data_source_send_action(g_dnd.source->resource,next);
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
    wl_data_source_send_target(g_dnd.source->resource,g_dnd.mime);
}

static void dnd_offer_receive(struct wl_resource *resource,const char *mt,int fd)
{
    if (resource == g_dnd.offer_resource && mt && clip_mimes_has(&g_dnd.source->mimes,mt)) {
        wl_data_source_send_send(g_dnd.source->resource,mt,fd);
        wl_client_flush(wl_resource_get_client(g_dnd.source->resource));
    }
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

static void dnd_motion(struct wl_resource *surface,uint32_t now,wl_fixed_t x,wl_fixed_t y)
{
    if (!dnd_active()) return;
    g_dnd.last_ms = now;
    if (g_dnd.target == surface) {
        if (g_dnd.target_device) wl_data_device_send_motion(g_dnd.target_device,now,x,y);
        return;
    }
    dnd_invalidate_offer(1);
    wl_data_source_send_target(g_dnd.source->resource,NULL);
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
        wl_data_device_send_data_offer(device->resource,offer);
        for (unsigned i=0;i<g_dnd.source->mimes.count;++i)
            wl_data_offer_send_offer(offer,g_dnd.source->mimes.names[i]);
        if (version >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION)
            wl_data_offer_send_source_actions(offer,g_dnd.source->actions & DND_ACTIONS);
        wl_data_device_send_enter(device->resource,g_dnd.enter_serial,surface,x,y,offer);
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
    }
    if (x>=INT16_MIN && x<=INT16_MAX && y>=INT16_MIN && y<=INT16_MAX)
        (void)xdnd_send(g_clip.xwm_fd,XDND_MOVE,g_dnd.x_generation,xid,0,x,y,0,-1);
    g_dnd.last_ms=now;
}

static int dnd_xwm_message(const char *message,size_t length,int fd)
{
    if (!length || (unsigned char)message[0]!=(XDND_WIRE_MAGIC&0xffu)) return 0;
    struct xdnd_packet packet;
    if (xdnd_decode(message,length,fd,&packet) && g_dnd.source && g_dnd.x_generation &&
        packet.generation==g_dnd.x_generation && packet.window==g_dnd.x_target) {
        if (packet.operation==XDND_STATUS && !g_dnd.dropped) {
            g_dnd.action=packet.accepted?WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY:0;
            g_dnd.mime=packet.accepted?xdnd_mime(g_dnd.x_formats & (0u-g_dnd.x_formats)):NULL;
            wl_data_source_send_target(g_dnd.source->resource,g_dnd.mime);
            if (wl_resource_get_version(g_dnd.source->resource)>=WL_DATA_SOURCE_ACTION_SINCE_VERSION)
                wl_data_source_send_action(g_dnd.source->resource,g_dnd.action);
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
    if (wl_resource_get_version(g_dnd.source->resource) >= WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION)
        wl_data_source_send_dnd_drop_performed(g_dnd.source->resource);
}

static void dnd_pump_route(uint32_t now)
{
    if (!dnd_active()) return;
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
    if (sample.state==BROOK_WM_DRAG_RELEASED) dnd_drop(now);
}

static void dnd_sweep(uint32_t now)
{
    if (g_dnd.source && now - g_dnd.last_ms >= 60000) dnd_end(0,1);
}

#endif
