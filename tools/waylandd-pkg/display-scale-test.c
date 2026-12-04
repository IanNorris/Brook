/* Production logical/physical boundaries, pixels and protocol events at 2x. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
static long test_syscall(long,...);
#define syscall test_syscall
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef syscall
static unsigned long long cursor_owner;
static uint32_t framebuffer[48],cursor_pixels[BROOK_CURSOR_PHYSICAL_MAX*BROOK_CURSOR_PHYSICAL_MAX],cursor_width,cursor_height;
static int32_t hotspot_x,hotspot_y;
static uint32_t native_width,native_height,presents,dirty_calls;
static uint32_t expected_width=8,expected_height=6;
static long applied_percent=100, preferred_cursor_size=24;
static struct brook_output_desc test_outputs[2];
static unsigned test_output_count;

static long test_syscall(long number,...) {
    if(number==BROOK_SYS_WM_SIGNAL_DIRTY) { ++dirty_calls;return 0; }
    if(number==0xB06){errno=EOPNOTSUPP;return -1;}
    va_list ap;va_start(ap,number);
    if(number==BROOK_SYS_INPUT_PREFERENCES){va_end(ap);return preferred_cursor_size;}
    if(number==BROOK_SYS_WM_GET_OUTPUTS){
        struct brook_outputs_header *h=(void *)va_arg(ap,long);struct brook_output_desc *o=(void *)va_arg(ap,long);
        va_end(ap);
        /* The layout generation stays put across a desktop scale change. */
        *h=(struct brook_outputs_header){test_output_count,0,7};
        memcpy(o,test_outputs,sizeof(test_outputs[0])*test_output_count);
        return test_output_count;
    }
    if(number==0xB04){long op=va_arg(ap,long);va_end(ap);return op==0?200:applied_percent;}
    if (number==BROOK_SYS_WM_CREATE_WINDOW || number==BROOK_SYS_WM_RESIZE_VFB) {
        if (number==BROOK_SYS_WM_RESIZE_VFB) (void)va_arg(ap,long);
        native_width=va_arg(ap,long);native_height=va_arg(ap,long);
        if (number==BROOK_SYS_WM_CREATE_WINDOW) (void)va_arg(ap,long);
        struct brook_wm_create_out *out=(void *)va_arg(ap,long);
        assert(native_width==expected_width && native_height==expected_height);
        *out=(struct brook_wm_create_out){1,native_width,(uintptr_t)framebuffer};
    } else if (number==BROOK_SYS_WM_SET_CURSOR_IMAGE) {
        const uint32_t *px=(void *)va_arg(ap,long);
        cursor_width=va_arg(ap,long);cursor_height=va_arg(ap,long);
        hotspot_x=va_arg(ap,long);hotspot_y=va_arg(ap,long);cursor_owner=(unsigned long long)va_arg(ap,long);
        assert(cursor_width*cursor_height<=BROOK_CURSOR_PHYSICAL_MAX*BROOK_CURSOR_PHYSICAL_MAX);
        if(px)memcpy(cursor_pixels,px,cursor_width*cursor_height*4);
    } else if (number==0xB07) {
        (void)va_arg(ap,long);long op=va_arg(ap,long);const void *arg=(void *)va_arg(ap,long);
        if (op==SCENE_CTL_PRESENT) {
            const struct ScenePresentDesc *p=arg;
            assert(p->width==8 && p->height==6 && p->count==2);
            const struct SceneLayerDesc *l=(void *)(uintptr_t)p->layers;
            assert(l[0].w==8 && l[0].h==6 && l[0].sw==8*256 && l[0].sh==6*256);
            assert(l[1].x==2 && l[1].y==2 && l[1].w==4 && l[1].h==4);
            ++presents;
        } else assert(op==SCENE_CTL_RELEASE);
    }
    va_end(ap);return 0;
}
static struct brook_surface *make_surface(struct wl_client *client) {
    struct brook_surface *s=calloc(1,sizeof(*s));assert(s);surface_tree_init(s);
    s->resource=wl_resource_create(client,&wl_surface_interface,4,0);assert(s->resource);
    wl_resource_set_implementation(s->resource,&surface_impl,s,surface_destroy_userdata);
    s->next=g_surfaces;g_surfaces=s;return s;
}
static void commit_pixels(struct brook_surface *s,uint32_t *pixels,int w,int h) {
    struct brook_image *image=image_snapshot((void *)pixels,w,h,w*4,WL_SHM_FORMAT_ARGB8888);assert(image);
    assert(surface_tree_commit(s,image)==1);image_unref(image);
}
static void test_fractional_shm_damage(void) {
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    struct wl_display *display=wl_display_create();
    struct wl_client *client=wl_client_create(display,pair[0]);
    struct brook_surface *s=make_surface(client);
    s->role=1;s->xdg_acked=1;s->scene_disabled=1;
    s->xdg_toplevel=wl_resource_create(client,&xdg_toplevel_interface,1,0);
    s->geometry.scale=2;
    applied_percent=150;output_scale_sample(0);
    expected_width=6;expected_height=6;
    uint32_t input[64];
    for (unsigned i=0;i<64;++i) input[i]=0xc0302000+i;
    struct brook_image *before=image_snapshot((const void *)input,8,8,32,WL_SHM_FORMAT_ARGB8888);
    assert(before);before->shm_snapshot=1;
    assert(surface_tree_commit(s,before)==1 && surface_render(s) && s->retained_cpu_layers);
    const unsigned writes=dirty_calls;
    struct brook_damage changed={0};
    const struct brook_damage all={0,0,8,8};
    struct brook_image *same=image_snapshot_damage(before,(const void *)input,32,all,&changed);
    assert(same==before && brook_damage_empty(changed));
    surface_frame(client,s->resource,0);
    assert(surface_tree_commit(s,same)==1 && surface_repaint_damage(s,&changed));
    assert(dirty_calls==writes && wl_list_length(&s->committed_frames)==1);
    image_unref(same);

    // The filtered output of a clipped write must equal a full redraw,
    // including the pixels whose bilinear taps cross a damage boundary.
    input[19]=0x60201000;
    surface_damage_buffer(client,s->resource,3,2,1,1);
    struct brook_view *previous=s->tree.current->value;
    assert(shm_damage_eligible(s,previous,8,8,WL_SHM_FORMAT_ARGB8888));
    struct brook_image *next=image_snapshot_damage(before,(const void *)input,32,s->pending_buffer_damage,&changed);
    assert(next && next!=before && next->pixels[19]==input[19] && before->pixels[19]!=input[19]);
    assert(changed.x0==3 && changed.x1==4 && changed.y0==2 && changed.y1==3);
    assert(surface_tree_commit(s,next)==1 && surface_repaint_damage(s,&changed));
    assert(dirty_calls==writes+1 && g_shm_damage_partial);
    uint32_t partial[36];memcpy(partial,framebuffer,sizeof(partial));
    assert(surface_render(s) && !memcmp(partial,framebuffer,sizeof(partial)));
    s->geometry.transform=WL_OUTPUT_TRANSFORM_90;
    assert(!shm_damage_eligible(s,s->tree.current->value,8,8,WL_SHM_FORMAT_ARGB8888));
    s->geometry.transform=WL_OUTPUT_TRANSFORM_NORMAL;
    struct brook_surface *child=make_surface(client);
    struct wl_resource *sub=wl_resource_create(client,&wl_subcompositor_interface,1,0);
    subcomp_get_subsurface(client,sub,0,child->resource,s->resource);
    subsurface_set_position(client,child->subsurface_resource,1,1);
    child->geometry.scale=2;
    uint32_t overlay[16];
    for (unsigned i=0;i<16;++i) overlay[i]=0xc0805522;
    struct brook_image *layer=image_snapshot((const void *)overlay,4,4,16,WL_SHM_FORMAT_ARGB8888);
    assert(layer);layer->shm_snapshot=1;
    g_shm_damage_enabled=1;
    assert(surface_tree_commit(child,layer)==1 && surface_tree_commit(s,next)==1 && surface_render(s));
    const unsigned scene_writes=dirty_calls;
    surface_frame(client,child->resource,0);
    assert(surface_tree_commit(child,layer)==1 && surface_tree_commit(s,next)==1 && surface_render(s));
    assert(dirty_calls==scene_writes && wl_list_length(&child->committed_frames)==1);

    overlay[5]=0x40201508;
    struct brook_damage child_changed={0};
    struct brook_damage child_request={1,1,2,2};
    assert(shm_damage_eligible(child,child->tree.current->value,4,4,WL_SHM_FORMAT_ARGB8888));
    struct brook_image *child_next=image_snapshot_damage(layer,(const void *)overlay,16,child_request,&child_changed);
    assert(child_next && child_next!=layer);
    const unsigned long long scene_partials=g_shm_damage_partial;
    assert(surface_tree_commit(child,child_next)==1 && surface_tree_commit(s,next)==1 && surface_render(s));
    assert(dirty_calls==scene_writes+1 && g_shm_damage_partial==scene_partials+1);
    memcpy(partial,framebuffer,sizeof(partial));
    /* A full redraw must match clipped recomposition, including alpha and
     * both taps of the fractional-scale filter with the child offset. */
    g_shm_damage_enabled=0;
    assert(surface_render(s) && !memcmp(partial,framebuffer,sizeof(partial)));
    g_shm_damage_enabled=1;
    assert(surface_render(s));
    const unsigned before_move=dirty_calls;
    subsurface_set_position(client,child->subsurface_resource,0,0);
    assert(surface_tree_commit(s,next)==1 && surface_render(s));
    assert(dirty_calls==before_move+1 && g_shm_damage_partial==scene_partials+1);
    // A synchronized child detach can arrive in an otherwise identical parent
    // commit. The retained two-layer frame still contains the child's pixels.
    const unsigned before_detach=dirty_calls;
    const struct brook_damage unchanged={0};
    assert(surface_tree_commit(child,NULL)==1 && surface_tree_commit(s,next)==1);
    assert(surface_repaint_damage(s,&unchanged) && dirty_calls==before_detach+1);
    memcpy(partial,framebuffer,sizeof(partial));
    g_shm_damage_enabled=0;
    assert(surface_render(s) && !memcmp(partial,framebuffer,sizeof(partial)));
    image_unref(child_next);image_unref(layer);
    image_unref(next);image_unref(before);
    wl_client_destroy(client);close(pair[1]);wl_display_destroy(display);
    assert(!g_surfaces);
}

static void test_fractional_protocol(void) {
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    struct wl_display *display=wl_display_create();
    assert(display);
    struct wl_client *client=wl_client_create(display,pair[0]);
    assert(client);
    struct brook_surface *surface=make_surface(client);
    struct wl_resource *manager=wl_resource_create(client,&wp_fractional_scale_manager_v1_interface,1,0);
    struct wl_resource *viewporter=wl_resource_create(client,&wp_viewporter_interface,1,0);
    assert(manager && viewporter);
    applied_percent=120;
    output_scale_sample(0);
    fractional_get(client,manager,0,surface->resource);
    assert(surface->fractional_scale);
    viewporter_get_viewport(client,viewporter,0,surface->resource);
    assert(surface->viewport);
    viewport_set_destination(client,surface->viewport,6,3);
    surface->xdg_toplevel=wl_resource_create(client,&xdg_toplevel_interface,1,0);
    surface->xdg_surface=wl_resource_create(client,&xdg_surface_interface,1,0);
    surface->xdg_acked=1;
    surface->scene_disabled=1;
    uint32_t pixels[32];
    for(unsigned i=0;i<32;++i)pixels[i]=0xff334400|i;
    // One-to-one destination pixels from a fractional client viewport.
    expected_width=7;expected_height=4;
    commit_pixels(surface,pixels,7,4);
    assert(surface_render(surface));
    assert(native_width==7 && native_height==4 && framebuffer[27]==pixels[27]);
    assert(surface_pointer_fixed(surface,6)==5*256);
    assert(logical_to_physical(-3,144)==-4);
    applied_percent=135;
    expected_width=8;expected_height=4;
    output_refresh(1);
    assert(g_output_scale120==162 && output_client_scale(client,0)==2);
    commit_pixels(surface,pixels,8,4);
    assert(surface_render(surface));
    assert(native_width==8 && native_height==4 && framebuffer[31]==pixels[31]);
    assert(surface_pointer_fixed(surface,27)==20*256);
    wl_display_flush_clients(display);
    uint32_t wire[512];
    ssize_t bytes=recv(pair[1],wire,sizeof(wire),MSG_DONTWAIT);
    assert(bytes>0);
    const uint32_t scale_id=wl_resource_get_id(surface->fractional_scale);
    const uint32_t expected[]={144,162};
    unsigned count=0;
    for(size_t i=0;i<(size_t)bytes/4;) {
        uint32_t size=wire[i+1]>>16;
        assert(size>=8 && i*4+size<=(size_t)bytes);
        if(wire[i]==scale_id) {
            assert((wire[i+1]&65535)==WP_FRACTIONAL_SCALE_V1_PREFERRED_SCALE);
            assert(size==12 && count<2 && wire[i+2]==expected[count++]);
        }
        i+=size/4;
    }
    assert(count==2);
    wl_client_destroy(client);
    assert(!g_surfaces);
    close(pair[1]);
    wl_display_destroy(display);
}

static void test_named_cursor_live()
{
    int pair[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    struct wl_display *display=wl_display_create();
    assert(display);
    struct wl_client *client=wl_client_create(display,pair[0]);
    assert(client);
    struct brook_surface *owner=make_surface(client);
    owner->wm_id=41;
    struct wl_resource *pointer=wl_resource_create(client,&wl_pointer_interface,1,0);
    struct wl_resource *shape=wl_resource_create(client,&wp_cursor_shape_device_v1_interface,1,0);
    assert(pointer && shape);
    struct brook_seat_client seat={.client=client,.pointer=pointer,.entered_surface=owner,.cursor_enter_serial=99};
    const struct cursor_shape_device device={.seat=&seat,.pointer=pointer};
    wl_resource_set_user_data(pointer,&seat);
    wl_resource_set_user_data(shape,(void *)&device);
    applied_percent=100;
    output_scale_sample(0);
    preferred_cursor_size=24;
    cursor_owner=0;
    cursor_shape_set(client,shape,98,WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    assert(!cursor_owner);
    cursor_shape_set(client,shape,99,WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    assert(cursor_owner==(BROOK_CURSOR_NATIVE_TAG|41u) && cursor_width && cursor_height);
    const uint32_t first=cursor_width;
    preferred_cursor_size=64;
    g_seat_clients=&seat;
    cursor_shape_refresh(500);
    assert(cursor_width>first && seat.cursor_shape_side==64);
    preferred_cursor_size=32;
    cursor_shape_refresh(800);
    assert(seat.cursor_shape_side==32);
    assert(cursor_shape_image(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT,64)->size>=64);
    pointer_set_cursor(client,pointer,99,NULL,0,0);
    assert(!seat.cursor_shape && cursor_width==1 && cursor_pixels[0]==0);
    cursor_shape_refresh(1100);
    assert(cursor_width==1); // named refresh must never replace the hidden cursor
    g_seat_clients=NULL;
    wl_client_destroy(client);
    close(pair[1]);
    wl_display_destroy(display);
    preferred_cursor_size=24;
    puts("CURSOR_SHAPE_PASS native artwork, two live changes, stale serial, hidden cursor");
}


/* A Settings scale change reaches windows on the second head: the kernel
 * reports head 1's new scale_percent under the same layout generation. */
static void test_second_head_scale_change(void) {
    int pair[2];assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    struct wl_display *display=wl_display_create();assert(display);
    struct wl_display *saved=g_display;g_display=display;
    test_outputs[0]=(struct brook_output_desc){0,0,0,1920,1080,60000,100,
        BROOK_OUTPUT_CONNECTED|BROOK_OUTPUT_ENABLED|BROOK_OUTPUT_PRIMARY,"BROOK-1"};
    test_outputs[1]=(struct brook_output_desc){1,1920,0,1920,1080,60000,100,
        BROOK_OUTPUT_CONNECTED|BROOK_OUTPUT_ENABLED,"BROOK-2"};
    test_output_count=2;
    output_sync_extra();
    assert(g_xoutputs[1].global && output_scale120(1)==BROOK_WL_SCALE_ONE);
    test_outputs[0].scale_percent=test_outputs[1].scale_percent=150;
    output_sync_extra();
    assert(output_scale120(1)==150*BROOK_WL_SCALE_ONE/100);
    /* Unchanged: nothing re-sent, nothing reset. */
    assert(!(output_sync_extra()&1));
    test_outputs[1].scale_percent=120;
    assert(output_sync_extra()&1);
    assert(output_scale120(1)==144);
    wl_global_destroy(g_xoutputs[1].global);g_xoutputs[1].global=NULL;
    memset(&g_xoutputs,0,sizeof(g_xoutputs));g_xoutputs_known=0;test_output_count=0;
    g_display=saved;
    close(pair[0]);close(pair[1]);
    wl_display_destroy(display);
    puts("SECOND_HEAD_SCALE_PASS head 1 follows a scale change under one layout generation");
}

int main(void) {
    test_second_head_scale_change();
    test_named_cursor_live();
    int pair[2];assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    struct wl_display *d=wl_display_create();assert(d);
    struct wl_client *client=wl_client_create(d,pair[0]);assert(client);
    output_scale_init();assert(g_output_scale==2);
    struct brook_surface *root=make_surface(client),*child=make_surface(client),*cursor=make_surface(client);
    root->xdg_toplevel=wl_resource_create(client,&xdg_toplevel_interface,1,0);
    root->xdg_surface=wl_resource_create(client,&xdg_surface_interface,1,0);
    root->xdg_acked=1;root->scene_disabled=1;
    struct wl_resource *sub=wl_resource_create(client,&wl_subcompositor_interface,1,0);
    subcomp_get_subsurface(client,sub,0,child->resource,root->resource);
    subsurface_set_position(client,child->subsurface_resource,1,1);
    surface_set_buffer_scale(client,root->resource,2);
    uint32_t background[48],overlay[4]={0xff110001,0xff220002,0xff330003,0xff440004};
    for(unsigned i=0;i<48;++i)background[i]=0xff000000|i;
    commit_pixels(child,overlay,2,2);commit_pixels(root,background,8,6);
    assert(surface_render(root));assert(native_width==8 && native_height==6);
    /* HiDPI source pixels survive exactly; low-resolution children scale at
     * the presentation boundary, with logical subsurface offsets doubled. */
    assert(framebuffer[0]==background[0] && framebuffer[1]==background[1]);
    assert(framebuffer[2+2*8]==overlay[0] && framebuffer[3+3*8]==overlay[0]);
    assert(framebuffer[4+2*8]==overlay[1] && framebuffer[2+4*8]==overlay[2]);
    root->vfb_w=1;assert(surface_window(root,root->tree.current->value));
    assert(native_width==8 && native_height==6);
    for(int p=-3;p<=3;++p)assert(surface_pointer_fixed(root,p)==p*128);
    assert(pointer_fixed_floor(surface_pointer_fixed(root,-1))==-1);
    struct pointer_rect rect={0,0,1,1,1};struct pointer_region region={&rect,1,0};
    assert(!pointer_region_contains(&region,pointer_fixed_floor(surface_pointer_fixed(root,-1)),0));
    assert(pointer_region_contains(&region,pointer_fixed_floor(surface_pointer_fixed(root,1)),0));
    assert(!pointer_region_contains(&region,pointer_fixed_floor(surface_pointer_fixed(root,2)),0));
    struct brook_surface x11={.role=4};surface_tree_init(&x11);
    assert(surface_output_scale(&x11)==BROOK_WL_SCALE_ONE && surface_pointer_fixed(&x11,3)==3*256);
    cursor->is_cursor=1;cursor->role=3;cursor->cursor_hot_x=1;cursor->cursor_hot_y=1;cursor->cursor_owner_wm=1;
    surface_set_buffer_scale(client,cursor->resource,2);commit_pixels(cursor,background,8,6);
    surface_cursor_commit(cursor);
    assert(cursor_width==8 && cursor_height==6 && hotspot_x==2 && hotspot_y==2);
    assert(!memcmp(cursor_pixels,background,sizeof(background)));
    cursor->cursor_output_scale=BROOK_WL_SCALE_ONE;surface_cursor_commit(cursor);
    assert(cursor_width==4 && cursor_height==3 && hotspot_x==1 && hotspot_y==1);
    /* Exercise the real pointer dispatcher and decode the wire, including a
     * button before motion. Raw relative motion is intentionally unscaled. */
    struct brook_seat_client seat={.client=client,.cursor_visible=1};
    seat.pointer=wl_resource_create(client,&wl_pointer_interface,5,0);assert(seat.pointer);
    struct brook_wm_event event={.type=EVT_MOUSE_BTN_DOWN,.x=3,.y=-1};
    dispatch_surface_event(root,&seat,&event,42);
    event.type=EVT_MOUSE_MOVE;event.x=1;event.y=3;dispatch_surface_event(root,&seat,&event,43);
    struct brook_relative_pointer relative={.seat=&seat,.pointer=seat.pointer};
    relative.resource=wl_resource_create(client,&zwp_relative_pointer_v1_interface,1,0);assert(relative.resource);
    g_relative_pointers=&relative;
    event.type=EVT_MOUSE_RELATIVE;event.x=3;event.y=-1;dispatch_surface_event(root,&seat,&event,43);
    g_relative_pointers=NULL;
    wl_display_flush_clients(d);uint32_t wire[256];ssize_t bytes=recv(pair[1],wire,sizeof(wire),MSG_DONTWAIT);assert(bytes>0);
    unsigned entered=0,motion=0,raw=0;
    for(size_t i=0;i<(size_t)bytes/4;) {
        uint32_t size=wire[i+1]>>16;assert(size>=8 && i*4+size<=(size_t)bytes);
        if(wire[i]==wl_resource_get_id(seat.pointer)) {
            if((wire[i+1]&65535)==WL_POINTER_ENTER) {assert((int32_t)wire[i+4]==384 && (int32_t)wire[i+5]==-128);++entered;}
            if((wire[i+1]&65535)==WL_POINTER_MOTION) {assert(wire[i+3]==128 && wire[i+4]==384);++motion;}
        }
        if(wire[i]==wl_resource_get_id(relative.resource)) {
            assert((int32_t)wire[i+4]==768 && (int32_t)wire[i+5]==-256);
            assert((int32_t)wire[i+6]==768 && (int32_t)wire[i+7]==-256);++raw;
        }
        i+=size/4;
    }
    // The relative frame repeats the unchanged absolute position (Xwayland).
    assert(entered==1 && motion==2 && raw==1);
    /* A cursor set over the window is owned by its root window, so the kernel
     * can show its own arrow once the pointer leaves that client area (the
     * client's resize cursor must not stick over the desktop). */
    assert(seat.entered_surface && (seat.entered_surface==root || seat.entered_surface==child));
    wl_resource_set_user_data(seat.pointer,&seat);
    pointer_set_cursor(client,seat.pointer,0,cursor->resource,1,1);
    assert(cursor_owner==(BROOK_CURSOR_OWNER_TAG|root->wm_id) && root->wm_id==1);
    cursor_owner=0;surface_cursor_commit(cursor);assert(cursor_owner==(BROOK_CURSOR_OWNER_TAG|1));
    /* set_cursor(NULL) hides the pointer over this window only: a 1x1
     * transparent image owned by the root window (Q2/Stardew showed the
     * system arrow over the game). */
    cursor_owner=0;cursor_width=cursor_height=99;cursor_pixels[0]=0xffffffffu;
    pointer_set_cursor(client,seat.pointer,0,NULL,0,0);
    assert(cursor_owner==(BROOK_CURSOR_OWNER_TAG|1) && cursor_width==1 && cursor_height==1 && cursor_pixels[0]==0);
    /* GTK3's blank cursor (Firefox fullscreen video): set_cursor(surface),
     * then a NULL buffer attach and commit. An empty cursor surface hides the
     * pointer over this window; the next buffer shows it again. */
    pointer_set_cursor(client,seat.pointer,0,cursor->resource,1,1);assert(cursor_width>1 && cursor_pixels[0]==background[0]);
    cursor_owner=0;cursor_width=cursor_height=99;cursor_pixels[0]=0xffffffffu;
    surface_attach(client,cursor->resource,NULL,0,0);surface_commit(client,cursor->resource);
    assert(cursor_owner==(BROOK_CURSOR_OWNER_TAG|1) && cursor_width==1 && cursor_height==1 && cursor_pixels[0]==0);
    cursor_width=cursor_height=99;pointer_set_cursor(client,seat.pointer,0,cursor->resource,1,1);
    assert(cursor_width==1 && cursor_height==1 && cursor_pixels[0]==0); /* re-set while empty stays hidden */
    commit_pixels(cursor,background,8,6);surface_cursor_commit(cursor);
    assert(cursor_owner==(BROOK_CURSOR_OWNER_TAG|1) && cursor_width>1 && cursor_pixels[0]==background[0]);
    struct brook_surface *entered_before=seat.entered_surface;seat.entered_surface=NULL;
    /* Without pointer focus (after POINTER_LEFT, Xwayland sets its root "X"
     * cursor) set_cursor uploads nothing, so the kernel keeps its arrow over
     * the desktop, taskbar and kernel windows; later commits stay silent. */
    cursor_width=cursor_height=99;cursor_owner=77;pointer_set_cursor(client,seat.pointer,0,NULL,0,0);
    assert(cursor_width==99 && cursor_owner==77);
    pointer_set_cursor(client,seat.pointer,0,cursor->resource,1,1);assert(cursor_width==99 && cursor_owner==77);
    surface_cursor_commit(cursor);assert(cursor_width==99 && cursor_owner==77);
    seat.entered_surface=entered_before;wl_resource_set_user_data(seat.pointer,NULL);
    /* The kernel's POINTER_LEFT (pointer moved to the desktop, WM chrome or
     * another window) ends pointer focus; the next motion enters again, so
     * the client re-sets its cursor. Not while a button is held. */
    seat.buttons=1;struct brook_wm_event left={.type=WM_EVT_POINTER_LEFT};
    dispatch_surface_event(root,&seat,&left,45);assert(seat.entered_surface==entered_before);
    seat.buttons=0;dispatch_surface_event(child,&seat,&left,45);assert(seat.entered_surface==entered_before);
    dispatch_surface_event(root,&seat,&left,45);assert(!seat.entered_surface);
    dispatch_surface_event(root,&seat,&left,45);assert(!seat.entered_surface);
    event.type=EVT_MOUSE_MOVE;event.x=1;event.y=3;dispatch_surface_event(root,&seat,&event,46);
    assert(seat.entered_surface==entered_before);
    wl_display_flush_clients(d);bytes=recv(pair[1],wire,sizeof(wire),MSG_DONTWAIT);assert(bytes>0);
    unsigned leaves=0;entered=0;
    for(size_t i=0;i<(size_t)bytes/4;) {
        uint32_t size=wire[i+1]>>16;assert(size>=8 && i*4+size<=(size_t)bytes);
        if(wire[i]==wl_resource_get_id(seat.pointer)) {
            if((wire[i+1]&65535)==WL_POINTER_LEAVE) {assert(wire[i+3]==wl_resource_get_id(entered_before->resource));++leaves;}
            if((wire[i+1]&65535)==WL_POINTER_ENTER) {assert(!leaves || entered==0);++entered;}
        }
        i+=size/4;
    }
    assert(leaves==1 && entered==1);
    struct brook_wm_event resize={.type=WM_EVT_RESIZED,.x=1600,.y=1200};
    dispatch_surface_event(root,NULL,&resize,44);
    assert(root->configure_width==800 && root->configure_height==600);
    /* The scene service receives the same physical destinations as the CPU
     * renderer, while source rectangles remain in original buffer pixels. */
    struct brook_scene_owner *owner=calloc(1,sizeof(*owner));assert(owner);owner->refs=3;owner->fd=open("/dev/null",O_RDONLY);assert(owner->fd>=0);
    root->scene=owner;
    struct brook_image *a=((struct brook_view *)root->tree.current->value)->image;
    struct brook_image *b=((struct brook_view *)child->tree.current->value)->image;
    a->owner=b->owner=owner;a->version=1;b->version=2;
    assert(surface_render(root) && presents==1);
    struct brook_view *oversized=child->tree.current->value;
    uint32_t saved_width=oversized->geometry.w;oversized->geometry.w=10000;
    assert(!surface_render(root) && presents==1);
    oversized->geometry.w=saved_width;
    wl_client_destroy(client);assert(!g_surfaces);close(pair[1]);wl_display_destroy(d);
    test_fractional_protocol();
    test_fractional_shm_damage();
    puts("DISPLAY_SCALE_PASS 120% and 135% preferences and exact viewport pixels; 2x native buffers, exact HiDPI pixels, subsurfaces, scene rectangles, resize, fractional absolute input, negative region edges, cursors and X11 pixel contract");
    return 0;
}
