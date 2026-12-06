#ifndef BROOK_SURFACE_SCENE_H
#define BROOK_SURFACE_SCENE_H
#include "surface-blit.h"
/* Single-threaded Wayland adapter. Pixel contents are immutable. The optional
 * GPU storage cache can migrate only after a verified clone; scene snapshots
 * retain logical images and never retain producer resource numbers alone. */
struct brook_scene_owner { unsigned refs;int fd; };
struct brook_image {
    unsigned refs;
    uint32_t width,height,format;
    uint32_t *pixels;
    /* Every pixel has alpha 255 (XRGB SHM snapshots force it), so CPU
     * composition may copy instead of blending. */
    int opaque,shm_snapshot;
    uint64_t snapshot_id,snapshot_parent;
    struct brook_damage snapshot_damage;
    struct brook_buffer *source;
    struct brook_scene_owner *owner;
    uint64_t version;
    int uncertain;
    int pending_cpu,pending_fd;
    int producer_fence,producer_fence_required,direct_attempted;
    int offer_state;
    /* Version 2 GPU channel: the renderer reported a frame sampling this
     * offer (gpu_presented); want_pixels requests a CPU snapshot while the
     * renderer still retains it. offer_ms/offer_geometry describe the offer. */
    int gpu_presented,want_pixels;
    uint32_t offer_ms;
    struct brook_geometry offer_geometry;
    uint32_t offer_sent_ms,offer_ack_ms;
    uint32_t trace_queued_ms,trace_first_poll_ms,trace_fence_ms;
    struct BrookGpuWindowIdentity offer_identity;
    struct brook_image *pending_next;
    /* Version 3 layered offers: groups currently holding this image, the
     * tree commit the offer stood for, and, for CPU pixels, a GEM copy
     * uploaded once (gem_fd prime fd, gem_handle) and its idle fence. */
    unsigned group_refs;uint32_t group_wait_ms,queued_ms;
    /* A rootless Xwayland buffer committed before brook-xwm's map pairs its
     * surface with the X window: when the queue started waiting (int30m). */
    uint32_t pair_wait_ms;
    uint64_t offer_tree_commit;
    int gem_fd,gem_fence;uint32_t gem_handle;uint64_t gem_words;
    uint64_t pace_commit_us,pace_offer_us; /* frame pacing (waylandd.c) */
    int pace_x11;
    uint64_t buffer_trace_epoch, buffer_trace_attachment, buffer_trace_cycle;
    unsigned buffer_trace_serial, buffer_trace_surface;
    int buffer_trace_producer_ready, buffer_trace_offer_ack;
    /* Zero-copy step 2: an nv-drm (renderD130) dmabuf held, not copied. source is the
     * wl_buffer (released with the image); pixels stay NULL until nv_layer_materialize. */
    int nv_layer;
};
static void image_buffer_trace(const struct brook_image *image, enum buffer_trace_kind kind,
                               const struct BrookGpuWindowIdentity *offer)
{
    if (!g_buffer_trace.pid || image->buffer_trace_epoch != g_buffer_trace.epoch) return;
    buffer_trace_record(kind, image->buffer_trace_serial, image->buffer_trace_attachment,
                        image->buffer_trace_cycle, image->buffer_trace_surface,
                        image->source ? image->source->uses : 0, offer);
}
static void image_trace_producer_ready(struct brook_image *image)
{
    if (!g_buffer_trace.pid || image->buffer_trace_producer_ready) return;
    image_buffer_trace(image, BUFFER_PRODUCER_READY, NULL);
    image->buffer_trace_producer_ready = 1;
}
static void image_gem_free(struct brook_image *image);
static long scene_ctl(int fd,unsigned op,const void *arg,size_t size) {
    errno=0;
    long result=syscall(0xB07,(long)fd,(long)op,(long)arg,(long)size,0L,0L);
    return result==-1?-errno:result;
}
static void scene_owner_unref(struct brook_scene_owner *owner) {
    if (owner && !--owner->refs) { close(owner->fd);free(owner); }
}
/* Snapshot pixel storage. Every commit of a CPU buffer allocates a copy and the previous
 * commit's copy is freed. For a 4K window that is 33 MB, above malloc's mmap threshold, so
 * each commit mapped fresh pages (8,100 page faults and as many zeroed pages) and unmapped the
 * old ones (a TLB shootdown on every CPU). Blocks of 1 MiB or more are kept here and handed
 * back for a request of exactly the same size, so a steadily committing window reuses the
 * same resident memory. At most four blocks are held; the oldest is released first. */
#define PIXEL_POOL_MIN_BYTES ((size_t)1<<20)
enum { PIXEL_POOL_SLOTS=4 };
static struct { uint32_t *pixels;size_t bytes; } g_pixel_pool[PIXEL_POOL_SLOTS];
static unsigned g_pixel_pool_next;
static unsigned long long g_pixel_pool_hits,g_pixel_pool_misses;
static uint32_t *pixel_alloc(size_t bytes) {
    if (bytes>=PIXEL_POOL_MIN_BYTES) {
        for (unsigned i=0;i<PIXEL_POOL_SLOTS;++i) if (g_pixel_pool[i].pixels && g_pixel_pool[i].bytes==bytes) {
            uint32_t *pixels=g_pixel_pool[i].pixels;g_pixel_pool[i].pixels=NULL;g_pixel_pool[i].bytes=0;
            ++g_pixel_pool_hits;return pixels;
        }
        ++g_pixel_pool_misses;
    }
    return malloc(bytes);
}
static void pixel_free(uint32_t *pixels,size_t bytes) {
    if (!pixels) return;
    if (bytes<PIXEL_POOL_MIN_BYTES) { free(pixels);return; }
    unsigned slot=PIXEL_POOL_SLOTS;
    for (unsigned i=0;i<PIXEL_POOL_SLOTS;++i) if (!g_pixel_pool[i].pixels) { slot=i;break; }
    if (slot==PIXEL_POOL_SLOTS) {
        slot=g_pixel_pool_next;g_pixel_pool_next=(g_pixel_pool_next+1)%PIXEL_POOL_SLOTS;
        free(g_pixel_pool[slot].pixels);
    }
    g_pixel_pool[slot].pixels=pixels;g_pixel_pool[slot].bytes=bytes;
}
static void image_ref(void *value) { if (value) ++((struct brook_image *)value)->refs; }
static void image_unref(void *value) {
    struct brook_image *image=value;
    if (!image || --image->refs) return;
    if (image->owner) {
        scene_ctl(image->owner->fd,SCENE_CTL_RELEASE,(void *)(uintptr_t)image->version,0);
        scene_owner_unref(image->owner);
    }
    if (image->source) {
        if (!image->uncertain) buffer_release(image->source);
        buffer_drop(image->source);
    }
    image_gem_free(image);
    pixel_free(image->pixels,(size_t)image->width*image->height*4);free(image);
}
/* Identifiers distinguish immutable snapshots without pinning their pixels.
 * A render may skip several cached synchronized-subsurface commits. */
static uint64_t g_snapshot_id;
static struct brook_image *image_snapshot(const uint8_t *src,int w,int h,int stride,uint32_t format) {
    if (!src || w<=0 || h<=0 || w>16384 || h>16384 || stride<0 ||
        (uint64_t)stride<(uint64_t)w*4 || (format!=WL_SHM_FORMAT_ARGB8888 && format!=WL_SHM_FORMAT_XRGB8888)) return NULL;
    struct brook_image *image=calloc(1,sizeof(*image));if (!image) return NULL;
    image->pixels=pixel_alloc((size_t)w*h*4);
    if (!image->pixels) { free(image);return NULL; }
    image->refs=1;image->snapshot_id=++g_snapshot_id;image->width=w;image->height=h;image->format=format==WL_SHM_FORMAT_ARGB8888?1:2;image->opaque=image->format==2;
    for (int y=0;y<h;++y) {
        const uint32_t *row=(const uint32_t *)(src+(size_t)y*stride);
        uint32_t *out=image->pixels+(size_t)y*w;
        if (image->format==1) memcpy(out,row,(size_t)w*4);
        else for (int x=0;x<w;++x) out[x]=row[x]|0xff000000u;
    }
    return image;
}
/* Keep an identical SHM commit on the previous immutable snapshot. For a
 * changed commit copy the old snapshot from the pool and patch its damage,
 * so old views and outstanding GPU offers retain their own contents. */
static struct brook_image *image_snapshot_damage(struct brook_image *old, const uint8_t *src,
        int stride, struct brook_damage requested, struct brook_damage *changed) {
    if (!src || stride<0 || (uint64_t)stride<(uint64_t)old->width*4) return NULL;
    requested=brook_damage_clip(requested,old->width,old->height);
    const uint32_t mask=old->opaque ? 0x00ffffffu : UINT32_MAX;
    if (brook_damage_empty(requested)) { image_ref(old);return old; }
    for (int64_t y=requested.y0; y<requested.y1; ++y) {
        const uint32_t *row=(const uint32_t *)(src+(size_t)y*stride);
        const uint32_t *before=old->pixels+(size_t)y*old->width;
        if (mask==UINT32_MAX && !memcmp(row+requested.x0,before+requested.x0,
                                      (requested.x1-requested.x0)*4)) continue;
        int64_t x0=requested.x0,x1=requested.x1;
        while (x0<x1 && !((row[x0]^before[x0])&mask)) ++x0;
        while (x1>x0 && !((row[x1-1]^before[x1-1])&mask)) --x1;
        brook_damage_add(changed,(struct brook_damage){x0,y,x1,y+1});
    }
    if (brook_damage_empty(*changed)) { image_ref(old);return old; }
    if (!changed->x0 && !changed->y0 && changed->x1==old->width && changed->y1==old->height)
        return image_snapshot(src,old->width,old->height,stride,
                old->opaque?WL_SHM_FORMAT_XRGB8888:WL_SHM_FORMAT_ARGB8888);
    const size_t bytes=(size_t)old->width*old->height*4;
    struct brook_image *image=calloc(1,sizeof(*image));if (!image) return NULL;
    image->pixels=pixel_alloc(bytes);
    if (!image->pixels) { free(image);return NULL; }
    image->refs=1;image->width=old->width;image->height=old->height;
    image->format=old->format;image->opaque=old->opaque;image->shm_snapshot=1;
    image->snapshot_id=++g_snapshot_id;
    image->snapshot_parent=old->snapshot_id;
    image->snapshot_damage=*changed;
    memcpy(image->pixels,old->pixels,bytes);
    for (int64_t y=changed->y0; y<changed->y1; ++y) {
        const uint32_t *row=(const uint32_t *)(src+(size_t)y*stride);
        uint32_t *out=image->pixels+(size_t)y*image->width;
        if (!image->opaque) memcpy(out+changed->x0,row+changed->x0,(changed->x1-changed->x0)*4);
        else for (int64_t x=changed->x0; x<changed->x1; ++x) out[x]=row[x]|0xff000000u;
    }
    return image;
}

/* Each commit retains its own geometry while sharing immutable pixel storage.
 * Metadata-only commits therefore neither capture nor release a producer. */
struct brook_view {
    unsigned refs;
    struct brook_image *image;
    struct brook_geometry geometry;
    /* The client's opaque region covers the whole surface: the compositor
     * may ignore alpha (wl_surface.set_opaque_region). */
    int opaque;
};
static void view_ref(void *value) { if(value) ++((struct brook_view *)value)->refs; }
static void view_unref(void *value) {
    struct brook_view *view=value;
    if (!view || --view->refs) return;
    image_unref(view->image);free(view);
}
static unsigned long long g_opaque_views;
static int surface_opaque_covers(const struct brook_surface *s,uint32_t w,uint32_t h){
    if(!s->opaque_set || !w || !h || s->opaque_w<=0 || s->opaque_h<=0)return 0;
    const int64_t x0=s->opaque_x>0?s->opaque_x:0,y0=s->opaque_y>0?s->opaque_y:0;
    int64_t x1=(int64_t)s->opaque_x+s->opaque_w,y1=(int64_t)s->opaque_y+s->opaque_h;
    if(x1>(int64_t)w)x1=w;
    if(y1>(int64_t)h)y1=h;
    return x0==0 && y0==0 && x1==(int64_t)w && y1==(int64_t)h;
}
static int shm_damage_eligible(const struct brook_surface *s, const struct brook_view *previous,
        int width, int height, uint32_t format) {
    if ((s->role!=1 && s->role!=2) || s->is_cursor ||
        s->pending_offset_x || s->pending_offset_y || !previous) return 0;
    const struct brook_image *image=previous->image;
    if (!image->shm_snapshot || !image->pixels || width!=(int)image->width || height!=(int)image->height ||
        format!=(image->opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888)) return 0;
    struct brook_geometry next;
    if (brook_geometry_resolve(&s->geometry,width,height,&next) ||
        memcmp(&next,&previous->geometry,sizeof(next)) ||
        previous->opaque!=surface_opaque_covers(s,next.w,next.h)) return 0;
    return !next.transform && !next.sx && !next.sy &&
        next.sw==(uint32_t)width*256 && next.sh==(uint32_t)height*256;
}

static void surface_tree_apply(struct bt_node *node,void *value) {
    struct brook_surface *s=node->user;struct brook_view *view=value;
    struct brook_image *image=view?view->image:NULL;
    s->image=image?image->pixels:NULL;s->image_w=view?view->geometry.w:0;s->image_h=view?view->geometry.h:0;
    s->sub_x=node->x;s->sub_y=node->y;
    struct brook_frame_callback *frame,*next;
    wl_list_for_each_safe(frame,next,&s->waiting_frames,link) {
        if (frame->commit>node->current->commit) continue;
        wl_list_remove(&frame->link);wl_list_insert(s->committed_frames.prev,&frame->link);
    }
}
static void surface_tree_free(struct bt_node *node) {
    struct brook_surface *s=node->user;
    free(s->retained_shm_frame);
    free(s);
}
static const struct bt_ops surface_tree_ops={view_ref,view_unref,surface_tree_apply,surface_tree_free};
static void surface_tree_init(struct brook_surface *s) {
    bt_node_init(&s->tree,&surface_tree_ops,s);
    wl_list_init(&s->pending_frames);wl_list_init(&s->waiting_frames);wl_list_init(&s->committed_frames);
}
static int surface_tree_commit(struct brook_surface *s,struct brook_image *image) {
    struct brook_view *view=NULL;
    struct brook_geometry geometry;
    int error=brook_geometry_resolve(&s->geometry,image?image->width:0,image?image->height:0,&geometry);
    if (error) {
        if (s->viewport && error!=BROOK_GEOMETRY_BUFFER_SIZE) wl_resource_post_error(s->viewport,
            error==BROOK_GEOMETRY_BOUNDS?WP_VIEWPORT_ERROR_OUT_OF_BUFFER:WP_VIEWPORT_ERROR_BAD_SIZE,
            "invalid committed viewport geometry");
        else wl_resource_post_error(s->resource,WL_SURFACE_ERROR_INVALID_SIZE,"invalid buffer geometry");
        return -1;
    }
    if (image) {
        view=calloc(1,sizeof(*view));if (!view) return 0;
        view->refs=1;view->image=image;view->geometry=geometry;image_ref(image);
        /* wl_region is in surface-local logical coordinates, the same units
         * as the view's destination size (geometry.w/h, before output
         * scale). Clamped to the surface, one rectangle that contains it
         * makes the whole surface opaque (Chrome sends its initial window
         * size, larger than the surface after a resize). */
        view->opaque=surface_opaque_covers(s,geometry.w,geometry.h);
        if(view->opaque)++g_opaque_views;
    }
    struct brook_frame_callback *frame;
    uint32_t now=g_now_ms();
    wl_list_for_each(frame,&s->pending_frames,link) {
        frame->commit=s->tree.sequence+1;frame->committed_ms=now;
    }
    wl_list_insert_list(s->waiting_frames.prev,&s->pending_frames);wl_list_init(&s->pending_frames);
    int result=bt_commit(&s->tree,view);view_unref(view);return result;
}
static void surface_unmap(struct brook_surface *s) {
    glass_body_clear(s);
    s->glass_body_window_identity = 0;
    pointer_constraints_unmap(s,0);
    seat_clients_unmap_surface(s);
    if (s->role==4) xwayland_native_unmapped(s);
    if (s->wm_id && (s->xdg_toplevel || s->xdg_popup)) {
        s->xdg_initial_commit_done=0;s->xdg_acked=0;
        if (s->xdg_toplevel) toplevel_forget_parent(s);
    }
    memset(&s->size_hints,0,sizeof(s->size_hints));memset(&s->pending_size_hints,0,sizeof(s->pending_size_hints));s->size_hints_pending=0;
    s->toplevel_maximized=s->toplevel_resizing=s->toplevel_fullscreen=0;s->configure_width=s->configure_height=0;s->configure_size_pending=s->configure_size_acked=0;s->configure_size_serial=0;
    s->restore_width=s->restore_height=0;s->managed_physical_w=s->managed_physical_h=0;
    scene_owner_unref(s->scene);s->scene=NULL;s->scene_disabled=0;
    if (s->wm_id) wm_destroy_window(s->wm_id);   /* the kernel detaches its nv layer */
    nv_layer_forget(s);
    s->idle_inhibit_sent=0; /* the kernel drops the count with the window */
    s->retained_cpu_layers=0;
    s->cpu_cost.window=0; // A reused WM id starts a fresh diagnostic segment.
    s->wm_id=0;s->native_focused=0;s->vfb=NULL;s->vfb_w=s->vfb_h=s->vfb_stride=0;s->deco_sent_mode=-1;
    s->strip_due=3;s->strip_trailing=0;s->strip_style=0;strip_retry_drop(s);
}
static int surface_window(struct brook_surface *s,struct brook_view *view) {
    const int xwayland=s->role==4;
    if (!view || (xwayland && !xwayland_surface_ready(s))) {
        if (s->xdg_toplevel || s->xdg_popup || xwayland) surface_unmap(s);
        return 1;
    }
    if (!(s->xdg_toplevel || s->xdg_popup || xwayland)) return 1;
    if (!xwayland && !s->xdg_acked) return 1;
    const uint32_t scale=surface_output_scale(s);
    s->rendered_scale=scale;
    const uint32_t max_logical=physical_to_logical(16384,scale);
    if (view->geometry.w>max_logical || view->geometry.h>max_logical) return 0;
    const uint32_t width=logical_to_physical(view->geometry.w,scale);
    const uint32_t height=logical_to_physical(view->geometry.h,scale);
    struct brook_wm_create_out out={0};
    if (!s->wm_id) {
        if (s->xdg_popup && (!s->popup_parent || !s->popup_parent->wm_id)) return 0;
        int csd=s->xdg_popup || s->deco_csd || (s->xdg_toplevel && !s->deco_negotiated);
        unsigned flags=(csd?BROOK_WM_CREATE_FLAG_CSD:0)|(s->xdg_popup?BROOK_WM_CREATE_FLAG_NO_FOCUS:0);
        if (xwayland) flags=xwayland_surface_flags(s);
        if (capture_excluded(s)) flags |= BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED;
        if (wm_create_window(width,height,s->title[0]?s->title:NULL,flags,&out) || !out.wm_id) return 0;
        s->wm_id=out.wm_id;s->scene_disabled=0;
        wm_register_client(s->wm_id,s->resource);
        if (s->app_id[0]) wm_set_app_id(s->wm_id,s->app_id);
        s->deco_pending=0;s->deco_sent_mode=csd?1:0;s->deco_sent_insets=s->deco_sent_height=s->deco_sent_style=0;
        // Bind the popup's privacy ancestry before publishing any pixels.
        // Subsurface pixels publish in this root's buffer and need no WM row.
        if (s->xdg_popup && !popup_apply_position(s)) {
            wm_destroy_window(s->wm_id);
            s->cpu_cost.window=0;
            s->wm_id=0;
            return 0;
        }
        if (s->xdg_toplevel) toplevel_center_on_parent(s, width, height);
    } else if (s->vfb_w!=width || s->vfb_h!=height) {
        if (wm_resize_vfb(s->wm_id,width,height,&out) || !out.vfb_user) return 0;
    } else return 1;
    s->vfb=(uint32_t *)(uintptr_t)out.vfb_user;s->vfb_stride=out.vfb_stride;
    s->vfb_w=width;s->vfb_h=height;s->strip_due=3;
    if (s->xdg_toplevel && s->deco_csd) surface_sync_decoration(s,0);
    if (xwayland) xwayland_surface_created(s);
    toplevel_apply_fullscreen(s);
    return 1;
}
static int scene_ensure(struct brook_surface *s) {
    if (s->scene || s->scene_disabled) return 1;
    errno=0;long fd=syscall(0xB06,(long)s->wm_id,(long)SCENE_ABI_VERSION,0L,0L,0L,0L);
    long error=fd==-1?-errno:fd;
    if (error<0) {
        if (error==-ENOSYS || error==-EOPNOTSUPP) { s->scene_disabled=1;return 1; }
        return 0;
    }
    struct brook_scene_owner *owner=calloc(1,sizeof(*owner));
    if (!owner) { close((int)fd);return 0; }
    owner->refs=1;owner->fd=(int)fd;s->scene=owner;return 1;
}
static int image_gpu(struct brook_image *image,struct brook_scene_owner *owner) {
    if (image->uncertain || (image->source && buffer_quarantined(image->source))) return 0;
    if (image->owner==owner) return 1;
    long version;
    if (image->owner) {
        struct SceneCloneDesc desc={image->owner->fd,0,image->version};
        version=scene_ctl(owner->fd,SCENE_CTL_CLONE,&desc,sizeof(desc));
    } else if (image->source) {
        const struct brook_dmabuf_buffer *db=image->source->dmabuf;
        struct SceneDmabufCaptureDesc desc={g_drm_fd,db->bo_handle,image->width,image->height,
                                           db->fourcc,db->stride,db->offset,0,db->modifier};
        version=scene_ctl(owner->fd,SCENE_CTL_CAPTURE_DMABUF,&desc,sizeof(desc));
    } else {
        struct SceneUploadDesc desc={(uintptr_t)image->pixels,(uint64_t)image->width*image->height*4,image->width,image->height,image->width*4,image->format};
        version=scene_ctl(owner->fd,SCENE_CTL_UPLOAD,&desc,sizeof(desc));
    }
    if (version<=0) {
        fprintf(stderr,"[waylandd] retained image capture failed: result=%ld size=%ux%u source=%s\n",
                version,image->width,image->height,image->source?"dmabuf":"snapshot");
        if (version==-EIO) { image->uncertain=1;if (image->source) buffer_quarantine(image->source); }return 0;
    }
    if (image->owner) {
        scene_ctl(image->owner->fd,SCENE_CTL_RELEASE,(void *)(uintptr_t)image->version,0);
        scene_owner_unref(image->owner);
    }
    image->owner=owner;++owner->refs;image->version=(uint64_t)version;
    if (image->source) { buffer_release(image->source);buffer_drop(image->source);image->source=NULL; }
    return 1;
}
struct brook_draw { struct brook_view *view;int64_t x,y; };
static int gpu_window_offer_layers(struct brook_surface *root,const struct brook_draw *draws,unsigned count);
/* Every traversed node is mapped and contributes a layer. Thus the backend's
 * 64-layer bound also bounds this stack, independently of protocol tree depth. */
static int surface_layers(struct brook_surface *root,struct brook_draw *draw,unsigned *count) {
    struct frame { struct bt_node *node;size_t index;int own;int64_t x,y; } stack[65];
    unsigned depth=1;*count=0;stack[0]=(struct frame){&root->tree,0,0,0,0};
    while (depth) {
        struct frame *f=&stack[depth-1];struct bt_state *state=f->node->current;
        if (!state || !state->value) { --depth;continue; }
        if (!f->own && (f->index==state->count || !state->children[f->index].below)) {
            if (*count==64) return 0;
            draw[(*count)++]=(struct brook_draw){state->value,f->x,f->y};f->own=1;continue;
        }
        if (f->index==state->count) { --depth;continue; }
        struct bt_child *child=&state->children[f->index++];
        if (!bt_child_valid(f->node,child)) continue;
        if (depth==65) return 0;
        stack[depth++]=(struct frame){child->node,0,0,f->x+child->x,f->y+child->y};
    }
    return 1;
}
/* Reference implementations, kept for tests; composition uses surface-blit.h. */
__attribute__((unused)) static uint32_t pixel_over(uint32_t src, uint32_t dst) {
    unsigned a = src >> 24, inv = 255 - a;
    if (a == 255) return src;
    if (!a) return dst;
    uint32_t out = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        unsigned v = ((src >> shift) & 255) + (((dst >> shift) & 255) * inv + 127) / 255;
        out |= (v > 255 ? 255 : v) << shift;
    }
    return out;
}
__attribute__((unused)) static uint32_t pixel_straight(uint32_t px) {
    unsigned a = px >> 24;
    if (!a || a == 255) return a ? px : 0;
    uint32_t out = px & 0xff000000u;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned v = (((px >> shift) & 255) * 255 + a / 2) / a;
        out |= (v > 255 ? 255 : v) << shift;
    }
    return out;
}
/* 2 means the OS invalidated an earlier tagged snapshot, 1 means this
 * provider is using an older kernel/no tagged channel, 0 means retry later. */
/* A renderer capture may be copying this VFB. Give it up to this long to
 * finish before rewriting the pixels; after that the write is forced and the
 * kernel fails that capture instead of handing out a mixed frame. */
#define BROOK_SOURCE_WRITE_WAIT_US 30000u
#define BROOK_SOURCE_WRITE_POLL_US 250u
static int surface_begin_source_write(struct brook_surface *root,uint64_t *incarnation){
    if(incarnation)*incarnation=0;
#ifdef BROOK_WAYLAND_SOURCE_COMMIT_TAG
    const char *channel=getenv("BROOK_WAYLAND_GPU_SOCKET");
    const int tagged=channel && *channel;
    BrookWindowState state={0};
    /* An untagged publication needs only the capture exclusion, not the identity proof. */
    if(tagged && syscall(BROOK_SYS_WM_WINDOW_STATE,(long)root->wm_id,0L,(long)&state,(long)sizeof(state),0L,0L))return 0;
    for(unsigned waited=0;;waited+=BROOK_SOURCE_WRITE_POLL_US){
        const long force=waited>=BROOK_SOURCE_WRITE_WAIT_US?BROOK_WM_SOURCE_WRITE_FORCE:0;
        errno=0;
        if(!syscall(BROOK_SYS_WM_BEGIN_SOURCE_WRITE,(long)root->wm_id,(long)state.incarnation,
                    force|(tagged?0:BROOK_WM_SOURCE_WRITE_CURRENT),0L,0L,0L)){
            if(waited)++g_source_write_waits;
            if(force)++g_source_write_forced;
            if(!tagged)return 1;
            if(incarnation)*incarnation=state.incarnation;
            return 2;
        }
        if(errno!=EAGAIN || force)break;
        usleep(BROOK_SOURCE_WRITE_POLL_US);
    }
    if(tagged && errno!=ENOSYS)return 0;
#else
    (void)root;
#endif
    return 1;
}
static void surface_record_cpu_cost(struct brook_surface *root, enum brook_cpu_stage stage,
                                    uint32_t scale, uint64_t pixels, uint64_t started) {
    if (!pixels) return;
    const uint64_t commit=root->tree.current ? root->tree.current->commit : 0;
    brook_cpu_cost_record(&root->cpu_cost,stage,root->wm_id,root->output_index,scale,
                          commit,pixels,started,g_now_us());
}

static void surface_publish_native_rows(struct brook_surface *root, const uint32_t *source,
                                        uint32_t stride, uint32_t scale, int opaque) {
    const int measured=g_cpu_cost_enabled && !opaque;
    const uint64_t started=measured ? g_now_us() : 0;
    brook_publish_native_rows(root->vfb,root->vfb_stride,source,stride,root->vfb_w,root->vfb_h,opaque);
    if (measured) surface_record_cpu_cost(root,BROOK_CPU_STRAIGHT,scale,(uint64_t)root->vfb_w*root->vfb_h,started);
}

#ifdef BROOK_WAYLAND_VULKAN_COMPOSITOR
#include "surface-vulkan.h"
#endif
/* Per-window layer summary, kept for the status file (waylandd_status_write)
 * and, with BROOK_WAYLAND_LAYER_TRACE=1, logged once per second per window or
 * whenever the layer signature changes. Diagnostic only. */
static unsigned long long g_layer_readback_bytes,g_layer_offer_frames;
enum {LAYER_PATH_SCENE,LAYER_PATH_SINGLE,LAYER_PATH_GENERAL,LAYER_PATH_VULKAN,LAYER_PATH_PENDING,LAYER_PATH_GPU_LAYERS,LAYER_PATHS};
static unsigned long long g_layer_paths[LAYER_PATHS];
static const char *const g_layer_path_names[LAYER_PATHS]={"scene","cpu_single","cpu_general","vulkan_compose","pending","gpu_layers"};
struct layer_summary {uint32_t wm,count,vfb_w,vfb_h,scale,ms;int path;uint64_t sig;
    struct {char kind;uint32_t w,h,dw,dh,fmt;int opaque,offer;int64_t x,y;uint32_t sw,sh;} l[4];};
static struct layer_summary g_layer_windows[16];
static void surface_layer_trace(const struct brook_surface *root,const struct brook_draw *draws,unsigned count,int path){
    static int enabled=-1;
    if(enabled<0){const char *e=getenv("BROOK_WAYLAND_LAYER_TRACE");enabled=e && !strcmp(e,"1");}
    if(path>=0 && path<LAYER_PATHS)++g_layer_paths[path];
    uint64_t sig=1469598103934665603ull^(uint64_t)path;
    for(unsigned i=0;i<count;++i){const struct brook_view *v=draws[i].view;
        uint64_t parts[5]={(uint64_t)v->geometry.w<<32|v->geometry.h,(uint64_t)v->image->width<<32|v->image->height,
            (uint64_t)(uint32_t)draws[i].x<<32|(uint32_t)draws[i].y,(uint64_t)v->geometry.sw<<32|v->geometry.sh,
            (uint64_t)(v->image->source && v->image->source->dmabuf)<<1|(uint64_t)v->image->opaque};
        for(unsigned k=0;k<5;++k){sig^=parts[k];sig*=1099511628211ull;}}
    struct layer_summary *w=&g_layer_windows[root->wm_id%16];
    const uint32_t now=g_now_ms();
    const int changed=w->wm!=root->wm_id || w->sig!=sig;
    w->wm=root->wm_id;w->count=count;w->vfb_w=root->vfb_w;w->vfb_h=root->vfb_h;w->path=path;
    w->scale=(surface_output_scale(root)+60)/BROOK_WL_SCALE_ONE;
    for(unsigned i=0;i<count && i<4;++i){const struct brook_view *v=draws[i].view;const struct brook_image *im=v->image;
        w->l[i].kind=im->pending_cpu?'p':im->source && im->source->dmabuf?'d':im->pixels?'s':'n';
        w->l[i].w=im->width;w->l[i].h=im->height;w->l[i].dw=v->geometry.w;w->l[i].dh=v->geometry.h;w->l[i].fmt=im->format;
        w->l[i].opaque=im->opaque | (v->opaque<<1);w->l[i].offer=im->offer_state;w->l[i].x=draws[i].x;w->l[i].y=draws[i].y;
        w->l[i].sw=v->geometry.sw;w->l[i].sh=v->geometry.sh;}
    if(!enabled || (!changed && now-w->ms<1000))return;
    w->sig=sig;w->ms=now;
    fprintf(stderr,"[waylandd] LAYERS wm=%u vfb=%ux%u scale=%u count=%u path=%s readback_bytes=%llu\n",
        root->wm_id,root->vfb_w,root->vfb_h,w->scale,count,path>=0 && path<LAYER_PATHS?g_layer_path_names[path]:"?",g_layer_readback_bytes);
    for(unsigned i=0;i<count;++i){const struct brook_view *v=draws[i].view;const struct brook_image *im=v->image;
        const char *kind=im->pending_cpu?"dmabuf-pending":im->source && im->source->dmabuf?"dmabuf":im->pixels?"pixels":"none";
        fprintf(stderr,"[waylandd]   layer%u kind=%s buf=%ux%u fmt=%u opaque=%d at=%lld,%lld dst=%ux%u src24.8=%u,%u,%u,%u transform=%u offer=%d\n",
            i,kind,im->width,im->height,im->format,im->opaque,(long long)draws[i].x,(long long)draws[i].y,
            v->geometry.w,v->geometry.h,v->geometry.sx,v->geometry.sy,v->geometry.sw,v->geometry.sh,v->geometry.transform,im->offer_state);}
}
static unsigned long long g_shm_damage_skipped,g_shm_damage_partial;

struct brook_shm_layer {
    struct brook_geometry geometry;
    int64_t x,y;
    uint64_t snapshot;
    int opaque;
};
struct brook_shm_frame {
    const uint32_t *vfb;
    uint32_t wm,width,height,scale;
    unsigned count;
    struct brook_shm_layer layers[64];
};

static int shm_scene_admitted(const struct brook_surface *root,
                              const struct brook_draw *draws,unsigned count) {
    if (!g_shm_damage_enabled || root->role!=1 || root->scene || count<2) return 0;
    for (unsigned i=0;i<count;++i) {
        const struct brook_view *view=draws[i].view;
        const struct brook_image *image=view->image;
        const struct brook_geometry *g=&view->geometry;
        if (!image->shm_snapshot || !image->snapshot_id || !image->pixels || g->transform ||
            g->sx || g->sy || g->sw!=image->width*256 || g->sh!=image->height*256) return 0;
    }
    return 1;
}

static void shm_scene_remember(struct brook_surface *root,
        const struct brook_draw *draws,unsigned count,uint32_t scale) {
    struct brook_shm_frame *frame=root->retained_shm_frame;
    if (!frame) {
        frame=malloc(sizeof(*frame));
        if (!frame) return; /* A full redraw remains valid. */
        root->retained_shm_frame=frame;
    }
    frame->wm=root->wm_id;frame->vfb=root->vfb;frame->width=root->vfb_w;frame->height=root->vfb_h;
    frame->scale=scale;frame->count=count;
    for (unsigned i=0;i<count;++i) {
        const struct brook_view *view=draws[i].view;
        frame->layers[i]=(struct brook_shm_layer){view->geometry,draws[i].x,draws[i].y,
                                                   view->image->snapshot_id,view->opaque};
    }
}

/* Compare against the last published frame, not the last applied wl_surface
 * commit. A missing predecessor, geometry change or z-order change needs a
 * full redraw. Replaying a clip blends every layer over a cleared region. */
static int shm_scene_clip(const struct brook_surface *root,const struct brook_draw *draws,
                          unsigned count,uint32_t scale,struct brook_damage *clip) {
    const struct brook_shm_frame *frame=root->retained_shm_frame;
    if (!frame || frame->count!=count || frame->wm!=root->wm_id || frame->vfb!=root->vfb ||
        frame->width!=root->vfb_w || frame->height!=root->vfb_h || frame->scale!=scale) return 0;
    for (unsigned i=0;i<count;++i) {
        const struct brook_shm_layer *old=&frame->layers[i];
        const struct brook_view *view=draws[i].view;
        const struct brook_image *image=view->image;
        const struct brook_geometry *g=&view->geometry;
        if (old->x!=draws[i].x || old->y!=draws[i].y || old->opaque!=view->opaque ||
            memcmp(&old->geometry,g,sizeof(*g))) return 0;
        if (old->snapshot==image->snapshot_id) continue;
        if (old->snapshot!=image->snapshot_parent) return 0;

        const int64_t dx=logical_to_physical(draws[i].x,scale),dy=logical_to_physical(draws[i].y,scale);
        const uint32_t dw=logical_to_physical(draws[i].x+g->w,scale)-dx;
        const uint32_t dh=logical_to_physical(draws[i].y+g->h,scale)-dy;
        const int halo=(scale % BROOK_WL_SCALE_ONE) && (image->width>dw || image->height>dh);
        struct brook_damage change=brook_damage_scale(image->snapshot_damage,image->width,
                                                       image->height,dw,dh,halo);
        if (!brook_damage_empty(change)) {
            change.x0+=dx;change.x1+=dx;change.y0+=dy;change.y1+=dy;
            brook_damage_add(clip,brook_damage_clip(change,root->vfb_w,root->vfb_h));
        }
    }
    return 1;
}

static int surface_render_damage(struct brook_surface *root,const struct brook_damage *damage) {
    const unsigned retained=root->retained_cpu_layers;
    root->retained_cpu_layers=0;
    if ((root->xdg_toplevel || root->xdg_popup) && !root->xdg_acked) return 1;
    struct brook_view *base=root->tree.current?root->tree.current->value:NULL;
    if (root->role==4 && base && !xwayland_accept_view(root,base->geometry.w,base->geometry.h)) return 1;
    struct brook_draw draws[64];unsigned count=0;
    if (!surface_layers(root,draws,&count)) return 0;
    for(unsigned i=0;i<count;++i){
        const struct brook_image *image=draws[i].view->image;
        if(!image->pixels && image->source && buffer_quarantined(image->source))return 1;
    }
    /* Several layers: offer them to the renderer as one layered commit
     * (version 3). 2 means a DMA-BUF layer's producer fence is not known
     * yet; the Intel queue offers the commit when it is. */
    if(count>=2 && root->wm_id && root->vfb){
        const int layered=gpu_window_offer_layers(root,draws,count);
        if(layered==1){surface_layer_trace(root,draws,count,LAYER_PATH_GPU_LAYERS);return 1;}
        if(layered==2)return 1;
    }
    /* Keep the previously published frame until every current producer is
     * ready. The queue owns pending images even if their surface is removed. */
    for(unsigned i=0;i<count;++i)if(draws[i].view->image->pending_cpu){
        surface_layer_trace(root,draws,count,LAYER_PATH_PENDING);
        /* An offered GPU source can stand for the window only as its sole,
         * unchanged root layer. Anything else needs CPU pixels now, without
         * waiting for the renderer to give the source back. */
        /* That includes an image held by a presented layered commit: when
         * the window can no longer be offered as layers (a new layer shape,
         * a CPU fallback for another layer) nothing newer would replace that
         * commit, and the renderer would keep showing it while the client
         * keeps drawing (frozen content). Snapshot every such layer. */
        for(unsigned j=i;j<count;++j){struct brook_image *held=draws[j].view->image;
            if(held->pending_cpu && held->offer_state==1 && (held->group_refs || count!=1 || draws[0].view!=base ||
               memcmp(&base->geometry,&held->offer_geometry,sizeof(base->geometry))))intel_image_want_pixels(held);}
        /* Mapping never waits on CPU-readable content. A settled image
         * without pixels (pending_cpu 2: a VRAM buffer the renderer did not
         * take, or a failed completion) will never become pixels, so a
         * window still without one is created now, blank until its next
         * buffer is offered. Before int30m the surface stayed at wm 0,
         * no_window: its frame callbacks waited for a window, so the client
         * never committed the buffer that would have been offered. */
        if(!root->wm_id)for(unsigned j=0;j<count;++j)if(draws[j].view->image->pending_cpu==2)
            return surface_window(root,base);
        return 1;
    }
    const uint32_t previous_scale=root->rendered_scale;
    if (!surface_window(root,base)) return 0;
    if (!root->wm_id || !root->vfb) return 1;
    if (!scene_ensure(root)) return 0;
    /* Zero-copy step 2: one 1:1 nv dmabuf layer is handed to the kernel instead of copied;
     * anything else needs its pixels (and publishes the VFB, which detaches the layer). */
    if (!root->scene) {
        if (nv_layer_present(root,draws,count)) return 1;
        if (!nv_layer_materialize(root,draws,count)) return 0;
    }
    const uint32_t scale=surface_output_scale(root);
    /* Match the native scene-service bound in both backends, including
     * partially visible subsurfaces rather than only the root window. */
    for(unsigned i=0;i<count;++i)
        if(draws[i].view->geometry.w>physical_to_logical(16384,scale) ||
           draws[i].view->geometry.h>physical_to_logical(16384,scale)) return 0;
    const int single_shm=count==1 && draws[0].view==base && draws[0].x==0 && draws[0].y==0 &&
        base && base->image->shm_snapshot;
    const int multi_shm=shm_scene_admitted(root,draws,count);
    struct brook_damage clip={0};
    int partial=retained && multi_shm && shm_scene_clip(root,draws,count,scale,&clip);
    if (partial && brook_damage_empty(clip)) {
        root->retained_cpu_layers=count;
        shm_scene_remember(root,draws,count,scale);
        ++g_shm_damage_skipped;
        return 1;
    }
    if (partial) {
        partial=clip.x0 || clip.y0 || clip.x1!=root->vfb_w || clip.y1!=root->vfb_h;
    } else if (damage && retained==1 && single_shm && previous_scale==scale) {
        if (brook_damage_empty(*damage)) {
            // surface_tree_commit already advanced waiting frame callbacks.
            root->retained_cpu_layers=count;
            ++g_shm_damage_skipped;
            return 1;
        }
        const uint32_t width=base->image->width,height=base->image->height;
        const int halo=(scale % BROOK_WL_SCALE_ONE) && (width>root->vfb_w || height>root->vfb_h);
        clip=brook_damage_scale(*damage,width,height,root->vfb_w,root->vfb_h,halo);
        partial=clip.x0 || clip.y0 || clip.x1!=root->vfb_w || clip.y1!=root->vfb_h;
    }
    int gpuComposed=0;
    uint64_t writeIncarnation=0;
    int writeGuard=0;
    /* The native scene service does not yet expose a begin-write/commit tag
     * transaction. Keep channel-backed windows on the tagged CPU path. */
    if (root->scene && !(getenv("BROOK_WAYLAND_GPU_SOCKET") && *getenv("BROOK_WAYLAND_GPU_SOCKET"))) {
        struct SceneLayerDesc layers[64];unsigned n=0;
        for (unsigned i=0;i<count;++i) {
            struct brook_draw *d=&draws[i];struct brook_view *view=d->view;
            struct brook_image *image=view->image;const struct brook_geometry *g=&view->geometry;
            int64_t dx=logical_to_physical(d->x,scale),dy=logical_to_physical(d->y,scale);
            uint32_t dw=logical_to_physical(d->x+g->w,scale)-dx;
            uint32_t dh=logical_to_physical(d->y+g->h,scale)-dy;
            if (dx>=root->vfb_w || dy>=root->vfb_h || dx+dw<=0 || dy+dh<=0) continue;
            if (!image_gpu(image,root->scene)) {
                /* A capture with unknown completion cannot replace the
                 * last published frame or release the producer. */
                return image->uncertain || (image->source && buffer_quarantined(image->source));
            }
            layers[n++]=(struct SceneLayerDesc){image->version,g->sx,g->sy,g->sw,g->sh,(int32_t)dx,(int32_t)dy,dw,dh,255,0,0,root->vfb_w,root->vfb_h,SCENE_LAYER_FIXED8|(g->transform<<SCENE_LAYER_TRANSFORM_SHIFT)};
        }
        surface_layer_trace(root,draws,count,LAYER_PATH_SCENE);
        struct ScenePresentDesc desc={(uintptr_t)layers,n,root->vfb_w,root->vfb_h,0};
        long result=scene_ctl(root->scene->fd,SCENE_CTL_PRESENT,&desc,sizeof(desc));
        // Native resize/content generation changes can safely discard a frame.
        // Keep the captured versions; the next commit/configure can redraw.
        return result==0 || result==-116;
    }
    /* A single full-size retained image over transparent black needs no
     * intermediate scene or alpha blend. Preserve straight-alpha conversion
     * and the same source-write/commit protocol as the general path. */
    if(!partial && count==1 && draws[0].x==0 && draws[0].y==0){
        const struct brook_view *view=draws[0].view;
        const struct brook_geometry *g=&view->geometry;
        const struct brook_image *image=view->image;
        if(image->pixels && image->format==1 && !g->transform && !g->sx && !g->sy &&
           g->sw==(int64_t)image->width*256 && g->sh==(int64_t)image->height*256 &&
           logical_to_physical(g->w,scale)==image->width && logical_to_physical(g->h,scale)==image->height &&
           root->vfb_w==image->width && root->vfb_h==image->height){
            writeGuard=surface_begin_source_write(root,&writeIncarnation);if(!writeGuard)return 1;
            surface_layer_trace(root,draws,count,LAYER_PATH_SINGLE);
            surface_publish_native_rows(root,image->pixels,image->width,scale,
                                        view->opaque?BROOK_BLIT_FORCE_ALPHA:0);
            goto publish;
        }
    }
    size_t pixels=(size_t)root->vfb_w*root->vfb_h;
    if (root->composite_pixels<pixels) {
        uint32_t *next=realloc(root->composite,pixels*4);if (!next) return 0;
        root->composite=next;root->composite_pixels=pixels;
    }
#ifdef BROOK_WAYLAND_VULKAN_COMPOSITOR
    gpuComposed=surface_vulkan_compose(root,draws,count,scale);
#endif
    if (!gpuComposed) {
    // The CPU fallback can also publish XRGB and aligned native crops
    // without a staging composite. Keep Vulkan admission ahead of it.
    if (!partial && count==1 && draws[0].x==0 && draws[0].y==0) {
        const struct brook_view *view=draws[0].view;
        const struct brook_image *image=view->image;
        struct brook_geometry physical=view->geometry;
        physical.w=logical_to_physical(physical.w,scale);
        physical.h=logical_to_physical(physical.h,scale);
        const uint32_t *src=brook_native_crop(&physical,image->pixels,image->width,image->height,
                                             1,root->vfb_w,root->vfb_h);
        if (src) {
            writeGuard=surface_begin_source_write(root,&writeIncarnation);if(!writeGuard)return 1;
            surface_layer_trace(root,draws,count,LAYER_PATH_SINGLE);
            surface_publish_native_rows(root,src,image->width,scale,
                                        image->opaque?1:view->opaque?BROOK_BLIT_FORCE_ALPHA:0);
            goto publish;
        }
    }
    if (!partial) memset(root->composite,0,pixels*4);
    else if (multi_shm)
        for (int64_t y=clip.y0;y<clip.y1;++y)
            memset(root->composite+(size_t)y*root->vfb_w+clip.x0,0,(clip.x1-clip.x0)*4);
    for (unsigned i=0;i<count;++i) {
        struct brook_draw *d=&draws[i];struct brook_view *view=d->view;
            struct brook_image *image=view->image;const struct brook_geometry *g=&view->geometry;
        if (!image->pixels) return 0; // Never read back a GPU producer as a fallback.
        int64_t dx=logical_to_physical(d->x,scale),dy=logical_to_physical(d->y,scale);
        struct brook_geometry physical=*g;
        physical.w=logical_to_physical(d->x+g->w,scale)-dx;
        physical.h=logical_to_physical(d->y+g->h,scale)-dy;
        /* Fractional outputs may get an integer-scale fallback buffer.
         * Filter the shrink; exact-size buffers keep their native pixels. */
        unsigned flags=(image->opaque?BROOK_BLIT_OPAQUE:view->opaque?BROOK_BLIT_FORCE_ALPHA:0)|
            (i==0?BROOK_BLIT_DST_CLEAR:0)|
            (scale % BROOK_WL_SCALE_ONE ? BROOK_BLIT_FILTER_SHRINK : 0);
        uint64_t shrink_pixels=0;
        const int measured=g_cpu_cost_enabled && (flags & BROOK_BLIT_FILTER_SHRINK) &&
            (physical.sw > physical.w * 256 || physical.sh > physical.h * 256);
        const uint64_t started=measured ? g_now_us() : 0;
        if (!brook_blit_draw_clipped(root->composite,root->vfb_w,root->vfb_h,&physical,image->pixels,
                             image->width,image->height,dx,dy,flags,partial?&clip:NULL,
                             measured?&shrink_pixels:NULL)) return 0;
        if (shrink_pixels) surface_record_cpu_cost(root,BROOK_CPU_SHRINK,scale,shrink_pixels,started);
    }
    }
    writeGuard=surface_begin_source_write(root,&writeIncarnation);if(!writeGuard)return 1;
    surface_layer_trace(root,draws,count,gpuComposed?LAYER_PATH_VULKAN:LAYER_PATH_GENERAL);
    const uint64_t alpha_started=g_cpu_cost_enabled ? g_now_us() : 0;
    if (partial && !gpuComposed) {
        brook_straight_rows(root->vfb+(size_t)clip.y0*root->vfb_stride+clip.x0,root->vfb_stride,
            root->composite+(size_t)clip.y0*root->vfb_w+clip.x0,root->vfb_w,
            clip.x1-clip.x0,clip.y1-clip.y0);
        ++g_shm_damage_partial;
    } else brook_straight_rows(root->vfb,root->vfb_stride,root->composite,root->vfb_w,root->vfb_w,root->vfb_h);
    if (g_cpu_cost_enabled) {
        const uint64_t alpha_pixels=partial && !gpuComposed ? (uint64_t)(clip.x1-clip.x0)*(clip.y1-clip.y0) :
            (uint64_t)root->vfb_w*root->vfb_h;
        surface_record_cpu_cost(root,BROOK_CPU_STRAIGHT,scale,alpha_pixels,alpha_started);
    }
publish:;
    nv_layer_detach(root);   /* the VFB now holds the window: stop showing the old layer */
    int tagged=0;
#ifdef BROOK_WAYLAND_SOURCE_COMMIT_TAG
    /* Tag only when the composed snapshot includes the current root view.
     * This also permits later SHM and subsurface commits to supersede an
     * earlier direct source without guessing from publication generation. */
    if(writeGuard==2 && root->tree.current && root->tree.current->value && root->tree.current->commit){
        int includesRoot=0;
        for(unsigned i=0;i<count;++i)if(draws[i].view==root->tree.current->value){includesRoot=1;break;}
        if(includesRoot && !syscall(BROOK_SYS_WM_PUBLISH_SOURCE_COMMIT,(long)root->wm_id,(long)writeIncarnation,
                                    (long)(root->publish_commit+1),0L,0L,0L)){tagged=1;++root->publish_commit;}
    }
#endif
    if (tagged || !wm_signal_dirty(root->wm_id)) {
        root->retained_cpu_layers=(single_shm || multi_shm) && !gpuComposed ? count : 0;
        if (multi_shm && !gpuComposed) shm_scene_remember(root,draws,count,scale);
        else if (root->retained_shm_frame) root->retained_shm_frame->count=0;
    }
    return 1;
}
static inline int surface_render(struct brook_surface *root) { return surface_render_damage(root,NULL); }
static int surface_repaint_damage(struct brook_surface *s,const struct brook_damage *damage) {
    struct brook_surface *root=s;
    while (root->tree.parent) root=root->tree.parent->user;
    int result=surface_render_damage(root,s==root?damage:NULL);
    if (!result) wl_client_post_implementation_error(wl_resource_get_client(s->resource),"Brook retained scene failed or exceeded its bounded capacity");
    return result;
}
static int surface_repaint(struct brook_surface *s) {
    return surface_repaint_damage(s,NULL);
}
#endif
