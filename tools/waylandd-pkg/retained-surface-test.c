/* Production tree adapter: commit dependencies, pixels, callbacks and lifetime. */
#include <assert.h>
#include <stdarg.h>
static long test_syscall(long,...);
#define syscall test_syscall
#define main brook_waylandd_main
#include "waylandd.c"
#undef main
#undef syscall
static unsigned sourceBegins,sourceTags;static uint64_t sourceCommit,lastSourceCommit;
static long test_syscall(long number,...){
    va_list args;va_start(args,number);
    if(number==BROOK_SYS_WM_WINDOW_STATE){long window=va_arg(args,long);(void)va_arg(args,long);
        BrookWindowState *state=(void *)(uintptr_t)va_arg(args,long);*state=(BrookWindowState){.version=BROOK_WINDOW_STATE_VERSION,.window=(uint32_t)window,.incarnation=77};
        va_end(args);return 0;}
    if(number==BROOK_SYS_WM_BEGIN_SOURCE_WRITE){++sourceBegins;va_end(args);return 0;}
    if(number==BROOK_SYS_WM_PUBLISH_SOURCE_COMMIT){long window=va_arg(args,long),incarnation=va_arg(args,long);
        long commit=va_arg(args,long);assert(window==1 && incarnation==77 && commit>0);
        /* Published source commits follow the surface's publish counter. */
        assert(!sourceTags || (uint64_t)commit!=lastSourceCommit || commit==1);lastSourceCommit=(uint64_t)commit;sourceCommit=(uint64_t)commit;++sourceTags;va_end(args);return 0;}
    va_end(args);return 0;
}
static struct brook_surface *make_surface(struct wl_client *client) {
    struct brook_surface *s=calloc(1,sizeof(*s));assert(s);surface_tree_init(s);
    s->resource=wl_resource_create(client,&wl_surface_interface,4,0);assert(s->resource);
    wl_resource_set_implementation(s->resource,&surface_impl,s,surface_destroy_userdata);
    s->next=g_surfaces;g_surfaces=s;return s;
}
static void snapshot(struct brook_surface *s,uint32_t color,int w,int h) {
    uint32_t px[12];assert(w*h<=12);for (int i=0;i<w*h;++i) px[i]=color;
    struct brook_image *image=image_snapshot((uint8_t *)px,w,h,w*4,WL_SHM_FORMAT_ARGB8888);assert(image);
    assert(surface_tree_commit(s,image));image_unref(image);
    if (!bt_effective_sync(&s->tree)) surface_repaint(s);
}
static void associate(struct wl_client *c,struct wl_resource *sc,struct brook_surface *child,struct brook_surface *parent) {
    subcomp_get_subsurface(c,sc,0,child->resource,parent->resource);assert(child->tree.parent==&parent->tree);
}
int main(void) {
    /* Large snapshot storage is reused for the next snapshot of the same size. */
    {
        enum { PW=1024, PH=512 };
        uint32_t *big=malloc((size_t)PW*PH*4);assert(big);
        for(unsigned i=0;i<PW*PH;++i)big[i]=0xff000000u|i;
        struct brook_image *first=image_snapshot((uint8_t *)big,PW,PH,PW*4,WL_SHM_FORMAT_ARGB8888);assert(first);
        const uint32_t *storage=first->pixels;
        image_unref(first);
        assert(g_pixel_pool_hits==0);
        big[5]=0xff123456u;
        struct brook_image *second=image_snapshot((uint8_t *)big,PW,PH,PW*4,WL_SHM_FORMAT_XRGB8888);assert(second);
        assert(second->pixels==storage && g_pixel_pool_hits==1 && second->pixels[5]==0xff123456u && second->pixels[PW*PH-1]==(0xff000000u|(PW*PH-1)));
        struct brook_image *other=image_snapshot((uint8_t *)big,PW,PH/2,PW*4,WL_SHM_FORMAT_ARGB8888);assert(other && other->pixels!=storage);
        image_unref(second);image_unref(other);
        /* more blocks than slots: the oldest are released, nothing is lost or reused at the wrong size */
        struct brook_image *many[6];
        for(unsigned i=0;i<6;++i){many[i]=image_snapshot((uint8_t *)big,PW,PH-(int)i*8,PW*4,WL_SHM_FORMAT_ARGB8888);assert(many[i]);}
        for(unsigned i=0;i<6;++i)image_unref(many[i]);
        struct brook_image *again=image_snapshot((uint8_t *)big,PW,PH-40,PW*4,WL_SHM_FORMAT_ARGB8888);
        assert(again && again->pixels[7]==big[7]);image_unref(again);
        free(big);
    }
    int sockets[2];assert(!socketpair(AF_UNIX,SOCK_STREAM,0,sockets));
    struct wl_display *display=wl_display_create();struct wl_client *client=wl_client_create(display,sockets[0]);assert(client);
    struct wl_resource *sc=wl_resource_create(client,&wl_subcompositor_interface,1,0);assert(sc);
    struct brook_surface *r=make_surface(client),*p=make_surface(client),*c=make_surface(client);
    uint32_t vfb[12]={0};r->wm_id=1;r->vfb=vfb;r->vfb_w=4;r->vfb_h=3;r->vfb_stride=4;r->scene_disabled=1;
    assert(!setenv("BROOK_WAYLAND_GPU_SOCKET","/tmp/brook-retained-test",1));
    // Single full-frame ARGB snapshot retains alpha semantics and row padding.
    struct brook_surface *single=make_surface(client);
    uint32_t padded[8];for(unsigned i=0;i<8;++i)padded[i]=0x12345678;
    single->wm_id=1;single->vfb=padded;single->vfb_w=3;single->vfb_h=2;single->vfb_stride=4;single->scene_disabled=1;
    uint32_t input[6]={0x00000000,0x01010000,0x80800000,0xffabcdef,0x7f204060,0x0000ffff};
    struct brook_image *whole=image_snapshot((uint8_t *)input,3,2,12,WL_SHM_FORMAT_ARGB8888);assert(whole);
    assert(surface_tree_commit(single,whole));image_unref(whole);assert(surface_repaint(single));
    assert(!single->composite); // full-frame fast path avoided the intermediate
    for(unsigned y=0;y<2;++y){
        for(unsigned x=0;x<3;++x)
            assert(padded[y*4+x]==pixel_straight(pixel_over(input[y*3+x],0)));
        assert(padded[y*4+3]==0x12345678);
    }
    assert(sourceCommit==single->publish_commit && sourceTags==sourceBegins);
    surface_destroy(client,single->resource);
    // Opaque content ignores alpha. A depth-24 X11 window reaches waylandd
    // as XRGB8888 (Xwayland's format for depth 24), and an ARGB buffer whose
    // opaque region covers the surface is opaque too: a GL game's alpha < 255
    // (blood/damage blends) must never make the window see-through. Both the
    // full-frame fast path (3x2 VFB) and the general path (4x3 VFB) apply.
    // Without an opaque region an ARGB buffer still blends (checked above).
    for(unsigned general=0;general<2;++general)for(unsigned kind=0;kind<2;++kind){
        struct brook_surface *o=make_surface(client);
        uint32_t out[12];for(unsigned i=0;i<12;++i)out[i]=0x12345678;
        o->wm_id=1;o->vfb=out;o->vfb_w=general?4:3;o->vfb_h=general?3:2;o->vfb_stride=4;o->scene_disabled=1;
        if(kind){o->opaque_set=1;o->opaque_x=o->opaque_y=0;o->opaque_w=3;o->opaque_h=2;}
        uint32_t translucent[6]={0x40804020,0x00102030,0x7f7f7f7f,0x01ffffff,0xc0204060,0xfe000000};
        struct brook_image *im=image_snapshot((uint8_t *)translucent,3,2,12,
            kind?WL_SHM_FORMAT_ARGB8888:WL_SHM_FORMAT_XRGB8888);assert(im);
        assert(surface_tree_commit(o,im));image_unref(im);assert(surface_repaint(o));
        for(unsigned y=0;y<2;++y)for(unsigned x=0;x<3;++x)
            assert(out[y*4+x]==(translucent[y*3+x]|0xff000000u));
        if(general)assert(out[3]==0 && out[8]==0); // uncovered VFB stays clear
        surface_destroy(client,o->resource);
    }
    associate(client,sc,p,r);associate(client,sc,c,p);
    subsurface_set_position(client,p->subsurface_resource,1,1);
    snapshot(c,0xffff0000,1,1);snapshot(p,0xffabcdef,2,2);
    snapshot(c,0xff0000ff,1,1);snapshot(r,0xff102030,4,3);
    assert(vfb[5]==0xffff0000 && vfb[0]==0xff102030); // captured A, not newer B
    assert(sourceBegins && sourceTags && sourceCommit==r->publish_commit);
    assert(c->tree.cached && ((struct brook_view *)c->tree.cached->value)->image->pixels[0]==0xff0000ff);
    snapshot(r,0xff102030,4,3);assert(vfb[5]==0xffff0000);
    surface_commit(client,p->resource);surface_commit(client,r->resource);assert(vfb[5]==0xff0000ff);
    subsurface_place_below(client,c->subsurface_resource,p->resource);
    surface_commit(client,c->resource);assert(vfb[5]==0xff0000ff); // stacking is parent-owned
    surface_commit(client,p->resource);surface_commit(client,r->resource);assert(vfb[5]==0xffabcdef);
    subsurface_place_above(client,c->subsurface_resource,p->resource);
    snapshot(c,0x80800000,1,1);surface_commit(client,p->resource);surface_commit(client,r->resource);
    uint32_t expected=pixel_straight(pixel_over(0x80800000,0xffabcdef));assert(vfb[5]==expected);
    for (unsigned i=0;i<100;++i) { surface_repaint(r);assert(vfb[5]==expected); }
    // Parent position commits atomically; nested offsets clip only at the root.
    subsurface_set_position(client,c->subsurface_resource,-1,-1);
    surface_commit(client,c->resource);assert(vfb[0]==0xff102030);
    surface_commit(client,p->resource);surface_commit(client,r->resource);
    assert(vfb[0]==pixel_straight(pixel_over(0x80800000,0xff102030)));
    // A NULL image hides its subtree only when the synchronized cache applies.
    surface_attach(client,p->resource,NULL,0,0);surface_commit(client,p->resource);
    assert(vfb[0]!=0xff102030);surface_commit(client,r->resource);assert(vfb[0]==0xff102030);
    snapshot(p,0xffabcdef,2,2);surface_commit(client,r->resource);
    subsurface_set_desync(client,c->subsurface_resource);
    snapshot(c,0xff00ff00,1,1);assert(vfb[0]!=0xff00ff00); // inherited sync remains
    subsurface_set_desync(client,p->subsurface_resource);assert(vfb[0]==0xff00ff00);
    assert(sourceCommit==r->publish_commit && sourceTags==sourceBegins);
    // Destroying a role unmaps immediately; old snapshots retain safe dead nodes.
    struct wl_resource *role=c->subsurface_resource;wl_resource_destroy(role);assert(vfb[0]==0xff102030 && c->role==2);
    associate(client,sc,c,p);snapshot(c,0xff0000ff,1,1);surface_commit(client,p->resource);
    assert(vfb[5]==0xff0000ff);
    role=c->subsurface_resource;surface_destroy(client,c->resource);wl_resource_destroy(role);
    assert(vfb[5]==0xffabcdef);
    role=p->subsurface_resource;surface_destroy(client,r->resource);
    assert(!p->tree.parent && !p->subsurface_parent);wl_resource_destroy(role);surface_destroy(client,p->resource);
    assert(!g_surfaces);wl_client_destroy(client);wl_display_destroy(display);close(sockets[1]);
    unsetenv("BROOK_WAYLAND_GPU_SOCKET");
    puts("RETAINED_SURFACE_PASS exact A/B dependencies, parent stacking/position, alpha, opaque XRGB/opaque-region, inherited desync, NULL mapping, detach/deep lifetime");
}
