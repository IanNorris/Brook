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
#include "quad_backdrop_reference.h"
#undef ioctl
#undef syscall
#undef main

enum { W=640,H=384,CW=128,CH=96,CX=40,CY=40, CHROME_W=136, CHROME_H=112,
       CHROME_ALLOC=(CHROME_W*CHROME_H*4+4095)&~4095, WIDE=7680,TALL=2160,LARGE_W=3000,LARGE_H=1200,
       HEAD_W=3840 };
enum { GLASS_X=HEAD_W+400, GLASS_Y=600, GLASS_W=1000, GLASS_H=800, GLASS_PICTURE_ROWS=100,
       TASKBAR_H=58, TASKBAR_LEVEL=8, GLASS_LEVEL=8,
       WALLPAPER_LEFT=(int)0xffc00000, WALLPAPER_RIGHT=(int)0xff0000c0, GAME_COLOUR=(int)0xffc00000 };
enum { GAME_WINDOW=1, SIBLING_WINDOW=2, GAME_INCARNATION=7, SIBLING_INCARNATION=9 };
static struct {
    unsigned submissions, completed, presented, reports, admitted, lastMask;
    int argb, rejected, failedPresent, disabledAtlas, wrongIncarnation, stale, occluded;
    unsigned tiles, bodyDraws, directPresents;
    int direct;
    /* The client publishes this many pictures between the body query and the capture. */
    unsigned lateCommits;
    int chrome,chromeError;
    uint64_t chromeKey,chromeExpectedVersion;
    unsigned chromeCaptures,chromeKeeps,chromeChecks,spanChecks;
    int large,largeError;
    uint32_t largeX,largeY,largeW,largeH;
    uint64_t largeGeneration,expectedArea;
    unsigned expectedRegions,largeCaptures,largeKeeps;
    /* Two heads: a GPU window fullscreen on head 0 (light present) and an
     * ordinary large CPU window on head 1. */
    int light;
    uint64_t siblingGeneration;
    unsigned headCopies,siblingPresents;
    struct BrookGpuNvRect siblingRect;
    /* Glass on head 1 beside the game: the taskbar and a window's Glass body. */
    struct {
        int on,game;                /* game: its window is on screen, fullscreen on head 0 */
        int windowX,windowBelow;    /* windowBelow: the game is above the window */
        unsigned composed;          /* presents of the whole desktop */
        unsigned directPresents,siblingErrors;
        int siblingErrno;
        uint64_t offer,previousOffer;
        unsigned copiesAtSubmit,directAtSubmit;
        uint32_t taskbar,windowGlassLeft,windowGlassRight,windowPicture; /* reference pixels of the last draw */
    } glass;
} test;
enum { BODY_GENERATION=3, BODY_INCARNATION=7 };
static struct BrookDesktopBody body(void)
{
    return (struct BrookDesktopBody){.window=1,.flags=BROOK_GLASS_BODY_MATERIAL,
        .incarnation=test.wrongIncarnation?BODY_INCARNATION+1:BODY_INCARNATION,.generation=BODY_GENERATION,.requestRevision=11,.x=CX,.y=CY,.width=CW,.height=CH};
}
static struct BrookDesktopBody glass_body(void)
{
    return (struct BrookDesktopBody){.window=SIBLING_WINDOW,.flags=BROOK_GLASS_BODY_MATERIAL,
        .incarnation=SIBLING_INCARNATION,.generation=test.siblingGeneration,.requestRevision=1,
        .x=test.glass.windowX,.y=GLASS_Y,.width=GLASS_W,.height=GLASS_H};
}
static void layer_query(struct BrookDesktopLayers *l)
{
    if(test.glass.on){
        const struct BrookDesktopLayer game={.incarnation=GAME_INCARNATION,.generation=1,
            .bytes=(uint64_t)HEAD_W*TALL*4,.window=GAME_WINDOW,.width=HEAD_W,.height=TALL,.stride=HEAD_W,
            .clientWidth=HEAD_W,.clientHeight=TALL,.upscale=1};
        const struct BrookDesktopLayer window={.incarnation=SIBLING_INCARNATION,.generation=test.siblingGeneration,
            .bytes=(uint64_t)GLASS_W*GLASS_H*4,.window=SIBLING_WINDOW,.width=GLASS_W,.height=GLASS_H,.stride=GLASS_W,
            .clientWidth=GLASS_W,.clientHeight=GLASS_H,.clientX=test.glass.windowX,.clientY=GLASS_Y,.upscale=1};
        l->reserved=19|BROOK_DESKTOP_BODY_PRESENT;l->count=0;
        if(test.glass.game && !test.glass.windowBelow)l->layers[l->count++]=game;
        l->layers[l->count++]=window;
        if(test.glass.game && test.glass.windowBelow)l->layers[l->count++]=game;
        return;
    }
    if(test.light){
        l->count=2;l->reserved=0;
        l->layers[0]=(struct BrookDesktopLayer){.incarnation=GAME_INCARNATION,.generation=1,
            .bytes=(uint64_t)HEAD_W*TALL*4,.window=GAME_WINDOW,.width=HEAD_W,.height=TALL,.stride=HEAD_W,
            .clientWidth=HEAD_W,.clientHeight=TALL,.upscale=1};
        l->layers[1]=(struct BrookDesktopLayer){.incarnation=SIBLING_INCARNATION,.generation=test.siblingGeneration,
            .bytes=(uint64_t)LARGE_W*LARGE_H*4,.window=SIBLING_WINDOW,.width=LARGE_W,.height=LARGE_H,.stride=LARGE_W,
            .clientWidth=LARGE_W,.clientHeight=LARGE_H,.clientX=HEAD_W+100,.clientY=100,.upscale=1,
            .flags=BROOK_DESKTOP_LAYER_LEGACY_OPAQUE};
        return;
    }
    l->count=1;l->reserved=19|BROOK_DESKTOP_BODY_PRESENT;
    if(test.large){
        l->reserved=19;l->layers[0]=(struct BrookDesktopLayer){.incarnation=7,.generation=test.largeGeneration,
            .bytes=(uint64_t)test.largeW*test.largeH*4,.window=1,.width=test.largeW,.height=test.largeH,
            .stride=test.largeW,.clientWidth=test.largeW,.clientHeight=test.largeH,
            .clientX=test.largeX,.clientY=test.largeY,.upscale=1,.flags=BROOK_DESKTOP_LAYER_LEGACY_OPAQUE};
        return;
    }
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
            if(test.glass.on){b->tint=0xff000000;b->bodies[0]=glass_body();}
            return 0;}
        case BROOK_DESKTOP_RENDERER_CAPS:return a[4]&BROOK_DESKTOP_CAP_KNOWN;
        case BROOK_DESKTOP_BODIES_APPLIED:{
            const struct BrookDesktopBodies *b=(void*)l;
            if(test.glass.on){test.reports=test.presented;return 0;}
            struct BrookDesktopBody expected=body();
            /* The kernel compares the report with what the window shows now. */
            expected.generation+=test.lateCommits;
            assert(test.presented>test.reports && b->count==1 && b->scene==19);
            ++test.reports;test.lastMask=b->admitted;
            if(test.stale)return errno=EAGAIN,-1;
            assert(!memcmp(&b->bodies[0],&expected,sizeof(expected)));
            test.admitted=b->admitted;return 0;}
        case BROOK_DESKTOP_FOCUS_QUERY:
            if(test.light){*(struct BrookDesktopFocus*)l=(struct BrookDesktopFocus){
                .version=BROOK_DESKTOP_FOCUS_VERSION,.window=GAME_WINDOW,.incarnation=GAME_INCARNATION,
                .state=(test.glass.on && !test.glass.game?0:BROOK_WINDOW_STATE_FULLSCREEN)|BROOK_WINDOW_STATE_VISIBLE,
                .policy=BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT};return 0;}
            assert(test.direct);*(struct BrookDesktopFocus*)l=(struct BrookDesktopFocus){
                .version=BROOK_DESKTOP_FOCUS_VERSION,.window=1,.incarnation=7,.state=BROOK_WINDOW_STATE_FULLSCREEN};return 0;
        case BROOK_DESKTOP_SURFACES_QUERY:((struct BrookDesktopSurfaces*)l)->count=0;return 0;
        case BROOK_DESKTOP_BACKDROP_QUERY:
            if(test.large){l->count=1;l->layers[0]=(struct BrookDesktopLayer){.incarnation=5,.generation=2,
                .bytes=WIDE*TALL*4,.width=WIDE,.height=TALL,.stride=WIDE};return 0;}
            l->count=1;l->layers[0]=(struct BrookDesktopLayer){.incarnation=5,.generation=2,
                .bytes=W*H*4,.width=W,.height=H,.stride=W};return 0;
        case BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE:
            assert(test.direct && a[3]==1);return 0;
        case BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP:
            if(test.light){
                const struct BrookDesktopLayers old=*l;
                layer_query(l);
                for(unsigned i=0;i<l->count;++i){
                    struct BrookDesktopLayer *c=&l->layers[i];
                    c->pixels=old.layers[i].pixels;c->capacity=old.layers[i].capacity;
                    assert(c->pixels && c->capacity>=c->bytes);
                    if((a[4]&(1<<i)) && old.layers[i].generation==c->generation)c->flags|=BROOK_DESKTOP_LAYER_KEPT;
                    else ((uint32_t*)(uintptr_t)c->pixels)[0]=0xff000000u|(uint32_t)c->generation;
                    /* The Glass window: an opaque picture strip, clear below it. */
                    if(test.glass.on && c->window==SIBLING_WINDOW && !(c->flags&BROOK_DESKTOP_LAYER_KEPT))
                        for(unsigned k=0;k<GLASS_W*GLASS_H;++k)
                            ((uint32_t*)(uintptr_t)c->pixels)[k]=k<GLASS_W*GLASS_PICTURE_ROWS?0xff000000u|(uint32_t)c->generation:0;
                }
                return 0;
            }
            assert(test.large && a[3]==0);
            /* The mock follows the public keep request's generation and
             * checked dimensions. Copy only into the owned fixture buffer. */
            {const struct BrookDesktopLayer old=l->layers[0];
             layer_query(l);
             struct BrookDesktopLayer *c=&l->layers[0];
             c->pixels=old.pixels;c->capacity=old.capacity;
             assert(c->pixels && c->capacity>=c->bytes);
             if((a[4]&1) && old.generation==c->generation && old.width==c->width &&
                old.height==c->height && old.stride==c->stride && old.bytes==c->bytes){
                 c->flags|=BROOK_DESKTOP_LAYER_KEPT;++test.largeKeeps;return 0;
             }
             ((uint32_t*)(uintptr_t)c->pixels)[0]=0xff000000u|(uint32_t)test.largeGeneration;
             if(test.largeError)return errno=EIO,-1;
             ++test.largeCaptures;return 0;}
        case BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED:{
            assert(l->count==1 && l->layers[0].pixels && l->layers[0].capacity>=CW*CH*4);
            uint32_t *pixels=(void*)(uintptr_t)l->layers[0].pixels;
            for(unsigned i=0;i<CW*CH;++i)pixels[i]=test.argb?0:0xffaabbcc;
            l->layers[0].generation+=test.lateCommits;
            return 0;}
        case BROOK_DESKTOP_CHROME_QUERY:
        case BROOK_DESKTOP_CHROME_TRACKED_CAPTURE:
        case BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS:
        case BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED:{
            if(!test.chrome){l->count=1;l->layers[0].bytes=0;return 0;}
            struct BrookDesktopLayer *c=&l->layers[0];
            const uintptr_t pixels=c->pixels;const uint64_t capacity=c->capacity;
            l->count=1;*c=(struct BrookDesktopLayer){.window=1,.incarnation=7,
                .bytes=CHROME_W*CHROME_H*4,.width=CHROME_W,.height=CHROME_H,.stride=CHROME_W,
                .clientX=CX-4,.clientY=CY-12,.pixels=pixels,.capacity=capacity};
            if(a[0]==BROOK_DESKTOP_CHROME_QUERY)return 0;
            assert(pixels && capacity>=c->bytes);
            uint32_t *map=(void*)pixels;
            if(a[0]==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS){
                for(unsigned y=12;y<12+CH;++y)for(unsigned x=4;x<4+CW;++x)assert(!map[y*CHROME_W+x]);
                ++test.spanChecks;
            }
            map[0]=0xff000000u|(uint32_t)test.chromeKey;
            if(test.chromeError)return errno=EIO,-1; /* partial capture */
            l->reserved=test.chromeKey;++test.chromeCaptures;return 0;}
        case BROOK_DESKTOP_CHROME_TRACKED_KEEP:
            assert(test.chrome);
            if(l->reserved!=test.chromeKey)return errno=EAGAIN,-1;
            ++test.chromeKeeps;return 0;
        default:break;
        }
    }else if(number==BROOK_SYS_DESKTOP_OVERLAY){
        if(a[0]==BROOK_DESKTOP_OVERLAY_GENERATION)return 1;
        if(a[0]==BROOK_DESKTOP_OVERLAY_CURSOR){
            memset((void*)a[2],0,(size_t)a[3]);return 0;
        }
    }else if(number==BROOK_SYS_WM_GET_OUTPUTS && test.large){
        struct brook_outputs_header *header=(void*)a[0];
        struct brook_output_desc *out=(void*)a[1];
        header->count=2;header->generation=1;
        for(unsigned i=0;i<2;++i)out[i]=(struct brook_output_desc){.id=i,.flags=BROOK_OUTPUT_ENABLED|BROOK_OUTPUT_CONNECTED,
            .x=i*3840,.width=3840,.height=TALL};
        return 2;
    }else if(number==BROOK_SYS_WM_GET_OUTPUTS && test.direct){
        struct brook_outputs_header *header=(void*)a[0];
        struct brook_output_desc *out=(void*)a[1];
        header->count=1;header->generation=1;
        *out=(struct brook_output_desc){.id=0,.flags=BROOK_OUTPUT_ENABLED|BROOK_OUTPUT_CONNECTED,.width=W,.height=H};
        return 1;
    }else if(number==BROOK_SYS_GPU_WINDOW_VALIDATE && (test.direct || test.light)){
        assert(a[1]==1 && a[2]==7);return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.direct && a[0]==BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT){
        const struct BrookGpuNvDirectPresent *p=(void*)a[1];
        assert(test.direct && p->head.copy.width==W && p->head.copy.height==H);
        ++test.directPresents;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.light && a[0]==BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY){
        const struct BrookGpuNvFullscreenHeadCopy *copy=(void*)a[1];
        assert(copy->output==0 && copy->baseline && copy->copy.window==GAME_WINDOW);
        ++test.headCopies;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.glass.on && a[0]==BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT){
        const struct BrookGpuNvDirectPresent *direct=(void*)a[1];
        assert(direct->head.output==0 && direct->offer);
        test.glass.previousOffer=test.glass.offer;test.glass.offer=direct->offer;
        ++test.glass.directPresents;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.glass.on && a[0]==BROOK_GPU_HANDOFF_NV_DIRECT_STATUS){
        /* The newest buffer has reached the screen and older ones are free. */
        struct BrookGpuNvDirectStatus *status=(void*)a[1];
        *status=(struct BrookGpuNvDirectStatus){0};
        status->heads[0].front=status->heads[0].held[0]=test.glass.offer;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.glass.on && a[0]==BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING){
        const struct BrookGpuNvDirectSibling *sibling=(void*)a[1];
        assert(sibling->output==0 && sibling->offer==test.glass.offer && sibling->regions.count==1 && sibling->regions.base);
        if(test.glass.siblingErrors){--test.glass.siblingErrors;return errno=test.glass.siblingErrno,-1;}
        test.siblingRect=sibling->regions.rects[0];
        ++test.siblingPresents;++test.presented;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.glass.on &&
             (a[0]==BROOK_GPU_HANDOFF_NV_PRESENT || a[0]==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL ||
              a[0]==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS)){
        ++test.glass.composed;++test.presented;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.light && a[0]==BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING){
        const struct BrookGpuNvDirectSibling *sibling=(void*)a[1];
        assert(sibling->output==0 && sibling->window==GAME_WINDOW && !sibling->offer);
        assert(sibling->regions.count==1 && sibling->regions.base);
        test.siblingRect=sibling->regions.rects[0];
        ++test.siblingPresents;++test.presented;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && test.large &&
             (a[0]==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL || a[0]==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS)){
        const struct BrookGpuNvRegionalPresent *p=(void*)a[1];
        assert(p->frame.width==WIDE && p->frame.height==TALL && test.completed>test.presented);
        if(a[0]==BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS){
            const struct BrookGpuNvRegionalRectsPresent *r=(void*)p;
            assert(r->count==test.expectedRegions && r->base);
            uint64_t area=0;for(unsigned i=0;i<r->count;++i)area+=(uint64_t)r->rects[i].width*r->rects[i].height;
            assert(area==test.expectedArea);
        }else assert(test.expectedRegions==1 && (uint64_t)p->width*p->height==test.expectedArea);
        if(test.failedPresent)return errno=EIO,-1;
        ++test.presented;return 0;
    }else if(number==BROOK_SYS_GPU_HANDOFF_CTL && a[0]==BROOK_GPU_HANDOFF_NV_PRESENT){
        const struct BrookGpuNvPresent *p=(void*)a[1];
        assert(p->width==(test.large?WIDE:W) && p->height==(test.large?TALL:H) && p->display==5 && test.completed>test.presented);
        if(test.failedPresent)return errno=EIO,-1;
        ++test.presented;return 0;
    }
    errno=ENOSYS;return -1;
}
int body_test_ioctl(int fd,unsigned long request,...)
{
    (void)fd;
    va_list ap;va_start(ap,request);void *arg=va_arg(ap,void*);va_end(ap);
    if((test.direct || test.light) && request==DESKTOP_SYNC_IOC_FILE_INFO){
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
/* The blurred backdrop behind a Glass pixel, before the material's tint. */
static uint32_t glass_backdrop_pixel(const struct QuadBackdropRef *reference,const struct QuadBackdrop *glass,int32_t x,int32_t y)
{
    for(unsigned t=0;t<glass->count;++t){
        const struct QuadRect s=glass->tiles[t].screen;
        if(x>=s.x0 && x<s.x1 && y>=s.y0 && y<s.y1)return quad_backdrop_ref_backdrop(reference,glass,t,x,y);
    }
    return 0;
}
/* What the frame shows, from the CPU reference of the real Glass plan. */
static void glass_reference_pixels(const uint32_t *scene,const struct BrookVkQuadSource *sources,size_t count,
                                   const struct QuadBackdrop *glass,const struct QuadRect *holes)
{
    const uint32_t *pixels[BROOK_VK_MAX_LAYERS]={0};
    for(size_t i=0;i<count;++i){
        void *map=mmap(NULL,sources[i].buffer.allocationBytes,PROT_READ,MAP_SHARED,sources[i].buffer.fd,0);
        assert(map!=MAP_FAILED);pixels[i]=map;
    }
    static struct QuadBackdropRef reference;
    assert(quad_backdrop_ref_build(&reference,glass,scene,pixels,holes));
#define PIXEL(x,y) quad_backdrop_reference_pixel(&reference,glass,scene,pixels,(x),(y))
    test.glass.taskbar=glass_backdrop_pixel(&reference,glass,HEAD_W,TALL-TASKBAR_H/2);
    test.glass.windowGlassLeft=glass_backdrop_pixel(&reference,glass,HEAD_W-1,GLASS_Y+GLASS_H/2);
    test.glass.windowGlassRight=glass_backdrop_pixel(&reference,glass,HEAD_W,GLASS_Y+GLASS_H/2);
    test.glass.windowPicture=PIXEL(test.glass.windowX+GLASS_W-1,GLASS_Y);
#undef PIXEL
    quad_backdrop_ref_free(&reference);
    for(size_t i=0;i<count;++i)assert(!munmap((void*)(uintptr_t)pixels[i],sources[i].buffer.allocationBytes));
}
BrookVkResult test_submit(BrookVkQuadPass *p,const uint32_t *scene,size_t words,
    const struct BrookVkQuadSource *sources,size_t count,const struct BrookVkQuadSource *output,
    const struct QuadPlan *plan,const struct QuadBackdrop *glass,const struct QuadRect *holes,
    const struct BrookVkQuadSnapshot *snapshots)
{
    (void)p;(void)words;(void)output;
    ++test.submissions;test.tiles=test.bodyDraws=0;
    if(test.glass.on){
        test.glass.copiesAtSubmit=test.headCopies;test.glass.directAtSubmit=test.glass.directPresents;
        glass_reference_pixels(scene,sources,count,glass,holes);
        return BROOK_VK_PENDING;
    }
    if(test.large){
        assert(plan->regionCount==test.expectedRegions && plan->damagePixels==test.expectedArea);
        assert(!glass->count);
        printf("coarse fixture draw=%llu regions=%u\n",(unsigned long long)plan->damagePixels,plan->regionCount);
        return BROOK_VK_PENDING;
    }
    if(test.chrome){
        unsigned matches=0;
        for(size_t i=0;i<count;++i)if(sources[i].buffer.width==CHROME_W && sources[i].buffer.height==CHROME_H){
            assert(!snapshots[i].pixels && snapshots[i].version==test.chromeExpectedVersion);
            ++matches;++test.chromeChecks;
        }
        assert(matches==1);
    }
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
    assert(test.tiles==!(test.disabledAtlas || test.wrongIncarnation || test.occluded));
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

static int coarse_test(void)
{
    static struct RenderContext ctx;
    static struct QuadPlan plan;
    static struct DesktopTrackState track,displayed;
    static unsigned renderer,quad;
    context_init(&ctx);
    ctx.renderer=(void*)&renderer;ctx.quad=(void*)&quad;ctx.plan=&plan;ctx.track=&track;g_trackDisplayed=&displayed;
    ctx.width=WIDE;ctx.height=TALL;ctx.output=memfd_create("glass-coarse-output",MFD_CLOEXEC);
    ctx.outputBytes=WIDE*TALL*4;assert(ctx.output>=0 && !ftruncate(ctx.output,ctx.outputBytes));
    held_source(&ctx.background,(WIDE*TALL*4+4095)&~4095);
    held_source(&ctx.client[0],(LARGE_W*LARGE_H*4+4095)&~4095);
    ctx.backdropIdentity=(struct BackdropIdentity){5,2,WIDE*TALL*4,WIDE,TALL};
    ctx.overlayGeneration=1;ctx.overlayWidth=WIDE;ctx.overlayHeight=TALL;
    g_gpuChannel.listener=g_gpuChannel.peer=-1;
    g_nvGlass=1;g_trackDamage=1;g_nvRegionalDraw=1;g_nvRegionalRects=1;g_focusSupported=0;
    g_clientKeep=1;g_chromeKeep=0;g_snowRequested=0;g_backdropBlur=0;
    glass_rain_init(&g_rain,0,0);
    test.large=1;test.largeGeneration=1;test.largeW=LARGE_W;test.largeH=LARGE_H;test.largeX=100;test.largeY=100;
    uint32_t visible=0;uint64_t presented=0;
    test.expectedArea=WIDE*TALL;test.expectedRegions=1;
    int rc=render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL);
    if(rc)fprintf(stderr,"coarse first rc=%d errno=%d stage=%s\n",rc,errno,g_failStage);
    assert(!rc && g_trackDisplayed->valid && test.largeCaptures==1);
    unsigned submissions=test.submissions;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL)==2);
    assert(test.submissions==submissions && test.largeKeeps==1);
    test.largeGeneration=2;test.expectedArea=LARGE_W*LARGE_H;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    test.largeX=4000;test.expectedArea=2*LARGE_W*LARGE_H;test.expectedRegions=2;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    test.largeW=2800;test.largeH=1100;test.largeGeneration=3;
    test.expectedArea=LARGE_W*LARGE_H;test.expectedRegions=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    assert(!munmap(ctx.client[0].map,ctx.client[0].size) && !close(ctx.client[0].fd));
    held_source(&ctx.client[0],(test.largeW*test.largeH*4+4095)&~4095);ctx.client[0].serial=2;
    test.expectedArea=test.largeW*test.largeH;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    test.largeError=1;test.largeGeneration=4;submissions=test.submissions;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL)<0 && test.submissions==submissions);
    test.largeError=0;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    test.failedPresent=1;test.largeGeneration=5;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL)<0 && !ctx.nvOutputReady);
    test.failedPresent=0;test.expectedArea=WIDE*TALL;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    g_trackDisplayed->valid=0;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    ctx.client[0].snapshotVersion=UINT64_MAX-1;test.largeGeneration=6;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    assert(!g_trackDisplayed->valid && !source_snapshot_version(&ctx.client[0]));
    ctx.client[0].serial=0;ctx.client[0].snapshotVersion=1;test.largeGeneration=7;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    assert(!g_trackDisplayed->valid);
    ctx.client[0].serial=3;g_nvRegionalDraw=0;test.largeGeneration=8;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL));
    puts("HOST_NV_COARSE_DAMAGE_PASS changed, kept, moved, resized, rebind, failed copy/present, invalid baseline, unknown identity/version, nonregional");
    return 0;
}
/* The game commits a new GPU buffer. */
static void light_game_commit(uint64_t commit)
{
    struct DesktopGpuOffer *offer=NULL;
    for(unsigned i=0;i<DESKTOP_GPU_OFFERS && !offer;++i)if(!g_gpuChannel.offers[i].state)offer=&g_gpuChannel.offers[i];
    assert(offer);
    static int picture=-1;
    if(picture<0){
        picture=memfd_create("light-offer",MFD_CLOEXEC);
        assert(picture>=0 && !ftruncate(picture,HEAD_W*TALL*4));
        uint32_t *map=mmap(NULL,HEAD_W*TALL*4,PROT_READ|PROT_WRITE,MAP_SHARED,picture,0);
        assert(map!=MAP_FAILED);
        for(unsigned i=0;i<HEAD_W*TALL;++i)map[i]=(uint32_t)GAME_COLOUR;
        assert(!munmap(map,HEAD_W*TALL*4));
    }
    offer->state=1;offer->buffer=dup(picture);
    offer->fence=eventfd(1,EFD_CLOEXEC);assert(offer->buffer>=0 && offer->fence>=0);
    offer->packet=(struct BrookGpuWindowPacket){.version=BROOK_GPU_WINDOW_WIRE_VERSION_RETAIN,
        .identity={.window=GAME_WINDOW,.incarnation=GAME_INCARNATION,.commit=commit,.device=1,.inode=commit},
        .width=HEAD_W,.height=TALL,.stride=HEAD_W,.words=HEAD_W*TALL,.fourcc=0x34325258};
}
static void light_expect_sibling(unsigned presents,unsigned copies)
{
    if(test.siblingPresents!=presents || test.headCopies!=copies)
        fprintf(stderr,"light present: sibling presents %u (expected %u), head copies %u (expected %u)\n",
                test.siblingPresents,presents,test.headCopies,copies);
    assert(test.siblingPresents==presents && test.headCopies==copies);
}
/* RTX, 23 Dec 2026: with a GPU window fullscreen on head 0, the last change of
 * a large window on head 1 was never drawn when it arrived in the same frame
 * as a game commit. */
static int light_sibling_test(void)
{
    static struct RenderContext ctx;
    static struct QuadPlan plan;
    static struct DesktopTrackState track,displayed;
    static unsigned renderer,quad;
    context_init(&ctx);
    ctx.renderer=(void*)&renderer;ctx.quad=(void*)&quad;ctx.plan=&plan;ctx.track=&track;g_trackDisplayed=&displayed;
    ctx.width=WIDE;ctx.height=TALL;ctx.output=memfd_create("light-output",MFD_CLOEXEC);
    ctx.outputBytes=WIDE*TALL*4;assert(ctx.output>=0 && !ftruncate(ctx.output,ctx.outputBytes));
    held_source(&ctx.background,(WIDE*TALL*4+4095)&~4095);
    held_source(&ctx.client[0],(HEAD_W*TALL*4+4095)&~4095);
    held_source(&ctx.client[1],(LARGE_W*LARGE_H*4+4095)&~4095);ctx.client[1].serial=2;
    ctx.backdropIdentity=(struct BackdropIdentity){5,2,WIDE*TALL*4,WIDE,TALL};
    ctx.overlayGeneration=1;ctx.overlayWidth=WIDE;ctx.overlayHeight=TALL;
    g_gpuChannel.listener=g_gpuChannel.peer=-1;
    g_nvGlass=1;g_trackDamage=1;g_nvRegionalDraw=1;g_nvRegionalRects=1;g_focusSupported=1;
    g_clientKeep=1;g_chromeKeep=0;g_snowRequested=0;g_backdropBlur=0;
    glass_rain_init(&g_rain,0,0);
    test.large=test.light=1;
    const uint64_t windowArea=(uint64_t)LARGE_W*LARGE_H;
    uint32_t visible=0;uint64_t presented=0;
#define LIGHT_FRAME() render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL)
    /* The first frame has no baseline: the whole desktop is composed. */
    uint64_t commit=100;
    light_game_commit(commit);test.siblingGeneration=1;
    test.expectedArea=(uint64_t)WIDE*TALL;test.expectedRegions=1;
    assert(!LIGHT_FRAME() && g_trackDisplayed->valid);
    light_expect_sibling(0,0);
    /* Only the game changed: its head is copied and nothing is composed. */
    unsigned submissions=test.submissions;
    light_game_commit(++commit);
    assert(!LIGHT_FRAME() && test.submissions==submissions);
    light_expect_sibling(0,1);
    /* The window on head 1 changed in the same frame as a game commit. */
    test.expectedArea=windowArea;
    light_game_commit(++commit);test.siblingGeneration=2;
    assert(!LIGHT_FRAME());
    light_expect_sibling(1,2);
    assert(test.siblingRect.x==HEAD_W+100 && test.siblingRect.y==100 &&
           test.siblingRect.width==LARGE_W && test.siblingRect.height==LARGE_H);
    /* Nothing changed since: the drawn window is not repeated. */
    submissions=test.submissions;
    assert(LIGHT_FRAME()==2 && test.submissions==submissions);
    light_expect_sibling(1,2);
    /* The window alone changed. */
    test.siblingGeneration=3;
    assert(!LIGHT_FRAME());
    light_expect_sibling(2,3);
#undef LIGHT_FRAME
    puts("HOST_NV_LIGHT_SIBLING_PASS window change drawn with and without a game commit in the same frame");
    return 0;
}
/* Glass beside a fullscreen game (RTX, 23 Dec 2026). Each game picture used to
 * mark the Glass on the other screen as changed, because the taskbar's blur
 * reached over the join. arguments: direct: the game is scanned out from its
 * own buffer; otherwise it is copied. spanning: the window lies across the join. */
enum { GAME_PICTURES=20 };
static int head_glass_test(int direct,int spanning)
{
    static struct RenderContext ctx;
    static struct QuadPlan plan;
    static struct DesktopTrackState track,displayed;
    static unsigned renderer,quad;
    context_init(&ctx);
    ctx.renderer=(void*)&renderer;ctx.quad=(void*)&quad;ctx.plan=&plan;ctx.track=&track;g_trackDisplayed=&displayed;
    ctx.width=WIDE;ctx.height=TALL;ctx.output=memfd_create("head-glass-output",MFD_CLOEXEC);
    ctx.outputBytes=WIDE*TALL*4;assert(ctx.output>=0 && !ftruncate(ctx.output,ctx.outputBytes));
    held_source(&ctx.background,(WIDE*TALL*4+4095)&~4095);
    for(unsigned y=0;y<TALL;++y)for(unsigned x=0;x<WIDE;++x)
        ((uint32_t*)ctx.background.map)[y*WIDE+x]=(uint32_t)(x<HEAD_W?WALLPAPER_LEFT:WALLPAPER_RIGHT);
    for(unsigned i=0;i<2;++i){
        held_source(&ctx.client[i],(HEAD_W*TALL*4+4095)&~4095);ctx.client[i].serial=i+1;
        held_source(&ctx.body[i],4096);
    }
    ctx.backdropIdentity=(struct BackdropIdentity){5,2,WIDE*TALL*4,WIDE,TALL};
    /* The taskbar of head 1, clear so that only its Glass shows. */
    ctx.overlayGeneration=1;ctx.overlayWidth=WIDE;ctx.overlayHeight=TALL;
    ctx.overlayBands.count=1;ctx.overlayBands.bands[0]=(struct BrookDesktopOverlayBand){HEAD_W,TALL-TASKBAR_H,HEAD_W,TASKBAR_H};
    held_source(&ctx.overlay[0],(HEAD_W*TASKBAR_H*4+4095)&~4095);
    for(unsigned i=0;i<HEAD_W*TASKBAR_H;++i)((uint32_t*)ctx.overlay[0].map)[i]=0x01000000u;
    ctx.overlaySurfaces.count=1;ctx.overlaySurfaces.surfaces[0]=(struct BrookDesktopSurface){
        .kind=BROOK_DESKTOP_SURFACE_TASKBAR,.x=HEAD_W,.y=TALL-TASKBAR_H,.width=HEAD_W,.height=TASKBAR_H,
        .material=BROOK_DESKTOP_MATERIAL_GLASS,.level=TASKBAR_LEVEL,.opacity=255};
    g_gpuChannel.listener=g_gpuChannel.peer=-1;
    g_nvGlass=1;g_trackDamage=1;g_nvRegionalDraw=1;g_nvRegionalRects=1;g_focusSupported=1;
    g_clientKeep=1;g_chromeKeep=0;g_snowRequested=0;g_backdropBlur=1;
    glass_rain_init(&g_rain,0,0);
    test.large=test.light=test.glass.on=1;
    test.glass.windowX=spanning?HEAD_W-GLASS_W/2:GLASS_X;test.glass.windowBelow=spanning;
    uint32_t visible=0;uint64_t presented=0,commit=100;
#define GLASS_FRAME() render_frame(-1,&ctx,&visible,&presented,NULL,0,0,1,NULL)
    enum { RED_SHIFT=16, CHANNEL=255 };
#define RED(pixel) ((pixel)>>RED_SHIFT&CHANNEL)
#define BLUE(pixel) ((pixel)&CHANNEL)
    /* The whole desktop without the game: Glass shows only its own screen. */
    test.siblingGeneration=1;
    assert(!GLASS_FRAME() && test.glass.composed==1);
    printf("glass at the join: taskbar %08x, window left %08x right %08x\n",
           test.glass.taskbar,test.glass.windowGlassLeft,test.glass.windowGlassRight);
    assert(!RED(test.glass.taskbar) && BLUE(test.glass.taskbar));
    if(spanning){
        assert(RED(test.glass.windowGlassLeft) && !BLUE(test.glass.windowGlassLeft));
        assert(BLUE(test.glass.windowGlassRight) && !RED(test.glass.windowGlassRight));
    }
    /* The game goes fullscreen on head 0. The first frames settle the baseline. */
    test.glass.game=1;g_nvDirectScanout=direct;
    enum { SETTLE_PICTURES=3 };
    for(unsigned i=0;i<SETTLE_PICTURES;++i){light_game_commit(++commit);assert(!GLASS_FRAME());}
    const unsigned submissions=test.submissions,composed=test.glass.composed;
    unsigned shown=test.headCopies+test.glass.directPresents,siblings=test.siblingPresents;
    for(unsigned i=0;i<GAME_PICTURES;++i){light_game_commit(++commit);assert(!GLASS_FRAME());}
    printf("%s, window %s: %u game pictures shown, %u head 1 draws, %u whole desktop draws\n",
           direct?"direct":"copied",spanning?"across the join":"on head 1",
           test.headCopies+test.glass.directPresents-shown,test.siblingPresents-siblings,test.glass.composed-composed);
    assert(test.headCopies+test.glass.directPresents==shown+GAME_PICTURES);
    assert(test.submissions==submissions && test.siblingPresents==siblings && test.glass.composed==composed);
    /* One real change, in the same frame as a game picture. */
    shown=test.headCopies+test.glass.directPresents;
    light_game_commit(++commit);test.siblingGeneration=2;
    assert(!GLASS_FRAME());
    assert(test.siblingPresents==siblings+1 && test.submissions==submissions+1 && test.glass.composed==composed);
    /* The game's picture was handed over before head 1's draw began. */
    assert(test.glass.copiesAtSubmit+test.glass.directAtSubmit==shown+1);
    const struct BrookGpuNvRect drawn=test.siblingRect;
    const uint32_t windowLeft=spanning?HEAD_W:GLASS_X,windowRight=(uint32_t)test.glass.windowX+GLASS_W;
    assert(drawn.x>=HEAD_W && drawn.x<=windowLeft && drawn.x+drawn.width>=windowRight &&
           drawn.y<=GLASS_Y && drawn.y+drawn.height>=GLASS_Y+GLASS_H);
    assert(test.glass.windowPicture==0xff000002u && !RED(test.glass.taskbar));
    if(spanning)assert(BLUE(test.glass.windowGlassRight) && !RED(test.glass.windowGlassRight));
    for(unsigned i=0;i<GAME_PICTURES;++i){light_game_commit(++commit);assert(!GLASS_FRAME());}
    assert(test.siblingPresents==siblings+1 && test.submissions==submissions+1 && test.glass.composed==composed);
    if(direct){
        /* The display lock was busy twice: the same finished pixels are handed
         * over again, with no second draw and no redraw of the whole desktop. */
        test.glass.siblingErrors=2;test.glass.siblingErrno=EAGAIN;
        light_game_commit(++commit);test.siblingGeneration=3;
        assert(!GLASS_FRAME() && !test.glass.siblingErrors);
        assert(test.siblingPresents==siblings+2 && test.submissions==submissions+2 && test.glass.composed==composed);
        /* A real refusal still costs one draw of the whole desktop. */
        test.glass.siblingErrors=1;test.glass.siblingErrno=EOPNOTSUPP;
        light_game_commit(++commit);test.siblingGeneration=4;
        assert(GLASS_FRAME()==2);
        light_game_commit(++commit);
        assert(!GLASS_FRAME() && test.glass.composed==composed+1 && test.glass.windowPicture==0xff000004u);
    }
#undef GLASS_FRAME
#undef RED
#undef BLUE
    printf("HOST_NV_HEAD_GLASS_PASS %s, window %s\n",direct?"direct":"copied",spanning?"across the join":"on head 1");
    return 0;
}
int main(int argc,char **argv)
{
    setvbuf(stdout,NULL,_IOLBF,0); /* keep the counts when a check aborts */
    if(argc==4 && !strcmp(argv[1],"--head-glass-qa"))
        return head_glass_test(!strcmp(argv[2],"direct"),!strcmp(argv[3],"spanning"));
    if(argc==2 && !strcmp(argv[1],"--light-sibling-qa"))return light_sibling_test();
    if(argc==2 && !strcmp(argv[1],"--coarse-qa"))return coarse_test();
    assert(argc==1);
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
    /* A picture published between the body query and the capture: the glass
     * stays, and the report names the picture this frame shows. */
    test.stale=0;test.lateCommits=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.tiles==1 && test.bodyDraws && test.lastMask==1 && test.admitted==1);
    puts("late client commit keeps the Glass material");
    test.lateCommits=0;test.wrongIncarnation=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted);
    test.wrongIncarnation=0;test.occluded=1;
    ctx.overlayBands.count=1;
    ctx.overlayBands.bands[0]=(struct BrookDesktopOverlayBand){CX,CY,CW,CH};
    ctx.overlayOpaque=1;held_source(&ctx.overlay[0],CW*CH*4);
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted && g_bodyStats.atlasRejected==1);
    ctx.overlayBands.count=0;ctx.overlayOpaque=0;test.occluded=0;
    test.disabledAtlas=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!test.tiles && !test.admitted);
    assert(g_bodyStats.requested==6 && g_bodyStats.admitted==3 && g_bodyStats.fallback==3);
    /* Real render_frame capture/keep path with an owned chrome source. The
     * quad submission double checks the actual version-only snapshot wire. */
    test.chrome=1;test.disabledAtlas=0;test.chromeKey=1;test.chromeExpectedVersion=1;
    /* Start a new fixture phase after the prior deliberate atlas refusal. */
    g_backdropUnavailable=0;g_chromeKeep=1;g_chromeSpanCapture=0;
    held_source(&ctx.chrome[0],CHROME_ALLOC);
    {int rc=render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL);
     if(rc)fprintf(stderr,"chrome capture fixture rc=%d errno=%d stage=%s\n",rc,errno,g_failStage);
     assert(!rc);}
    assert(test.chromeCaptures==1 && test.chromeChecks==1);
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.chromeKeeps==1 && test.chromeCaptures==1 && test.chromeChecks==2);
    test.chromeKey=2;test.chromeExpectedVersion=2;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.chromeCaptures==2 && test.chromeChecks==3);
    test.chromeKey=3;test.chromeError=1;unsigned beforeSubmit=test.submissions;
    assert(render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL)<0);
    assert(test.submissions==beforeSubmit && !ctx.chromeHeld[0].key);
    test.chromeError=0;test.chromeExpectedVersion=3;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.chromeCaptures==3 && test.chromeChecks==4);
    /* Distinct real memfd and source serial. Prior keep identity is invalid. */
    assert(!munmap(ctx.chrome[0].map,ctx.chrome[0].size));
    assert(!close(ctx.chrome[0].fd));
    held_source(&ctx.chrome[0],CHROME_ALLOC);ctx.chrome[0].serial=2;
    test.chromeExpectedVersion=1;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(test.chromeCaptures==4 && test.chromeChecks==5);
    ctx.chrome[0].snapshotVersion=UINT64_MAX-1;
    test.chromeKey=4;test.chromeExpectedVersion=0;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    test.chromeKey=5;
    assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    assert(ctx.chrome[0].snapshotVersion==UINT64_MAX && test.chromeChecks==8);
    puts("HOST_NV_CHROME_SNAPSHOT_PASS capture, keep, change, partial failure, rebind, saturated version");
    /* Unknown allocation identities cannot reuse interior zeroing, even
     * when a replacement has exactly the same geometry and zero serial. */
    g_chromeSpanCapture=1;test.chromeExpectedVersion=1;
    for(unsigned i=0;i<2;++i){
        assert(!munmap(ctx.chrome[0].map,ctx.chrome[0].size) && !close(ctx.chrome[0].fd));
        held_source(&ctx.chrome[0],CHROME_ALLOC);ctx.chrome[0].serial=0;
        ((uint32_t*)ctx.chrome[0].map)[12*CHROME_W+4]=0xff123456u;
        test.chromeKey=6+i;
        assert(!render_frame(-1,&ctx,&visible,&presented,NULL,0,0,0,NULL));
    }
    assert(test.spanChecks==2 && !ctx.chromeHeld[0].key);
    puts("HOST_NV_CHROME_UNKNOWN_SERIAL_PASS same geometry span interiors cleared on both allocations");
    /* The other allocation-serial reuse consumer similarly regenerates
     * its immutable shadow tile on either unknown allocation. */
    static struct QuadBackdrop shadowBlur;
    struct BrookDesktopSurface surface={.shadow=1};
    const struct BrookVkSceneLayer piece={0};
    uint32_t shadowScene[BROOK_VK_SCENE_HEADER+BROOK_VK_LAYER_WORDS];
    struct BrookVkExternalSource shadowSources[1];
    uint64_t shadowKeys[1];
    const size_t shadowBytes=BROOK_CHROME_SHADOW_SIZE*BROOK_CHROME_SHADOW_SIZE*4;
    for(unsigned i=0;i<2;++i){
        struct Source *source=&ctx.shadow[0][0].source;
        if(i)assert(!munmap(source->map,source->size) && !close(source->fd));
        held_source(source,(shadowBytes+4095)&~4095);source->serial=0;
        memset(source->map,0x5a,shadowBytes);
        unsigned count=0;
        assert(!push_shadow(-1,&ctx,0,&surface,&piece,1,shadowScene,&count,shadowSources,&shadowBlur,shadowKeys,0));
        assert(count==1 && !memcmp(source->map,desktop_shadow_tile(&surface),shadowBytes));
    }
    puts("HOST_NV_SHADOW_UNKNOWN_SERIAL_PASS regenerated tile on both allocations");
    test.chrome=0;g_chromeKeep=0;g_chromeSpanCapture=0;
    /* A fullscreen direct scanout may bypass composition entirely. Keep an
     * unmatched body query in the scene so an accidental APPLIED is visible. */
    test.direct=1;test.disabledAtlas=0;test.wrongIncarnation=1;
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
