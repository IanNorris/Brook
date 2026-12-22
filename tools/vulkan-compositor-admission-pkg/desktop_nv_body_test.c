/* Host-only normal render_frame/Glass body protocol regression. The kernel,
 * buffer storage and Vulkan submission are doubles; the scene, atlas layout,
 * quad plan, handoff and admission logic are the production renderer. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

long body_test_syscall(long number,...);
int body_test_ioctl(int fd,unsigned long request,...);
#define main renderer_main
#define syscall body_test_syscall
#define ioctl body_test_ioctl
#define brook_vk_renderer_modifiers test_modifiers
#define brook_vk_quad_pass_enable_backdrop test_enable_backdrop
#define brook_vk_quad_pass_set_rain_tune test_rain_tune
#define brook_vk_quad_pass_set_rain test_rain
#define brook_vk_quad_pass_set_rain_nudges test_rain_nudges
#define brook_vk_quad_pass_set_snow test_snow
#define brook_vk_quad_pass_set_source_modifiers test_source_modifiers
#define brook_vk_quad_pass_submit_snapshots test_submit
#define brook_vk_quad_pass_wait test_wait
#define brook_vk_quad_pass_cpu_timing test_cpu_timing
#define brook_vk_quad_pass_last_result test_last_result
#define brook_vk_quad_pass_drew_blur test_drew_blur
#define brook_vk_quad_pass_blur_complete test_blur_complete
#define brook_vk_quad_pass_frame_timing test_frame_timing
#define brook_vk_quad_pass_gpu_timestamp_ns test_gpu_timestamp
#define brook_vk_quad_pass_rain_applied test_rain_applied
#include "desktop_renderer.c"
#undef ioctl
#undef syscall
#undef main

enum { W=640,H=384,CW=128,CH=96,CX=40,CY=40 };
static struct {
    unsigned submissions, completed, presented, reports, admitted, lastMask;
    int argb, rejected, failedPresent, disabledAtlas, wrongGeneration, stale, occluded;
    unsigned tiles, bodyDraws, directPresents;
    int direct;
} test;
static struct BrookDesktopBody body(void)
{
    return (struct BrookDesktopBody){.window=1,.flags=BROOK_GLASS_BODY_MATERIAL,
        .incarnation=7,.generation=test.wrongGeneration?4:3,.requestRevision=11,.x=CX,.y=CY,.width=CW,.height=CH};
}
static void layer_query(struct BrookDesktopLayers *l)
{
    l->count=1;l->reserved=19|BROOK_DESKTOP_BODY_PRESENT;
    l->layers[0]=(struct BrookDesktopLayer){.incarnation=7,.generation=3,.bytes=CW*CH*4,
        .window=1,.width=CW,.height=CH,.stride=CW,.clientWidth=CW,.clientHeight=CH,
        .clientX=CX,.clientY=CY,.upscale=1,.flags=test.argb?0:BROOK_DESKTOP_LAYER_LEGACY_OPAQUE};
    if(test.direct)l->layers[0]=(struct BrookDesktopLayer){.incarnation=7,.generation=3,
        .bytes=W*H*4,.window=1,.width=W,.height=H,.stride=W,.clientWidth=W,.clientHeight=H,.upscale=1};
}
long body_test_syscall(long number,...)
{
    va_list ap;va_start(ap,number);
    long a[6];for(unsigned i=0;i<6;++i)a[i]=va_arg(ap,long);
    va_end(ap);
    if(number==BROOK_SYS_DESKTOP_LAYERS){
        struct BrookDesktopLayers *l=(void*)a[1];
        switch(a[0]){
        case BROOK_DESKTOP_LAYERS_QUERY_SCENE:layer_query(l);return 0;
        case BROOK_DESKTOP_BODIES_QUERY:{
            struct BrookDesktopBodies *b=(void*)l;
            assert(b->scene==19 && b->version==BROOK_DESKTOP_BODIES_VERSION);
            b->count=1;b->tint=0xff223344;b->opacity=144;b->radius=8;b->bodies[0]=body();
            return 0;}
        case BROOK_DESKTOP_RENDERER_CAPS:return a[4]&BROOK_DESKTOP_CAP_KNOWN;
        case BROOK_DESKTOP_BODIES_APPLIED:{
            const struct BrookDesktopBodies *b=(void*)l;
            struct BrookDesktopBody expected=body();
            assert(test.presented>test.reports && b->count==1 && b->scene==19);
            ++test.reports;test.lastMask=b->admitted;
            if(test.stale)return errno=EAGAIN,-1;
            assert(!memcmp(&b->bodies[0],&expected,sizeof(expected)));
            test.admitted=b->admitted;return 0;}
        case BROOK_DESKTOP_FOCUS_QUERY:
            assert(test.direct);*(struct BrookDesktopFocus*)l=(struct BrookDesktopFocus){
                .version=BROOK_DESKTOP_FOCUS_VERSION,.window=1,.incarnation=7,.state=BROOK_WINDOW_STATE_FULLSCREEN};return 0;
        case BROOK_DESKTOP_SURFACES_QUERY:((struct BrookDesktopSurfaces*)l)->count=0;return 0;
        case BROOK_DESKTOP_BACKDROP_QUERY:
            l->count=1;l->layers[0]=(struct BrookDesktopLayer){.incarnation=5,.generation=2,
                .bytes=W*H*4,.width=W,.height=H,.stride=W};return 0;
        case BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE:
            assert(test.direct && a[3]==1);return 0;
        case BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED:{
            assert(l->count==1 && l->layers[0].pixels && l->layers[0].capacity>=CW*CH*4);
            uint32_t *pixels=(void*)(uintptr_t)l->layers[0].pixels;
            for(unsigned i=0;i<CW*CH;++i)pixels[i]=test.argb?0:0xffaabbcc;
            return 0;}
        case BROOK_DESKTOP_CHROME_QUERY:
        case BROOK_DESKTOP_CHROME_TRACKED_CAPTURE:
        case BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED:l->count=1;l->layers[0].bytes=0;return 0;
        default:break;
        }
    }else if(number==BROOK_SYS_DESKTOP_OVERLAY){
        if(a[0]==BROOK_DESKTOP_OVERLAY_GENERATION)return 1;
        if(a[0]==BROOK_DESKTOP_OVERLAY_CURSOR){
            memset((void*)a[2],0,(size_t)a[3]);return 0;
        }
    }else if(number==BROOK_SYS_WM_GET_OUTPUTS && test.direct){
        struct brook_outputs_header *header=(void*)a[0];
        struct brook_output_desc *out=(void*)a[1];
        header->count=1;header->generation=1;
        *out=(struct brook_output_desc){.id=0,.flags=BROOK_OUTPUT_ENABLED|BROOK_OUTPUT_CONNECTED,.width=W,.height=H};
        return 1;
    }else if(number==BROOK_SYS_GPU_WINDOW_VALIDATE && test.direct){
        assert(a[1]==1 && a[2]==7);return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && a[0]==BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT){
        const struct BrookGpuNvDirectPresent *p=(void*)a[1];
        assert(test.direct && p->head.copy.width==W && p->head.copy.height==H);
        ++test.directPresents;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && a[0]==BROOK_GPU_HANDOFF_NV_PRESENT){
        const struct BrookGpuNvPresent *p=(void*)a[1];
        assert(p->width==W && p->height==H && p->display==5 && test.completed>test.presented);
        if(test.failedPresent)return errno=EIO,-1;
        ++test.presented;return 0;
    }
    errno=ENOSYS;return -1;
}
int body_test_ioctl(int fd,unsigned long request,...)
{
    (void)fd;
    va_list ap;va_start(ap,request);void *arg=va_arg(ap,void*);va_end(ap);
    if(test.direct && request==DESKTOP_SYNC_IOC_FILE_INFO){
        ((struct DesktopSyncFileInfo*)arg)->status=1;return 0;
    }
    return errno=ENOSYS,-1;
}
int test_modifiers(const BrookVkRenderer *p){(void)p;return 0;}
int test_enable_backdrop(BrookVkQuadPass *p){(void)p;return !test.disabledAtlas;}
void test_rain_tune(BrookVkQuadPass *p,const uint32_t w[4]){(void)p;(void)w;}
void test_rain(BrookVkQuadPass *p,float t,float i){(void)p;(void)t;(void)i;}
void test_rain_nudges(BrookVkQuadPass *p,const void *b,size_t n){(void)p;(void)b;(void)n;}
int test_snow(BrookVkQuadPass *p,const struct SnowPassFrame *s){(void)p;assert(!s);return 1;}
int test_source_modifiers(BrookVkQuadPass *p,const uint64_t *m,size_t n){(void)p;(void)m;(void)n;return 1;}
BrookVkResult test_submit(BrookVkQuadPass *p,const uint32_t *scene,size_t words,
    const struct BrookVkQuadSource *sources,size_t count,const struct BrookVkQuadSource *output,
    const struct QuadPlan *plan,const struct QuadBackdrop *glass,const struct QuadRect *holes,
    const struct BrookVkQuadSnapshot *snapshots)
{
    (void)p;(void)words;(void)output;(void)holes;
    ++test.submissions;test.tiles=test.bodyDraws=0;
    for(unsigned i=0;i<glass->count;++i){
        const struct QuadBackdropTile *t=&glass->tiles[i];
        if(!t->bodyIndex)continue;
        ++test.tiles;
        assert(t->bodyIndex==1 && t->key && glass->key && glass->used[0] && t->bodyOpacity==144);
        assert(t->screen.x0==CX && t->screen.y0==CY && t->screen.x1==CX+CW && t->screen.y1==CY+CH);
        assert((size_t)t->layer+1<count && t->firstOccluder==t->layer+2 &&
               t->below==1 && !quad_rect_empty(t->atlas));
        const uint32_t *client=quad_backdrop_layer(scene,t->layer+1);
        assert(!!(client[16]&BROOK_VK_OPAQUE_SOURCE)==!test.argb);
        assert(snapshots[t->layer+1].pixels[0]==(test.argb?0:0xffaabbcc));
        assert(sources[t->layer].buffer.width==1 && sources[t->layer].buffer.height==1);
        for(unsigned j=0;j<plan->drawCount;++j)
            if(plan->draws[j].layer==t->layer &&
               !quad_rect_empty(quad_rect_intersect(plan->draws[j].rect,t->screen)))
                ++test.bodyDraws;
        assert((test.bodyDraws!=0)==test.argb);
    }
    assert(test.tiles==!(test.disabledAtlas || test.wrongGeneration || test.occluded));
    return test.rejected?BROOK_VK_REJECTED:BROOK_VK_PENDING;
}
BrookVkResult test_wait(BrookVkQuadPass *p,uint64_t timeout){(void)p;assert(timeout);++test.completed;return BROOK_VK_COMPLETE;}
struct BrookVkQuadCpuTiming test_cpu_timing(const BrookVkQuadPass *p){(void)p;return (struct BrookVkQuadCpuTiming){0};}
int test_last_result(const BrookVkQuadPass *p){(void)p;return VK_SUCCESS;}
int test_drew_blur(const BrookVkQuadPass *p){(void)p;return test.bodyDraws!=0;}
int test_blur_complete(const BrookVkQuadPass *p){(void)p;return test.tiles!=0;}
int test_frame_timing(const BrookVkQuadPass *p,struct BrookVkQuadFrameTiming *t){(void)p;(void)t;return 0;}
int test_gpu_timestamp(const BrookVkQuadPass *p,uint64_t *t){(void)p;(void)t;return 0;}
float test_rain_applied(const BrookVkQuadPass *p){(void)p;return 0;}

static void held_source(struct Source *s,size_t bytes)
{
    const int fd=memfd_create("glass-test-buffer",MFD_CLOEXEC);
    assert(fd>=0 && !ftruncate(fd,bytes));
    void *map=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    assert(map!=MAP_FAILED);
    *s=(struct Source){.fd=fd,.handle=1,.size=bytes,.map=map,.serial=1};
}

int main(void)
{
    static struct RenderContext ctx;
    static struct QuadPlan plan;
    static struct DesktopTrackState track;
    static unsigned renderer,quad;
    context_init(&ctx);
    ctx.renderer=(void*)&renderer;ctx.quad=(void*)&quad;ctx.plan=&plan;ctx.track=&track;
    ctx.width=W;ctx.height=H;ctx.output=memfd_create("glass-test-output",MFD_CLOEXEC);
    ctx.outputBytes=W*H*4;assert(ctx.output>=0 && !ftruncate(ctx.output,ctx.outputBytes));
    held_source(&ctx.background,W*H*4);held_source(&ctx.client[0],CW*CH*4);
    held_source(&ctx.body[0],4096);
    ctx.backdropIdentity=(struct BackdropIdentity){5,2,W*H*4,W,H};
    ctx.overlayGeneration=1;ctx.overlayWidth=W;ctx.overlayHeight=H;
    g_gpuChannel.listener=g_gpuChannel.peer=-1;
    g_nvGlass=1;g_backdropBlur=1;g_trackDamage=0;g_focusSupported=0;
    g_clientKeep=g_chromeKeep=0;g_snowRequested=0;
    glass_rain_init(&g_rain,0,0);
    uint32_t visible=0;uint64_t presented=0;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    fprintf(stderr,"first frame: tiles=%u material_draws=%u completed=%u presented=%u applied=%#x\n",
            test.tiles,test.bodyDraws,test.completed,test.presented,test.admitted);
    assert(test.tiles==1 && !test.bodyDraws && test.admitted==1);
    puts("opaque client offered Glass after completed atlas/handoff");
    test.argb=1; /* The application's next commit after receiving admission. */
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.tiles==1 && test.bodyDraws && test.admitted==1);
    puts("ARGB client now draws the admitted material");
    unsigned reports=test.reports;
    test.rejected=1;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL)<0 && test.reports==reports);
    test.rejected=0;test.failedPresent=1;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL)<0 && test.reports==reports);
    test.failedPresent=0;test.stale=1;test.admitted=0;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.lastMask==1 && test.admitted==0 && g_bodyStats.stale==1);
    test.stale=0;test.wrongGeneration=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted);
    test.wrongGeneration=0;test.occluded=1;
    ctx.overlayBands.count=1;
    ctx.overlayBands.bands[0]=(struct BrookDesktopOverlayBand){CX,CY,CW,CH};
    ctx.overlayOpaque=1;held_source(&ctx.overlay[0],CW*CH*4);
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted && g_bodyStats.atlasRejected==1);
    ctx.overlayBands.count=0;ctx.overlayOpaque=0;test.occluded=0;
    test.disabledAtlas=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted);
    assert(g_bodyStats.requested==5 && g_bodyStats.admitted==2 && g_bodyStats.fallback==3);
    /* A fullscreen direct scanout may bypass composition entirely. Keep an
     * unmatched body query in the scene so an accidental APPLIED is visible. */
    test.direct=1;test.disabledAtlas=0;test.wrongGeneration=1;
    g_nvDirectScanout=1;g_focusSupported=1;
    assert(!setenv("BROOK_RENDER_SELECTIVE_CAPTURE","1",1));
    struct DesktopGpuOffer *offer=&g_gpuChannel.offers[0];
    offer->state=1;offer->buffer=memfd_create("glasstest-offer",MFD_CLOEXEC);
    offer->fence=eventfd(1,EFD_CLOEXEC);assert(offer->buffer>=0 && offer->fence>=0);
    assert(!ftruncate(offer->buffer,W*H*4));
    offer->packet=(struct BrookGpuWindowPacket){.version=BROOK_GPU_WINDOW_WIRE_VERSION_RETAIN,
        .identity={.window=1,.incarnation=7,.commit=100,.device=1,.inode=1},
        .width=W,.height=H,.stride=W,.words=W*H,.fourcc=0x34325258};
    reports=test.reports;unsigned submissions=test.submissions;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.directPresents==1 && test.reports==reports && test.submissions==submissions);
    puts("direct scanout did not submit a quad or report a body admission");
    puts("HOST_NV_BODY_ADMISSION_PASS");
    return 0;
}
