/* Linux host end-to-end check of brook-desktop-renderer on a real Intel GPU.
 * desktop_renderer.c is compiled in with its Brook system calls routed to a
 * small fake kernel: windows, chrome, wallpaper, a taskbar band and a
 * pointer, the GPU handoff (reserve/observe/present) and output buffers
 * (i915 GEM). A scripted scenario changes the desktop between frames; after
 * every present the fake screen must equal an independent CPU composition
 * (composite.comp semantics) of the state that frame captured. Not run by
 * the nix build (no GPU there). The --client-scanout-qa protocol test
 * below uses fake status, software fences and the real socket channel.
 *
 * The fake handoff follows the kernel's admission rules
 * (intel_bdw_prepare.cpp, desktop_frame_scenes.h): a plain reservation made
 * while another ticket is outstanding is full-only, a dependent reservation
 * needs the last accepted ticket as its baseline, an accepted present adds
 * its writes to every younger ticket's dependencies, which a partial present
 * must cover, and an older ticket never presents after a newer one. Queued
 * presents (BROOK_RENDER_ASYNC_PRESENT, or the default pipelined mode) complete
 * HOST_E2E_PRESENT_DELAY_US after queueing, checked at every fake call, so
 * the next frame is prepared while the previous one "blits".
 *
 * HOST_E2E_DIRECT=1 adds an in-process provider that offers version 2
 * (retained) GPU sources for windows 2 and 3 over the renderer's socket and
 * poisons each buffer as soon as its SAFE arrives, so a source released
 * while any in-flight frame samples it shows up as a screen mismatch.
 * HOST_E2E_OVERLAY_FEEDBACK=1 models the kernel overlay's compositor cadence
 * graph: a capture after any present re-renders it with new content and a
 * new generation. HOST_E2E_STALE_BASE=1 models the kernel refusing partial
 * presents while a window of the last full frame's scene is gone (closed),
 * until a full frame replaces that base scene. HOST_E2E_MIN_IDLE and
 * HOST_E2E_MAX_FAILURES bound idle polls from below and failed presents
 * from above.
 * HOST_E2E_EXPECT_PIPELINE=1 also requires overlapped submissions, no
 * full frame forced by an in-flight frame and no failed presents.
 * Usage: brook-desktop-renderer-host-test [frames]   (env as for the renderer) */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
long fake_syscall(long number,...);
int fake_open(const char *path,int flags,...);
int fake_ioctl(int fd,unsigned long request,...);
#define main renderer_main
#define syscall fake_syscall
#define open fake_open
#define ioctl fake_ioctl
#include "desktop_renderer.c"
#undef main
#undef syscall
#undef open
#undef ioctl
#include "quad_reference.h"

enum {FW=640,FH=384,BAND=32,CURSOR=16,MAXW=4,TICKETS=8,DEPS=32,POOL=16};
struct FakeTicket {long ticket;int fd,fullOnly,depsFull;uint32_t depCount;struct BrookGpuPresentRegion deps[DEPS];uint32_t *expected;int expectedValid;
    /* GPU sources the frame selected, and whether the renderer has observed
     * its completion (OBSERVE follows the composition fence). */
    unsigned samples,observed;struct {uint32_t window;uint64_t commit;} sampled[8];
    unsigned sceneCount;struct {uint32_t window;uint64_t incarnation;} scene[MAXW];};
/* One provider buffer: a GEM object exported as a DMA-BUF. */
struct FakeBuffer {uint32_t handle;int fd;uint64_t bytes;uint32_t *map;int busy;uint32_t window;uint64_t commit;int presented;};
struct FakeWindow {int live;uint32_t window,w,h,stride,opacity,chromeW,chromeH;uint64_t incarnation,generation;
    int32_t x,y;uint32_t *pixels,*chrome;};
static struct {
    struct FakeWindow win[MAXW];unsigned order[MAXW],count;
    uint32_t backdrop[FW*FH],band[FW*BAND],cursor[64*64];
    uint64_t display,backdropGeneration,overlayGeneration,cursorSerial,nextTicket;
    int32_t cursorX,cursorY;int cursorVisible;
    uint32_t screen[FW*FH],expected[FW*FH];int expectedValid;
    unsigned step,presents,partials,failures;uint64_t presentedPixels,presentedPixelsSmall;
    int intel;struct FakeTicket tickets[TICKETS];
    uint64_t lastPresented;unsigned outstanding,maxOutstanding,overlapReserves,fullOnlyReserves,dependentReserves,staleReserves;
    unsigned fulls,rejected;
    unsigned chromeKeeps,chromeKeepMisses,chromeCaptures,chromeSpanCaptures,surfaceQueries;
    unsigned panelShadow, panelStep;
    int oldSurfaces; /* HOST_E2E_OLD_KERNEL_NO_SURFACES: layers ops 16/17/18 refused */
    unsigned capsReports;long capsRequested; /* layers op 18 (stage 1.5) */
    unsigned clientKeeps,clientKeepMisses,clientCaptures,noClientKeep;unsigned long long clientBytes;
    struct {long ticket;int state,full;struct BrookGpuPresentRegions regions;struct BrookGpuPresentFrame frame;uint64_t readyNs;long result;} queue;
    unsigned queued;uint64_t presentDelayNs;
    /* Provider (HOST_E2E_DIRECT). visible: the newest offer of each window
     * the renderer has received by this frame's query. */
    int direct,peer;char socketPath[108];struct FakeBuffer pool[POOL];uint64_t nextCommit;
    struct {uint64_t sent,visible;int sentBuffer,visibleBuffer;uint32_t *pixels[2],*over[2];int hasOver[2];} offer[MAXW+1];
    int layers;unsigned layeredOffers;
    unsigned offers,safes,presentedReplies,badReplies,poisoned,earlySafes;
    int overlayFeedback,staleBase,lateClose,game,gameScaled;unsigned gameOver;uint64_t overlayRenderedNs;unsigned overlayBumps,baseCount,staleBaseRejects;
    struct {uint32_t window;uint64_t incarnation;} base[MAXW];
} K;
static uint32_t rng=0x2545f491u;
static uint32_t next(void){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return rng;}
static uint32_t pick(uint32_t n){return n?next()%n:0;}

/* Title bar 10 rows, 2-pixel borders; transparent interior (all zero). */
static void chrome_draw(struct FakeWindow *w,uint32_t salt){
    for(uint32_t y=0;y<w->chromeH;++y)for(uint32_t x=0;x<w->chromeW;++x){
        const int interior=x>=2 && x<2+w->w && y>=10 && y<10+w->h;
        w->chrome[y*w->chromeW+x]=interior?0:0xff000000u|((x*7+y*13+salt)&0xffffffu);}
}
static void window_open(unsigned slot,uint32_t id,int32_t x,int32_t y,uint32_t width,uint32_t height,int translucent){
    struct FakeWindow *w=&K.win[slot];
    *w=(struct FakeWindow){1,id,width,height,width+(width&1),255,width+4,height+12,(uint64_t)100+id+K.step,1,x,y,NULL,NULL};
    w->pixels=calloc((size_t)w->stride*height,4);w->chrome=calloc((size_t)w->chromeW*w->chromeH,4);
    for(uint32_t i=0;i<w->stride*height;++i)w->pixels[i]=(translucent && (i&3)?(next()&0xff000000u):0xff000000u)|(next()&0xffffffu);
    chrome_draw(w,id);K.order[K.count++]=slot;
}
static void window_close(unsigned slot){
    unsigned n=0;for(unsigned i=0;i<K.count;++i)if(K.order[i]!=slot)K.order[n++]=K.order[i];
    const uint32_t id=K.win[slot].window;
    if(id<=MAXW){K.offer[id].sent=K.offer[id].visible=0;}
    K.count=n;free(K.win[slot].pixels);free(K.win[slot].chrome);K.win[slot].live=0;
}
static struct FakeWindow *window_by_id(uint32_t id){
    for(unsigned i=0;i<K.count;++i)if(K.win[K.order[i]].window==id)return &K.win[K.order[i]];
    return NULL;
}
/* The kernel's surface record of a fake window (layers op 16): an opaque
 * frame with a window shadow, inactive alpha on even window ids. */
static struct BrookDesktopSurface fake_surface(const struct FakeWindow *w){
    struct BrookDesktopSurface s;memset(&s,0,sizeof(s));
    s.kind=BROOK_DESKTOP_SURFACE_FRAME;s.window=w->window;s.incarnation=w->incarnation;s.key=1;
    s.x=w->x-2;s.y=w->y-10;s.width=w->chromeW;s.height=w->chromeH;
    s.clientX=w->x;s.clientY=w->y;s.clientWidth=w->w;s.clientHeight=w->h;
    s.material=BROOK_DESKTOP_MATERIAL_OPAQUE;s.opacity=w->opacity;s.flags=BROOK_DESKTOP_SURFACE_OPAQUE;
    s.shadow=w->window==1?BROOK_DESKTOP_SHADOW_WINDOW:w->window&1?
        BROOK_DESKTOP_SHADOW_WINDOW_ACTIVE:BROOK_DESKTOP_SHADOW_WINDOW_INACTIVE;
    if(!(w->window&1))s.flags|=BROOK_DESKTOP_SURFACE_LIGHT_SHADOW;
    s.shadowAlpha=(w->window&1)?255:180;s.shadowSpread=6;s.shadowCorner=10;
    return s;
}
static struct BrookDesktopSurface fake_panel(void){
    return (struct BrookDesktopSurface){.kind=BROOK_DESKTOP_SURFACE_VOLUME_POPUP,.material=BROOK_DESKTOP_MATERIAL_GLASS,
        .x=(int32_t)(FW-180-K.panelStep*32),.y=FH-BAND,.width=160,.height=32,.opacity=220,
        .shadow=BROOK_DESKTOP_SHADOW_PANEL,.shadowAlpha=255,.shadowSpread=12,.shadowCorner=18};
}
static void reference(void){
    uint32_t scene[BROOK_VK_SCENE_HEADER+64*BROOK_VK_LAYER_WORDS]={FW,FH,0,0};const uint32_t *src[64];unsigned n=0;
#define LAYER(p,...) do{const struct BrookVkSceneLayer l={__VA_ARGS__};memcpy(scene+BROOK_VK_SCENE_HEADER+n*BROOK_VK_LAYER_WORDS,&l,sizeof(l));src[n++]=(p);}while(0)
    LAYER(K.backdrop,0,FW,FW,FH,0,0,FW,FH,0,0,FW,FH,0,0,FW,FH,255);
    for(unsigned i=0;i<K.count;++i){const struct FakeWindow *w=&K.win[K.order[i]];
        if(!K.oldSurfaces){const struct BrookDesktopSurface record=fake_surface(w);struct BrookVkSceneLayer pieces[8];
            const unsigned count=desktop_surface_shadow_layers(&record,FW,FH,pieces);
            for(unsigned k=0;k<count;++k){memcpy(scene+BROOK_VK_SCENE_HEADER+n*BROOK_VK_LAYER_WORDS,&pieces[k],sizeof(pieces[k]));src[n++]=desktop_shadow_tile(&record);}}
        if(w->window<=MAXW && K.offer[w->window].visible && K.gameScaled && w->window==2){
            /* HOST_E2E_GAME_SCALED: a half-size buffer drawn 2x (one-layer
             * version 3 offer), clipped to the client rectangle. */
            int32_t cx0=w->x<0?0:w->x,cy0=w->y<0?0:w->y,cx1=w->x+(int32_t)w->w,cy1=w->y+(int32_t)w->h;
            if(cx1>FW)cx1=FW;
            if(cy1>FH)cy1=FH;
            if(cx1<cx0)cx1=cx0;
            if(cy1<cy0)cy1=cy0;
            LAYER(K.offer[w->window].pixels[1],0,w->w/2,w->w/2,w->h/2,0,0,w->w/2,w->h/2,w->x,w->y,w->w,w->h,
                  cx0,cy0,(uint32_t)(cx1-cx0),(uint32_t)(cy1-cy0),w->opacity|BROOK_VK_STRAIGHT_ALPHA|BROOK_VK_OPAQUE_SOURCE);}
        else if(w->window<=MAXW && K.offer[w->window].visible)
        {LAYER(K.offer[w->window].pixels[1],0,w->w,w->w,w->h,0,0,w->w,w->h,w->x,w->y,w->w,w->h,0,0,FW,FH,
                  w->opacity|BROOK_VK_STRAIGHT_ALPHA|BROOK_VK_OPAQUE_SOURCE);
            /* Layered offer: a quarter-size opaque buffer drawn at 2x inside
             * the window, clipped to its client rectangle. */
            if(K.offer[w->window].hasOver[1]){
                int32_t cx0=w->x<0?0:w->x,cy0=w->y<0?0:w->y,cx1=w->x+(int32_t)w->w,cy1=w->y+(int32_t)w->h;
                if(cx1>FW)cx1=FW;
                if(cy1>FH)cy1=FH;
                if(cx1<cx0)cx1=cx0;
                if(cy1<cy0)cy1=cy0;
                LAYER(K.offer[w->window].over[1],0,w->w/4,w->w/4,w->h/4,0,0,w->w/4,w->h/4,w->x+(int32_t)(w->w/8),w->y+(int32_t)(w->h/8),
                      (w->w/4)*2,(w->h/4)*2,cx0,cy0,(uint32_t)(cx1-cx0),(uint32_t)(cy1-cy0),w->opacity|BROOK_VK_STRAIGHT_ALPHA|BROOK_VK_OPAQUE_SOURCE);}}
        else LAYER(w->pixels,0,w->stride,w->w,w->h,0,0,w->w,w->h,w->x,w->y,w->w,w->h,0,0,FW,FH,w->opacity|BROOK_VK_STRAIGHT_ALPHA);
        LAYER(w->chrome,0,w->chromeW,w->chromeW,w->chromeH,0,0,w->chromeW,w->chromeH,w->x-2,w->y-10,w->chromeW,w->chromeH,0,0,FW,FH,
              w->opacity|BROOK_VK_STRAIGHT_ALPHA);}
    if(K.panelStep){
        const struct BrookDesktopSurface panel=fake_panel();
        struct BrookVkSceneLayer pieces[DESKTOP_SHADOW_PIECES];
        const unsigned count=desktop_surface_shadow_layers(&panel,FW,FH,pieces);
        for(unsigned k=0;k<count;++k){
            memcpy(scene+BROOK_VK_SCENE_HEADER+n*BROOK_VK_LAYER_WORDS,&pieces[k],sizeof(pieces[k]));
            src[n++]=desktop_shadow_tile(&panel);
        }
    }
    LAYER(K.band,0,FW,FW,BAND,0,0,FW,BAND,0,FH-BAND,FW,BAND,0,0,FW,FH,255|BROOK_VK_STRAIGHT_ALPHA);
    if(K.cursorVisible)LAYER(K.cursor,0,64,CURSOR,CURSOR,0,0,CURSOR,CURSOR,K.cursorX,K.cursorY,CURSOR,CURSOR,0,0,FW,FH,255|BROOK_VK_STRAIGHT_ALPHA);
#undef LAYER
    scene[2]=n;
    for(uint32_t y=0;y<FH;++y)for(uint32_t x=0;x<FW;++x)K.expected[y*FW+x]=quad_reference_pixel(scene,src,x,y);
    K.expectedValid=1;
}
/* ---- In-process provider of retained GPU sources (HOST_E2E_DIRECT). ---- */
static uint64_t now_ns(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000ull+(uint64_t)t.tv_nsec;}
static void provider_connect(void){
    if(!K.direct || K.peer>=0)return;
    int fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);if(fd<0)return;
    struct sockaddr_un addr={.sun_family=AF_UNIX};memcpy(addr.sun_path,K.socketPath,strlen(K.socketPath)+1);
    if(connect(fd,(struct sockaddr *)&addr,sizeof(addr))){close(fd);return;}
    K.peer=fd;
}
static struct FakeBuffer *pool_get(uint64_t bytes){
    for(unsigned i=0;i<POOL;++i){struct FakeBuffer *b=&K.pool[i];if(b->handle && !b->busy && b->bytes==bytes)return b;}
    for(unsigned i=0;i<POOL;++i){struct FakeBuffer *b=&K.pool[i];if(b->handle)continue;
        struct create c={bytes,0,0};if(ioctl(K.intel,IOC(0x5b,sizeof(c)),&c))return NULL;
        struct map_offset m={c.handle,0,0,2,0};if(ioctl(K.intel,IOC(0x64,sizeof(m)),&m))return NULL;
        void *map=mmap(NULL,c.size,PROT_READ|PROT_WRITE,MAP_SHARED,K.intel,(off_t)m.offset);if(map==MAP_FAILED)return NULL;
        struct prime pr={c.handle,O_CLOEXEC|O_RDWR,-1};if(ioctl(K.intel,IOC(0x2d,sizeof(pr)),&pr))return NULL;
        *b=(struct FakeBuffer){c.handle,pr.fd,c.size,map,0,0,0,0};return b;}
    return NULL;
}
struct dma_buf_export_sync_file_wire {uint32_t flags;int32_t fd;};
static void provider_drain(void){
    if(K.peer<0)return;
    for(;;){struct BrookGpuWindowPacket p;int fds[2];const int got=brook_gpu_window_receive(K.peer,&p,fds);
        if(got<=0)return;
        struct FakeBuffer *b=NULL;struct FakeBuffer *group[2]={0};unsigned members=0;
        for(unsigned i=0;i<POOL;++i)if(K.pool[i].busy && K.pool[i].window==p.identity.window && K.pool[i].commit==p.identity.commit){
            b=&K.pool[i];if(members<2)group[members++]=b;}
        const uint32_t expect=K.layers?BROOK_GPU_WINDOW_WIRE_VERSION_LAYERS:BROOK_GPU_WINDOW_WIRE_VERSION_RETAIN;
        if(!b || (p.version!=expect && !(K.gameScaled && p.version==BROOK_GPU_WINDOW_WIRE_VERSION_LAYERS))){++K.badReplies;continue;}
        if(p.type==BROOK_GPU_WINDOW_PRESENTED){if(b->presented)++K.badReplies;
            for(unsigned m=0;m<members;++m){group[m]->presented=1;}
            ++K.presentedReplies;continue;}
        /* SAFE: the renderer promises no remaining GPU use, so no frame that
         * sampled the source may still be composing. Then poison it. */
        for(unsigned i=0;i<TICKETS;++i){const struct FakeTicket *t=&K.tickets[i];if(!t->ticket || t->observed)continue;
            for(unsigned j=0;j<t->samples;++j)if(t->sampled[j].window==p.identity.window && t->sampled[j].commit==p.identity.commit){
                fprintf(stderr,"HOST_E2E_EARLY_SAFE window=%u commit=%llu ticket=%ld\n",p.identity.window,(unsigned long long)p.identity.commit,t->ticket);
                ++K.earlySafes;}}
        for(unsigned m=0;m<members;++m){for(uint64_t i=0;i<group[m]->bytes/4;++i)group[m]->map[i]=0xffff00ffu;group[m]->busy=0;}
        ++K.safes;++K.poisoned;
    }
}
static void provider_offer(struct FakeWindow *w){
    if(K.peer<0 || !w || w->window>MAXW)return;
    const int scaled=K.gameScaled && w->window==2;
    const uint32_t bw=scaled?w->w/2:w->w,bh=scaled?w->h/2:w->h;
    const uint64_t bytes=((uint64_t)bw*bh*4+4095)&~4095ull;
    struct FakeBuffer *b=pool_get(bytes);if(!b)return;
    const uint64_t commit=++K.nextCommit;
    uint32_t *copy=K.offer[w->window].pixels[0];
    if(scaled){
        for(uint32_t y=0;y<bh;++y)for(uint32_t x=0;x<bw;++x){
            const uint32_t v=(uint32_t)(commit*0x9e3779b9u)^(x*0x85ebca6bu)^(y*0xc2b2ae35u);b->map[y*bw+x]=v;copy[y*bw+x]=v;}
        struct dma_buf_export_sync_file_wire sync={1,-1};
        if(ioctl(b->fd,_IOWR('b',2,struct dma_buf_export_sync_file_wire),&sync) || sync.fd<0){fprintf(stderr,"HOST_E2E_NO_SYNC_FILE\n");exit(2);}
        struct stat st;fstat(b->fd,&st);
        struct BrookGpuWindowLayersPacket lp;memset(&lp,0,sizeof(lp));
        lp.header=(struct BrookGpuWindowPacket){.magic=BROOK_GPU_WINDOW_WIRE_MAGIC,.version=BROOK_GPU_WINDOW_WIRE_VERSION_LAYERS,.type=BROOK_GPU_WINDOW_OFFER,
            .identity={w->window,0,w->incarnation,commit,(uint64_t)st.st_dev,(uint64_t)st.st_ino},.words=bytes/4,
            .offset=0,.stride=bw,.width=bw,.height=bh,.fourcc=0x34325258};
        lp.count=1;
        lp.layers[0]=(struct BrookGpuWindowLayer){bytes/4,(uint64_t)st.st_dev,(uint64_t)st.st_ino,0,bw,bw,bh,0x34325258,BROOK_GPU_WINDOW_LAYER_OPAQUE,
            0,0,bw,bh,0,0,w->w,w->h};
        const int buffers[1]={b->fd},fences[1]={sync.fd};
        const int sent=brook_gpu_window_send_layers(K.peer,&lp,buffers,fences);close(sync.fd);
        if(sent!=1)return;
        *b=(struct FakeBuffer){b->handle,b->fd,b->bytes,b->map,1,w->window,commit,0};
        K.offer[w->window].hasOver[0]=0;K.offer[w->window].sent=commit;++K.offers;++K.layeredOffers;return;
    }
    for(uint32_t y=0;y<w->h;++y)for(uint32_t x=0;x<w->w;++x){
        const uint32_t v=(uint32_t)(commit*0x9e3779b9u)^(x*0x85ebca6bu)^(y*0xc2b2ae35u);
        b->map[y*w->w+x]=v;copy[y*w->w+x]=v;}
    struct dma_buf_export_sync_file_wire sync={1,-1};
    if(ioctl(b->fd,_IOWR('b',2,struct dma_buf_export_sync_file_wire),&sync) || sync.fd<0){fprintf(stderr,"HOST_E2E_NO_SYNC_FILE\n");exit(2);}
    struct stat st;fstat(b->fd,&st);
    struct BrookGpuWindowPacket p={.magic=BROOK_GPU_WINDOW_WIRE_MAGIC,.version=BROOK_GPU_WINDOW_WIRE_VERSION_RETAIN,.type=BROOK_GPU_WINDOW_OFFER,
        .identity={w->window,0,w->incarnation,commit,(uint64_t)st.st_dev,(uint64_t)st.st_ino},.words=bytes/4,
        .offset=0,.stride=w->w,.width=w->w,.height=w->h,.fourcc=0x34325258};
    int sent;struct FakeBuffer *o=NULL;
    const uint32_t ow=w->w/4,oh=w->h/4;
    if(K.layers && ow && oh){
        b->busy=1; /* keep pool_get from returning it again */
        const uint64_t obytes=((uint64_t)ow*oh*4+4095)&~4095ull;o=pool_get(obytes);b->busy=0;
        if(!o){close(sync.fd);return;}
        uint32_t *ocopy=K.offer[w->window].over[0];
        for(uint32_t y=0;y<oh;++y)for(uint32_t x=0;x<ow;++x){
            const uint32_t v=0xff000000u|((uint32_t)(commit*0x27d4eb2du)^(x*0x165667b1u)^(y*0xd3a2646cu));
            o->map[y*ow+x]=v;ocopy[y*ow+x]=v;}
        struct dma_buf_export_sync_file_wire osync={1,-1};
        if(ioctl(o->fd,_IOWR('b',2,struct dma_buf_export_sync_file_wire),&osync) || osync.fd<0){fprintf(stderr,"HOST_E2E_NO_SYNC_FILE\n");exit(2);}
        struct stat os;fstat(o->fd,&os);
        struct BrookGpuWindowLayersPacket lp;memset(&lp,0,sizeof(lp));
        lp.header=p;lp.header.version=BROOK_GPU_WINDOW_WIRE_VERSION_LAYERS;lp.count=2;
        lp.layers[0]=(struct BrookGpuWindowLayer){p.words,p.identity.device,p.identity.inode,0,w->w,w->w,w->h,p.fourcc,0,
            0,0,w->w,w->h,0,0,w->w,w->h};
        lp.layers[1]=(struct BrookGpuWindowLayer){obytes/4,(uint64_t)os.st_dev,(uint64_t)os.st_ino,0,ow,ow,oh,0x34325258,
            BROOK_GPU_WINDOW_LAYER_OPAQUE,0,0,ow,oh,(int32_t)(w->w/8),(int32_t)(w->h/8),ow*2,oh*2};
        const int buffers[2]={b->fd,o->fd},fences[2]={sync.fd,osync.fd};
        sent=brook_gpu_window_send_layers(K.peer,&lp,buffers,fences);close(osync.fd);
        if(sent==1){K.offer[w->window].hasOver[0]=1;++K.layeredOffers;}
    }else{sent=brook_gpu_window_send_offer(K.peer,&p,b->fd,sync.fd);K.offer[w->window].hasOver[0]=0;}
    close(sync.fd);
    if(sent!=1)return;
    *b=(struct FakeBuffer){b->handle,b->fd,b->bytes,b->map,1,w->window,commit,0};
    if(o)*o=(struct FakeBuffer){o->handle,o->fd,o->bytes,o->map,1,w->window,commit,0};
    K.offer[w->window].sent=commit;++K.offers;
}
static void provider_window(uint32_t id,uint32_t w,uint32_t h){
    if(!K.direct)return;
    for(unsigned i=0;i<2;++i){free(K.offer[id].pixels[i]);K.offer[id].pixels[i]=calloc((size_t)w*h,4);
        free(K.offer[id].over[i]);K.offer[id].over[i]=calloc((size_t)(w/4+1)*(h/4+1),4);K.offer[id].hasOver[i]=0;}
    K.offer[id].sent=K.offer[id].visible=0;
}
/* One scripted change per frame (applied when the renderer queries). */
static void advance(void){
    const unsigned s=K.step++;
    provider_connect();provider_drain();
    /* Offers sent before this frame's channel poll are now selectable. */
    for(unsigned id=1;id<=MAXW;++id)if(K.offer[id].sent!=K.offer[id].visible && K.offer[id].pixels[0]){
        struct FakeWindow *w=window_by_id(id);
        if(w)memcpy(K.offer[id].pixels[1],K.offer[id].pixels[0],(size_t)w->w*w->h*4);
        if(w && K.offer[id].over[0]){memcpy(K.offer[id].over[1],K.offer[id].over[0],(size_t)(w->w/4)*(w->h/4)*4);
            K.offer[id].hasOver[1]=K.offer[id].hasOver[0];}
        K.offer[id].visible=K.offer[id].sent;}
    if(K.panelShadow && (s==1 || s==5 || s==10)){
        K.panelStep=s==10?0:s==5?2:1;
        ++K.overlayGeneration;
    }
    struct FakeWindow *a=window_by_id(1),*b=window_by_id(2);
    if(K.game){
        /* HOST_E2E_GAME: an idle, larger CPU window (translucent pixels, as
         * a client-side shadow) partly behind an opaque GPU game window
         * that commits every frame; no pointer (the game grabs it). */
        const int idleGpu=getenv("HOST_E2E_GAME_IDLE_GPU")!=NULL;
        if(s==0){window_open(0,1,16,16,420,300,1);K.cursorVisible=0;if(idleGpu)provider_window(1,420,300);}
        if(idleGpu && s==1)provider_offer(a);
        /* The game opens above it (a restack), then commits every frame;
         * the idle window loses focus once (its title bar changes). */
        if(s==4){window_open(1,2,176,48,320,240,0);provider_window(2,320,240);}
        if(s>=5 && K.direct)provider_offer(window_by_id(2));
        if(s==30 && a)for(uint32_t y=0;y<10;++y)for(uint32_t x=0;x<a->chromeW;++x)a->chrome[y*a->chromeW+x]^=0x00303030u;
        reference();return;
    }
    switch(s){
    case 0:window_open(0,1,40,40,300,180,1);window_open(1,2,260,120,200,140,0);provider_window(2,200,140);
        K.cursorVisible=1;K.cursorX=100;K.cursorY=100;break;
    case 1:break;                                                    /* nothing: keepalive or idle */
    case 2:K.cursorX=420;K.cursorY=200;++K.cursorSerial;break;
    case 3:for(uint32_t x=0;x<a->w;++x)a->pixels[77*a->stride+x]^=0x00ff00ffu;++a->generation;break;
    case 4:b->x=300;b->y=90;break;
    case 5:a->opacity=128;break;
    case 6:K.order[0]=1;K.order[1]=0;break;                          /* restack: window 1 above 2 */
    case 7:for(uint32_t i=0;i<FW*8;++i)K.band[i]^=0x00102030u;++K.overlayGeneration;break;
    case 8:chrome_draw(a,99);break;                                  /* title/focus change */
    case 9:window_close(1);break;
    case 10:a->opacity=255;window_open(2,3,120,200,150,90,0);provider_window(3,150,90);break;
    case 11:for(uint32_t i=0;i<FW*FH;i+=7)K.backdrop[i]^=0x00010101u;++K.backdropGeneration;break;
    case 12:break;
    case 13:K.cursorVisible=0;break;
    case 14:K.cursorVisible=1;K.cursorX=FW-8;K.cursorY=FH-8;break;   /* partly off screen */
    default:if(s<40)break;                                           /* a quiet stretch (after a GPU burst): idle polls, then a keepalive */
    {
        struct FakeWindow *w=K.count?&K.win[K.order[pick(K.count)]]:NULL;
        switch(pick(8)){
        case 0:K.cursorX=(int32_t)pick(FW)-4;K.cursorY=(int32_t)pick(FH)-4;break;
        case 1:if(w){uint32_t r=pick(w->h),n=1+pick(20);
                   for(uint32_t y=r;y<r+n && y<w->h;++y){for(uint32_t x=0;x<w->w;++x)w->pixels[y*w->stride+x]=next();}
                   ++w->generation;}break;
        case 2:if(w){w->x+=(int32_t)pick(41)-20;w->y+=(int32_t)pick(41)-20;}break;
        case 3:if(w)w->opacity=pick(3)?255:pick(256);break;
        case 4:if(w)chrome_draw(w,next());break;
        case 5:if(K.count>1){unsigned t=K.order[0];K.order[0]=K.order[K.count-1];K.order[K.count-1]=t;}break;
        case 6:for(uint32_t i=pick(FW*BAND);i<FW*BAND;i+=5)K.band[i]=next()|0xff000000u;++K.overlayGeneration;break;
        default:break;
        }}
    }
    /* HOST_E2E_LATE_CLOSE: close the GPU window 3 mid-run and open a new
     * GPU window 4 that commits every frame (a game restarted). */
    if(K.lateClose && s==60){for(unsigned i=0;i<K.count;++i)if(K.win[K.order[i]].window==3){window_close(K.order[i]);break;}}
    if(K.lateClose && s==61 && !K.win[1].live){window_open(1,4,200,150,180,120,0);provider_window(4,180,120);}
    /* GPU commits: window 2 until it closes, then a burst and random
     * commits of window 3 (retained sources survive moves and restacks). */
    if(K.direct){
        if(s>=1 && s<=8 && (s&1 || s==4))provider_offer(window_by_id(2));
        if((s>=12 && s<15) || (s>=16 && s<=24) || (s>=40 && pick(3)==0))provider_offer(window_by_id(3));
        if(K.lateClose && s>61)provider_offer(window_by_id(4));
    }
    reference();
}
/* The screen must equal the reference of the state the presented ticket's
 * frame captured (with two frames in flight, not the latest state). */
static void check_screen(const char *how,const struct FakeTicket *t){
    ++K.presents;
    if(!t->expectedValid)return;
    for(uint32_t i=0;i<FW*FH;++i)if(K.screen[i]!=t->expected[i]){
        fprintf(stderr,"HOST_E2E_MISMATCH step=%u present=%u ticket=%ld %s x=%u y=%u screen=%08x expected=%08x\n",K.step-1,K.presents,t->ticket,how,
            i%FW,i/FW,K.screen[i],t->expected[i]);++K.failures;
        if(K.failures>5)exit(1);
        return;
    }
}
static uint32_t *map_fd(int fd,uint64_t *bytes){
    off_t size=lseek(fd,0,SEEK_END);lseek(fd,0,SEEK_SET);*bytes=(uint64_t)size;
    void *p=mmap(NULL,(size_t)size,PROT_READ,MAP_SHARED,fd,0);return p==MAP_FAILED?NULL:p;
}
struct dma_buf_sync_wire {uint64_t flags;};
static void dma_sync(int fd,uint64_t flags){struct dma_buf_sync_wire s={flags};(void)ioctl(fd,_IOW('b',0,struct dma_buf_sync_wire),&s);}
static struct FakeTicket *ticket_find(long ticket){for(unsigned i=0;i<TICKETS;++i)if(ticket>0 && K.tickets[i].ticket==ticket)return &K.tickets[i];return NULL;}

static long layers_call(long op,struct BrookDesktopLayers *L,long a,long b){
    if(op==BROOK_DESKTOP_RENDERER_CAPS){
        if(K.oldSurfaces || L || a!=BROOK_DESKTOP_CAPS_VERSION)return errno=EINVAL,-1;
        ++K.capsReports;K.capsRequested=b;return b&BROOK_DESKTOP_CAP_KNOWN;
    }
    if(op==BROOK_DESKTOP_SURFACES_QUERY){
        if(K.oldSurfaces)return errno=EINVAL,-1;
        struct BrookDesktopSurfaces *S=(struct BrookDesktopSurfaces*)(void*)L;
        if(S->version!=BROOK_DESKTOP_SURFACES_VERSION)return errno=EINVAL,-1;
        S->count=0;S->reserved=0;++K.surfaceQueries;
        for(unsigned i=0;i<K.count;++i)S->surfaces[S->count++]=fake_surface(&K.win[K.order[i]]);
        return 0;
    }
    if(op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS && K.oldSurfaces)return errno=EINVAL,-1;
    if(op==BROOK_DESKTOP_LAYERS_QUERY){
        advance();L->count=K.count;
        for(unsigned i=0;i<K.count;++i){const struct FakeWindow *w=&K.win[K.order[i]];
            L->layers[i]=(struct BrookDesktopLayer){0,0,w->incarnation,w->generation,(uint64_t)w->stride*w->h*4,w->window,w->w,w->h,w->stride,
                w->w,w->h,w->x,w->y,1,w->opacity==255?0:(BROOK_DESKTOP_LAYER_HAS_OPACITY|(w->opacity<<BROOK_DESKTOP_LAYER_OPACITY_SHIFT))};}
        return 0;
    }
    if(op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED || op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE ||
       op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP){
        if(op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP && K.noClientKeep)return errno=EINVAL,-1;
        if(L->count!=K.count)return errno=EAGAIN,-1;
        const uint64_t keepMask=op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP?(uint64_t)b:0;
        if(keepMask&(uint64_t)a)return errno=EINVAL,-1;
        for(unsigned i=0;i<K.count;++i){const struct FakeWindow *w=&K.win[K.order[i]];
            if(op!=BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED && ((uint64_t)a&(1u<<i)))continue;
            const uint64_t bytes=(uint64_t)w->stride*w->h*4;
            if(L->layers[i].window!=w->window || !L->layers[i].pixels || L->layers[i].capacity<bytes)return errno=EINVAL,-1;
            /* Same rule as the kernel: unchanged identity, generation and
             * geometry keep the caller's pixels; anything else is copied. */
            const int keep=(keepMask&(1u<<i)) && L->layers[i].incarnation==w->incarnation && L->layers[i].generation==w->generation &&
                L->layers[i].bytes==bytes && L->layers[i].width==w->w && L->layers[i].height==w->h && L->layers[i].stride==w->stride;
            if(keep){++K.clientKeeps;L->layers[i].flags|=BROOK_DESKTOP_LAYER_KEPT;}
            else{memcpy((void*)(uintptr_t)L->layers[i].pixels,w->pixels,bytes);++K.clientCaptures;K.clientBytes+=bytes;
                if(keepMask&(1u<<i))++K.clientKeepMisses;}
            L->layers[i].generation=w->generation;L->layers[i].bytes=bytes;L->layers[i].width=w->w;L->layers[i].height=w->h;L->layers[i].stride=w->stride;}
        return 0;
    }
    if(op==BROOK_DESKTOP_BACKDROP_QUERY || op==BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE){
        if(op==BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE){
            if(!L->layers[0].pixels || L->layers[0].capacity<sizeof(K.backdrop) || L->layers[0].generation!=K.backdropGeneration)return errno=EAGAIN,-1;
            memcpy((void*)(uintptr_t)L->layers[0].pixels,K.backdrop,sizeof(K.backdrop));}
        L->count=1;L->layers[0]=(struct BrookDesktopLayer){L->layers[0].pixels,L->layers[0].capacity,K.display,K.backdropGeneration,
            sizeof(K.backdrop),0,FW,FH,FW,FW,FH,0,0,1,0};
        return 0;
    }
    if(op==BROOK_DESKTOP_CHROME_QUERY || op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE ||
       op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED || op==BROOK_DESKTOP_CHROME_TRACKED_KEEP ||
       op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS){
        const struct FakeWindow *w=window_by_id(L->layers[0].window);if(!w)return errno=ENOENT,-1;
        const uint64_t bytes=(uint64_t)w->chromeW*w->chromeH*4;
        /* Content key: exactly the pixels a capture would write. */
        uint64_t key=1469598103934665603ull^bytes;
        for(uint64_t i=0;i<bytes/4;++i){key^=w->chrome[i];key*=1099511628211ull;}
        key|=1;
        if(op==BROOK_DESKTOP_CHROME_TRACKED_KEEP){
            if(!L->reserved || L->layers[0].pixels || L->layers[0].capacity)return errno=EINVAL,-1;
            if(L->reserved!=key || L->layers[0].incarnation!=w->incarnation || L->layers[0].bytes!=bytes ||
               L->layers[0].width!=w->chromeW || L->layers[0].height!=w->chromeH){++K.chromeKeepMisses;return errno=ESTALE,-1;}
            ++K.chromeKeeps;
        }else{
            if(op!=BROOK_DESKTOP_CHROME_QUERY && L->reserved)return errno=EINVAL,-1;
            if(op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE || op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED){
                if(!L->layers[0].pixels || L->layers[0].capacity<bytes)return errno=EINVAL,-1;
                memcpy((void*)(uintptr_t)L->layers[0].pixels,w->chrome,bytes);++K.chromeCaptures;}
            if(op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS){
                /* The frame strips only, as the kernel: the interior keeps
                 * whatever the renderer's buffer held (after a resize, old
                 * frame pixels), so the renderer must never show it. */
                if(!L->layers[0].pixels || L->layers[0].capacity<bytes)return errno=EINVAL,-1;
                uint32_t *out=(uint32_t*)(uintptr_t)L->layers[0].pixels;
                for(uint32_t y=0;y<w->chromeH;++y)for(uint32_t x=0;x<w->chromeW;++x){
                    const int interior=x>=2 && x<2+w->w && y>=10 && y<10+w->h;
                    if(!interior)out[y*w->chromeW+x]=w->chrome[y*w->chromeW+x];}
                ++K.chromeCaptures;++K.chromeSpanCaptures;}
        }
        L->count=1;L->layers[0]=(struct BrookDesktopLayer){L->layers[0].pixels,L->layers[0].capacity,w->incarnation,w->generation,bytes,
            w->window,w->chromeW,w->chromeH,w->chromeW,w->chromeW,w->chromeH,w->x-2,w->y-10,1,0};
        L->reserved=(op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED || op==BROOK_DESKTOP_CHROME_TRACKED_KEEP ||
                     op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS)?key:0;
        return 0;
    }
    return errno=ENOSYS,-1;
}
static long overlay_call(long op,long token,void *p,long size,long a){
    (void)token;(void)size;
    if(op==BROOK_DESKTOP_OVERLAY_GENERATION)return (long)K.overlayGeneration;
    if(op==0){
        /* The capture renders the overlay; its compositor cadence graph
         * moves with time (the kernel samples every compositor tick). */
        if(K.overlayFeedback && now_ns()-K.overlayRenderedNs>=4000000ull){
            K.overlayRenderedNs=now_ns();
            for(uint32_t x=FW-40;x<FW;++x)K.band[2*FW+x]=x-(FW-40)==K.overlayBumps%40?0xff68acffu:0xff202020u;
            ++K.overlayGeneration;++K.overlayBumps;reference();
        }
        return 1;}
    if(op==3)return 0;
    if(op==BROOK_DESKTOP_OVERLAY_WAIT){struct BrookDesktopOverlayInfo *info=p;
        *info=(struct BrookDesktopOverlayInfo){{1,2,FW,FH,FW,1,(uint64_t)FW*FH*4,0,0},K.overlayGeneration};return 0;}
    if(op==4){struct BrookDesktopOverlayBands *b=p;memset(b,0,sizeof(*b));b->count=1;b->bands[0]=(struct BrookDesktopOverlayBand){0,FH-BAND,FW,BAND};return 0;}
    if(op==BROOK_DESKTOP_OVERLAY_SURFACES && K.panelShadow){
        struct BrookDesktopOverlaySurfaces *reply=p;
        *reply=(struct BrookDesktopOverlaySurfaces){0};
        if(K.panelStep){reply->count=1;reply->surfaces[0]=fake_panel();}
        return 0;
    }
    if(op==BROOK_DESKTOP_OVERLAY_READ_BAND){if(a!=0 || size!=(long)sizeof(K.band))return errno=EINVAL,-1;memcpy(p,K.band,sizeof(K.band));return size;}
    if(op==BROOK_DESKTOP_OVERLAY_CURSOR){struct BrookDesktopOverlayCursor *c=p;
        c->visible=K.cursorVisible;c->width=CURSOR;c->height=CURSOR;c->stride=64;c->x=K.cursorX;c->y=K.cursorY;c->serial=K.cursorSerial+1;
        if((uint64_t)a!=c->serial)memcpy(c->pixels,K.cursor,sizeof(K.cursor));
        return 0;}
    return errno=EINVAL,-1;
}
static void ticket_free(struct FakeTicket *t){if(t && t->ticket){t->ticket=0;--K.outstanding;}}
/* Every pixel of every dependency must lie in one of the writes. */
static int deps_covered(const struct FakeTicket *t,const struct BrookGpuPresentRegions *r){
    if(t->depsFull)return 0;
    if(!t->depCount)return 1;
    static uint8_t mask[FW*FH];memset(mask,0,sizeof(mask));
    for(uint32_t i=0;i<r->count;++i){const struct BrookGpuPresentRegion *g=&r->regions[i];
        for(uint32_t y=g->y;y<g->y+g->height && y<FH;++y)for(uint32_t x=g->x;x<g->x+g->width && x<FW;++x)mask[y*FW+x]=1;}
    for(uint32_t i=0;i<t->depCount;++i){const struct BrookGpuPresentRegion *g=&t->deps[i];
        for(uint32_t y=g->y;y<g->y+g->height;++y)for(uint32_t x=g->x;x<g->x+g->width;++x)if(!mask[y*FW+x])return 0;}
    return 1;
}
/* Kernel admission and the copy to the fake scanout. regions==NULL: full. */
static long present_now(long ticket,const struct BrookGpuPresentRegions *r,const struct BrookGpuPresentFrame *f){
    struct FakeTicket *t=ticket_find(ticket);if(!t)return -EINVAL;
    if((uint64_t)ticket<=K.lastPresented){++K.rejected;return -ESTALE;}
    if(r && (t->fullOnly || !deps_covered(t,r))){++K.rejected;return -ESTALE;}
    if(r && K.staleBase)for(unsigned i=0;i<K.baseCount;++i){const struct FakeWindow *w=window_by_id(K.base[i].window);
        if(!w || w->incarnation!=K.base[i].incarnation){++K.rejected;++K.staleBaseRejects;return -ESTALE;}}
    if(!r){K.baseCount=t->sceneCount;memcpy(K.base,t->scene,sizeof(K.base));}
    uint64_t bytes=0;uint32_t *m=map_fd(t->fd,&bytes);if(!m)return -EINVAL;
    dma_sync(t->fd,1);uint64_t pixels=0;
    if(r)for(uint32_t i=0;i<r->count;++i){const struct BrookGpuPresentRegion *g=&r->regions[i];
        if(g->offset&63u){fprintf(stderr,"HOST_E2E_UNALIGNED offset=%llu\n",(unsigned long long)g->offset);exit(1);}
        for(uint32_t y=0;y<g->height;++y)memcpy(K.screen+(uint64_t)(g->y+y)*FW+g->x,(const uint8_t*)m+g->offset+(uint64_t)y*g->stride*4,(size_t)g->width*4);
        pixels+=(uint64_t)g->width*g->height;}
    else {for(uint32_t y=0;y<FH;++y)memcpy(K.screen+y*FW,m+(uint64_t)y*f->stride,FW*4);pixels=FW*FH;++K.fulls;}
    dma_sync(t->fd,1|4);munmap(m,bytes);K.presentedPixels+=pixels;
    if(r){++K.partials;if(pixels<=4096)++K.presentedPixelsSmall;}
    /* HOST_E2E_GAME: long after the one-off changes only the game's
     * 320x240 client rectangle changes, so no present may exceed it. */
    if(K.game && K.step>45 && pixels>320u*240u)++K.gameOver;
    K.lastPresented=(uint64_t)ticket;
    /* RecordAccepted: younger tickets must cover these writes. */
    for(unsigned i=0;i<TICKETS;++i){struct FakeTicket *o=&K.tickets[i];if(!o->ticket || o->ticket<=ticket)continue;
        if(!r || o->depCount+r->count>DEPS){o->depsFull=1;continue;}
        for(uint32_t j=0;j<r->count;++j)o->deps[o->depCount++]=r->regions[j];}
    check_screen(r?"partial":"full",t);ticket_free(t);return 0;
}
/* A queued present completes (on the fake "worker") once its delay passed. */
static void queue_progress(void){
    if(K.queue.state!=1 || now_ns()<K.queue.readyNs)return;
    K.queue.result=present_now(K.queue.ticket,K.queue.full?NULL:&K.queue.regions,&K.queue.frame);K.queue.state=2;
}
static long fail(long e){errno=(int)-e;return -1;}
/* Inject a full or failed scanout ring without opening a Vulkan device. */
static struct BrookGpuScanoutStatus scanoutQaStatus;
static int scanoutQa;
static long handoff_call(long op,long arg,long a){
    if(scanoutQa && op==BROOK_GPU_HANDOFF_SCANOUT_STATUS){
        *(struct BrookGpuScanoutStatus *)arg=scanoutQaStatus;
        return 0;
    }
    switch(op){
    case BROOK_GPU_HANDOFF_ATTACH:case BROOK_GPU_HANDOFF_DETACH:return 0;
    case BROOK_GPU_HANDOFF_PRESENT_CAPS:return BROOK_GPU_PRESENT_CAP_FRAME|BROOK_GPU_PRESENT_CAP_DEPENDENT|BROOK_GPU_PRESENT_CAP_ASYNC;
    case BROOK_GPU_HANDOFF_RESERVE:case BROOK_GPU_HANDOFF_RESERVE_DEPENDENT:{
        const int dependent=op==BROOK_GPU_HANDOFF_RESERVE_DEPENDENT;
        if(dependent && (!a || (uint64_t)a!=K.lastPresented)){++K.staleReserves;return fail(-ESTALE);}
        for(unsigned i=0;i<TICKETS;++i)if(!K.tickets[i].ticket){struct FakeTicket *t=&K.tickets[i];
            if(K.outstanding)++K.overlapReserves;
            uint32_t *expected=t->expected?t->expected:malloc(sizeof(K.expected));
            *t=(struct FakeTicket){.ticket=(long)++K.nextTicket,.fd=(int)arg,.fullOnly=!dependent && K.outstanding>0,.expected=expected,.expectedValid=K.expectedValid};
            memcpy(t->expected,K.expected,sizeof(K.expected));
            if(t->fullOnly)++K.fullOnlyReserves;
            for(unsigned j=0;j<K.count && j<MAXW;++j){t->scene[j].window=K.win[K.order[j]].window;t->scene[j].incarnation=K.win[K.order[j]].incarnation;}
            t->sceneCount=K.count<MAXW?K.count:MAXW;
            /* The frame being prepared is the channel's newest frame. */
            for(unsigned j=0;j<DESKTOP_GPU_OFFERS && t->samples<8;++j){const struct DesktopGpuOffer *o=&g_gpuChannel.offers[j];
                if(o->state==2 && desktop_gpu_offer_in_frame(o,g_gpuChannel.nextFrame)){
                    t->sampled[t->samples].window=o->packet.identity.window;t->sampled[t->samples++].commit=o->packet.identity.commit;}}
            if(dependent)++K.dependentReserves;
            if(++K.outstanding>K.maxOutstanding)K.maxOutstanding=K.outstanding;
            return t->ticket;}
        return fail(-EBUSY);}
    case BROOK_GPU_HANDOFF_OBSERVE:{struct FakeTicket *t=ticket_find(arg);if(!t)return fail(-EINVAL);t->observed=1;return 1;}
    case BROOK_GPU_HANDOFF_RELEASE:
        if(K.queue.state==1 && K.queue.ticket==arg)return fail(-EBUSY);
        ticket_free(ticket_find(arg));return 0;
    case BROOK_GPU_HANDOFF_PRESENT_FRAME:{const long r=present_now((long)((const struct BrookGpuPresentFrame*)arg)->ticket,NULL,(const void*)arg);
        return r?fail(r):0;}
    case BROOK_GPU_HANDOFF_PRESENT_REGIONS:{const struct BrookGpuPresentRegions *g=(const void*)arg;const long r=present_now((long)g->ticket,g,NULL);
        return r?fail(r):0;}
    case BROOK_GPU_HANDOFF_QUEUE_FRAME:case BROOK_GPU_HANDOFF_QUEUE_REGIONS:{
        if(K.queue.state)return fail(-EBUSY);
        const int full=op==BROOK_GPU_HANDOFF_QUEUE_FRAME;
        const long ticket=full?(long)((const struct BrookGpuPresentFrame*)arg)->ticket:(long)((const struct BrookGpuPresentRegions*)arg)->ticket;
        struct FakeTicket *t=ticket_find(ticket);
        if(!t || (!full && t->fullOnly))return fail(-ESTALE);
        K.queue.ticket=ticket;K.queue.full=full;K.queue.state=1;K.queue.readyNs=now_ns()+K.presentDelayNs;++K.queued;
        if(full)K.queue.frame=*(const struct BrookGpuPresentFrame*)arg;else K.queue.regions=*(const struct BrookGpuPresentRegions*)arg;
        return 0;}
    case BROOK_GPU_HANDOFF_PRESENT_RESULT:
        if(!K.queue.state || K.queue.ticket!=arg)return fail(-ENOENT);
        if(K.queue.state!=2)return 0;
        K.queue.state=0;{const long r=K.queue.result;if(r)ticket_free(ticket_find(arg));return 1-r;}
    default:return fail(-ENOSYS);
    }
}
/* Exercise the client-plane protocol without a GPU. State advances only
 * when the fixture changes the kernel's observed front, armed and queued. */
static struct {
    int enabled,failStatus,policyError,latchAckError;
    unsigned requests,leaves,latchAcks;
    struct BrookGpuGlassPolicy policy;
    struct BrookGpuGlassLatchAck latchAck;
    struct BrookGpuClientScanoutStatus status;
    struct BrookGpuClientScanoutPresent request;
    struct BrookGpuNvDirectStatus nvStatus;
    struct BrookGpuNvDirectPolicy nvPolicy;
    struct BrookGpuNvDirectPresent nvRequest;
} clientQa;
int fake_ioctl(int fd,unsigned long request,...){
    va_list ap;va_start(ap,request);void *arg=va_arg(ap,void*);va_end(ap);
    if(clientQa.enabled && request==DESKTOP_SYNC_IOC_FILE_INFO){
        struct DesktopSyncFileInfo *info=arg;
        info->status=1;
        return 0;
    }
    return ioctl(fd,request,arg);
}
static struct {
    unsigned calls,generation,heads;
    int error;
    struct BrookGpuNvFlipLog log[2];
} flipQa;
static long client_scanout_qa_syscall(long op,long arg){
    switch(op){
    case BROOK_GPU_HANDOFF_NV_FLIP_LOG:{
        struct BrookGpuNvFlipLog *page=(void*)arg;
        assert(page->head<2 && page->capacity==BROOK_GPU_NV_FLIP_LOG_MAX);
        ++flipQa.calls;
        if(flipQa.error)return fail(-flipQa.error);
        *page=flipQa.log[page->head];
        return 0;}
    case BROOK_GPU_HANDOFF_NV_GLASS_POLICY:
        if(clientQa.policyError)return fail(-clientQa.policyError);
        *(struct BrookGpuGlassPolicy *)arg=clientQa.policy;
        return 0;
    case BROOK_GPU_HANDOFF_NV_GLASS_LATCH_ACK:
        if(clientQa.latchAckError)return fail(-clientQa.latchAckError);
        clientQa.latchAck=*(const struct BrookGpuGlassLatchAck *)arg;
        ++clientQa.latchAcks;
        return 0;
    case BROOK_GPU_HANDOFF_CLIENT_SCANOUT_STATUS:
        if(clientQa.failStatus)return fail(-EIO);
        *(struct BrookGpuClientScanoutStatus *)arg=clientQa.status;
        return 0;
    case BROOK_GPU_HANDOFF_CLIENT_SCANOUT_PRESENT:
        clientQa.request=*(const struct BrookGpuClientScanoutPresent *)arg;
        ++clientQa.requests;
        return 0;
    case BROOK_GPU_HANDOFF_CLIENT_SCANOUT_LEAVE:
        assert(!arg);
        ++clientQa.leaves;
        return 0;
    case BROOK_GPU_HANDOFF_NV_DIRECT_POLICY:
        if(clientQa.policyError)return fail(-clientQa.policyError);
        *(struct BrookGpuNvDirectPolicy *)arg=clientQa.nvPolicy;
        return 0;
    case BROOK_GPU_HANDOFF_NV_DIRECT_STATUS:
        if(clientQa.failStatus)return fail(-EIO);
        *(struct BrookGpuNvDirectStatus *)arg=clientQa.nvStatus;
        return 0;
    case BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT:
        clientQa.nvRequest=*(const struct BrookGpuNvDirectPresent *)arg;
        ++clientQa.requests;
        return 0;
    default:return fail(-ENOSYS);
    }
}
long fake_syscall(long number,...){
    va_list ap;va_start(ap,number);long a[6];for(int i=0;i<6;++i)a[i]=va_arg(ap,long);va_end(ap);
    queue_progress();
    switch(number){
    case BROOK_SYS_WM_GET_OUTPUTS:{
        if(!flipQa.heads)return fail(-ENOSYS);
        struct brook_outputs_header *header=(void*)a[0];
        struct brook_output_desc *outputs=(void*)a[1];
        assert(a[2]==2);
        header->generation=flipQa.generation;header->count=flipQa.heads;
        for(unsigned h=0;h<flipQa.heads;++h)
            outputs[h]=(struct brook_output_desc){.id=h,.flags=BROOK_OUTPUT_CONNECTED|BROOK_OUTPUT_ENABLED};
        return flipQa.heads;}
    case BROOK_SYS_GPU_WINDOW_VALIDATE:{const struct FakeWindow *w=window_by_id((uint32_t)a[1]);
        return w && w->incarnation==(uint64_t)a[2]?0:fail(-ESRCH);}
    case BROOK_SYS_WM_QUERY_SOURCE_COMMIT:if(a[3])*(uint64_t*)a[3]=0;return 0;
    case BROOK_SYS_DESKTOP_LAYERS:return layers_call(a[0],(struct BrookDesktopLayers*)a[1],a[3],a[4]);
    case BROOK_SYS_DESKTOP_OVERLAY:return overlay_call(a[0],a[1],(void*)a[2],a[3],a[4]);
    case BROOK_SYS_GPU_HANDOFF_CTL:
        return clientQa.enabled?client_scanout_qa_syscall(a[0],a[1]):handoff_call(a[0],a[1],a[2]);
    case BROOK_SYS_GPU_OUTPUT_ALLOC:{
        struct create c={(uint64_t)a[0],0,0};if(ioctl(K.intel,IOC(0x5b,sizeof(c)),&c))return -1;
        struct prime p={c.handle,O_CLOEXEC|O_RDWR,-1};if(ioctl(K.intel,IOC(0x2d,sizeof(p)),&p))return -1;
        return p.fd;}
    default:return errno=ENOSYS,-1;
    }
}
int fake_open(const char *path,int flags,...){
    va_list ap;va_start(ap,flags);int mode=va_arg(ap,int);va_end(ap);
    if(!strcmp(path,"/dev/dri/renderD129"))return dup(K.intel);
    return open(path,flags,mode);
}
static int scanout_backpressure_qa(void){
    scanoutQa=1;
    g_ring.count=g_scanoutImages=4;
    scanoutQaStatus.flags=BROOK_GPU_SCANOUT_REQUESTED|BROOK_GPU_SCANOUT_ACTIVE;
    scanoutQaStatus.front=1;scanoutQaStatus.armed=2;scanoutQaStatus.queued=3;
    for(unsigned frame=0;frame<32;++frame){
        assert(scanout_pick()<0 && errno==EAGAIN && g_scanoutActive && g_scanoutImages==4);
        assert(scanout_reserve_wait(0)==2 && g_appWakeNs);
    }
    assert(g_scanoutWaits==64 && g_scanoutStarved==32);
    scanoutQaStatus.front=2;scanoutQaStatus.freeMask=1;
    assert(scanout_pick()==0 && g_scanoutPicks==1);
    desktop_scanout_ring_begin(&g_ring,0);
    assert(scanout_pick()<0 && errno==EAGAIN);
    desktop_scanout_ring_end(&g_ring,0);
    assert(scanout_pick()==0);
    scanoutQaStatus.flags=BROOK_GPU_SCANOUT_DISABLED;
    scanoutQaStatus.freeMask=0;
    assert(scanout_pick()<0 && errno==EIO && !g_scanoutImages && !g_scanoutActive);
    puts("HOST_SCANOUT_BACKPRESSURE_PASS");
    return 0;
}
static struct DesktopGpuOffer *client_scanout_qa_offer(unsigned slot,uint64_t buffer,uint64_t frame,int signaled){
    struct DesktopGpuOffer *offer=&g_gpuChannel.offers[slot];
    offer->state=2;
    offer->buffer=dup(STDERR_FILENO);
    offer->fence=eventfd(signaled,EFD_NONBLOCK|EFD_CLOEXEC);
    assert(offer->buffer>=0 && offer->fence>=0);
    offer->frame=offer->uses[0]=frame;
    offer->packet.version=BROOK_GPU_WINDOW_WIRE_VERSION_RETAIN;
    offer->packet.identity=(struct BrookGpuWindowIdentity){.window=2,.incarnation=7,.commit=frame,.device=3,.inode=buffer};
    return offer;
}
static void client_scanout_qa_reply(int peer,uint32_t type,uint64_t commit){
    struct BrookGpuWindowPacket reply={0};
    int fds[2];
    const int received=brook_gpu_window_receive(peer,&reply,fds);
    if(!type){assert(received==0);return;}
    if(received!=1 || reply.type!=type || reply.identity.commit!=commit){
        fprintf(stderr,"CLIENT_SCANOUT_QA reply received=%d type=%u commit=%llu expected=%u/%llu\n",
            received,reply.type,(unsigned long long)reply.identity.commit,type,(unsigned long long)commit);
        abort();
    }
}
static int client_scanout_qa(void){
    clientQa.enabled=1;
    clientQa.status.version=BROOK_GPU_CLIENT_SCANOUT_VERSION;
    K.win[1]=(struct FakeWindow){.live=1,.window=2,.incarnation=7};K.count=1;K.order[0]=1;
    int peers[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,peers));
    g_gpuChannel.listener=-1;g_gpuChannel.peer=peers[0];
    for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i)g_gpuChannel.offers[i].buffer=g_gpuChannel.offers[i].fence=-1;
    struct DesktopDirectBuffer layout={.width=640,.height=384,.stride=640};
    struct DesktopGpuOffer *a=client_scanout_qa_offer(0,101,1,0);
    assert(!direct_scanout_frame(a,&layout,1,0) && clientQa.requests==0 && !a->scanoutHeld);
    const uint64_t signaled=1;
    assert(write(a->fence,&signaled,sizeof(signaled))==sizeof(signaled));
    assert(direct_scanout_frame(a,&layout,1,1) && clientQa.requests==0 && g_appWakeNs);
    g_directRingWaitSince=0;
    ++clientQa.status.version;
    assert(!direct_scanout_frame(a,&layout,1,0) && clientQa.requests==0);
    --clientQa.status.version;
    assert(direct_scanout_frame(a,&layout,1,0) && a->scanoutHeld && clientQa.requests==1);
    assert(clientQa.request.providerSocket==peers[0] && clientQa.request.primeFd==a->buffer &&
           clientQa.request.offer==1 && clientQa.request.stride==2560 && !clientQa.request.tiling);
    struct DesktopGpuOffer *alias=client_scanout_qa_offer(1,101,2,1);
    alias->state=3;
    clientQa.status.queued=101;
    assert(!direct_scanout_poll() && g_directPending.frame==1);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.status.queued=0;clientQa.status.armed=101;
    assert(!direct_scanout_poll() && a->scanoutHeld);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.status.armed=0;clientQa.status.front=101;
    assert(direct_scanout_poll() && a->scanoutHeld);
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_PRESENTED,1);
    client_scanout_qa_reply(peers[1],0,0);
    struct DesktopGpuOffer *b=client_scanout_qa_offer(2,102,3,1);
    layout.flags=BROOK_GPU_WINDOW_LAYER_TILED_X;
    assert(direct_scanout_frame(b,&layout,3,0) && b->scanoutHeld && clientQa.request.tiling==1);
    clientQa.status.armed=102;
    assert(!direct_scanout_poll() && a->scanoutHeld && b->scanoutHeld);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.status.armed=0;clientQa.status.front=102;
    assert(direct_scanout_poll() && !a->scanoutHeld && b->scanoutHeld);
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_PRESENTED,3);
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_SAFE,1);
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_SAFE,2);
    struct DesktopGpuOffer *cancelled=client_scanout_qa_offer(3,103,4,1);
    assert(direct_scanout_frame(cancelled,&layout,4,0));
    clientQa.status.armed=103;
    direct_scanout_leave();direct_scanout_leave();
    assert(clientQa.leaves==1 && g_directMachine.fullDrawOwed);
    b->retire=1;
    desktop_gpu_channel_finish(&g_gpuChannel,5);
    clientQa.failStatus=1;
    assert(!direct_scanout_poll() && g_directMachine.held==2);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.failStatus=0;
    clientQa.status.flags=BROOK_GPU_CLIENT_SCANOUT_UNCERTAIN;
    assert(!direct_scanout_poll() && g_directMachine.held==2);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.status.flags=0;clientQa.status.front=clientQa.status.armed=0;
    clientQa.status.error=-EAGAIN;clientQa.status.failedOffer=4;
    assert(!direct_scanout_poll() && !g_directMachine.held && g_directMachine.fullDrawOwed);
    assert(g_direct.latched==2 && g_direct.rejected==1 && g_directMachine.released==3);
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_SAFE,3);
    client_scanout_qa_reply(peers[1],0,0); /* failed newest offer is retained for composition */
    direct_scanout_repainted();
    assert(!g_directMachine.fullDrawOwed && g_directMachine.state==DESKTOP_DIRECT_COMPOSITING);
    desktop_gpu_channel_close(&g_gpuChannel);close(peers[1]);
    puts("HOST_CLIENT_SCANOUT_PASS");
    return 0;
}

static int nv_direct_scanout_qa(void){
    clientQa.enabled=1;
    g_nvDirectProvisioned=1;
    clientQa.nvPolicy=(struct BrookGpuNvDirectPolicy){
        .version=BROOK_GPU_NV_DIRECT_POLICY_VERSION,.phase=BROOK_GPU_NV_DIRECT_ON,.generation=1};
    nv_direct_poll();
    assert(g_nvDirectScanout && !g_nvDirectReplacement);
    K.win[1]=(struct FakeWindow){.live=1,.window=2,.incarnation=7};K.count=1;K.order[0]=1;
    int peers[2];
    assert(!socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK,0,peers));
    g_gpuChannel.listener=-1;g_gpuChannel.peer=peers[0];
    for(unsigned i=0;i<DESKTOP_GPU_OFFERS;++i)g_gpuChannel.offers[i].buffer=g_gpuChannel.offers[i].fence=-1;
    const uint64_t first=desktop_gpu_channel_begin_frame(&g_gpuChannel);
    struct DesktopGpuOffer *a=client_scanout_qa_offer(0,101,first,1);
    struct BrookGpuNvFullscreenHeadCopy head={.copy={.providerSocket=peers[0],.primeFd=a->buffer,
        .window=2,.incarnation=7,.width=640,.height=384,.stride=2560},.output=0,.baseline=24};
    const uint64_t modifier=BROOK_DRM_MOD_NV_TURING_BLOCK(5);
    assert(nv_direct_present(a,first,&head,modifier) && a->scanoutHeld);
    const uint64_t token=g_nvDirect.token;
    assert(token!=first && clientQa.nvRequest.offer==token && clientQa.nvRequest.fenceFd==a->fence);
    assert(clientQa.nvRequest.modifier==modifier && clientQa.nvRequest.head.baseline==24);
    /* A synchronous sibling present can finish its frame first. */
    desktop_gpu_channel_presented(&g_gpuChannel,first);
    desktop_gpu_channel_finish(&g_gpuChannel,first);
    client_scanout_qa_reply(peers[1],0,0);
    clientQa.nvStatus.heads[0].held[0]=clientQa.nvStatus.heads[0].armed=token;
    nv_direct_poll();
    client_scanout_qa_reply(peers[1],0,0);
    assert(g_nvDirect.pending==token && a->scanoutHeld);
    clientQa.nvStatus.heads[0].armed=0;clientQa.nvStatus.heads[0].front=token;
    nv_direct_poll();
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_PRESENTED,first);
    assert(!g_nvDirect.pending && a->scanoutHeld);
    clientQa.nvPolicy.phase=BROOK_GPU_NV_DIRECT_DRAINING;
    clientQa.nvPolicy.generation=2;
    g_nvDirectPolicyNextNs=0;
    nv_direct_poll();
    assert(!g_nvDirectScanout && g_nvDirectReplacement==2 && a->scanoutHeld);
    clientQa.policyError=EAGAIN;
    nv_direct_poll();
    assert(!g_nvDirectScanout && g_nvDirectReplacement==2 && a->scanoutHeld);
    clientQa.policyError=0;
    a->retire=1;
    desktop_gpu_channel_finish(&g_gpuChannel,first);
    clientQa.nvStatus.heads[0].front=0; // retirement still owns the bytes
    nv_direct_poll();
    client_scanout_qa_reply(peers[1],0,0);
    assert(a->scanoutHeld);
    clientQa.failStatus=1;
    nv_direct_poll();
    assert(a->scanoutHeld);
    clientQa.failStatus=0;clientQa.nvStatus.heads[0].held[0]=0;
    nv_direct_poll();
    client_scanout_qa_reply(peers[1],BROOK_GPU_WINDOW_SAFE,first);
    assert(!g_nvDirectHeld);
    clientQa.nvPolicy.phase=BROOK_GPU_NV_DIRECT_OFF;
    nv_direct_poll();
    assert(!g_nvDirectReplacement && !g_nvDirectScanout);
    clientQa.nvPolicy.phase=BROOK_GPU_NV_DIRECT_ON;
    clientQa.nvPolicy.generation=3;
    g_nvDirectPolicyNextNs=0;
    nv_direct_poll();
    assert(g_nvDirectScanout);
    clientQa.nvPolicy.version=0;
    g_nvDirectPolicyNextNs=0;
    nv_direct_poll();
    assert(!g_nvDirectScanout && !g_nvDirectReplacement);
    clientQa.policyError=ENOSYS;
    g_nvDirectPolicyNextNs=0;
    nv_direct_poll();
    assert(!g_nvDirectScanout && !g_nvDirectReplacement && g_nvDirectPolicyUnsupported);
    desktop_gpu_channel_close(&g_gpuChannel);close(peers[1]);
    puts("HOST_NV_DIRECT_SCANOUT_PASS");
    return 0;
}
/* Synthetic readiness sampled at every microsecond of the next 60 Hz
 * interval, and one interval later (a retired buffer). Count requested
 * sleeps only. A real scheduler can wake the renderer later. */
static unsigned nv_slot_ready_us(unsigned release,enum DesktopNvSlotRetry mode){
    unsigned elapsed=0,delay=0;
    while(elapsed<release){
        delay=desktop_nv_slot_retry_next_us(delay,mode);
        assert(delay>=1000 && delay<=16000);
        elapsed+=delay;
    }
    return elapsed;
}
static int nv_flip_trace_qa(void)
{
    struct DesktopFlipTrace t={0};
    clientQa.enabled=1;
    flipQa.generation=3;flipQa.heads=2;
    const uint64_t start=1000000;
    desktop_flip_marker(&t,0,1,start); /* stale at process startup */
    desktop_flip_poll(&t,start,2);
    assert(!t.start && !flipQa.calls);
    desktop_flip_marker(&t,1,0,start);
    desktop_flip_marker(&t,0,0,start);
    assert(!t.start);
    desktop_flip_marker(&t,1,0,start);
    desktop_flip_marker(&t,0,1,start);
    for(unsigned i=0;i<2;++i)
        flipQa.log[i]=(struct BrookGpuNvFlipLog){.cursor=100+i,.head=i};
    desktop_flip_poll(&t,start,2);
    desktop_flip_poll(&t,start+FLIP_TRACE_SAMPLE_NS-1,2);
    assert(flipQa.calls==2 && t.head[0].cursor==100 && t.head[1].cursor==101);
    for(unsigned i=0;i<2;++i){
        struct BrookGpuNvFlipLog *log=&flipQa.log[i];
        log->cursor+=2;log->count=2;
        log->events[0]=(struct BrookGpuNvFlipEvent){
            .armNs=start-5000,.completeNs=start+1000,.completes=111+i,.slot=1,.serial=345};
        log->events[1]=(struct BrookGpuNvFlipEvent){
            .armNs=start+5000,.completeNs=start+14000,.completes=112+i,.slot=3,.serial=347};
    }
    desktop_flip_poll(&t,start+FLIP_TRACE_SAMPLE_NS,2);
    assert(flipQa.calls==4);
    for(unsigned i=0;i<2;++i){
        struct DesktopFlipHead *h=&t.head[i];
        assert(h->count==2 && h->seq==112+i && h->maxKickUs==9 && h->maxGapUs==4 && h->mask==10);
        assert(!desktop_flip_page(h,&flipQa.log[i],0,start,start+15000)); /* same page again */
        flipQa.log[i].count=0;
    }
    struct DesktopFlipTrace saved=t;
    const uint64_t next=start+FLIP_TRACE_REPORT_NS;
    desktop_flip_poll(&t,next,2);
    assert(!t.head[0].count && !t.head[1].count && t.report==next);
    desktop_flip_poll(&t,next+FLIP_TRACE_REPORT_NS,2);
    assert(!t.head[0].count && !t.head[1].count);
    desktop_flip_poll(&t,start+FLIP_TRACE_LIMIT_NS,2);
    desktop_flip_marker(&t,0,1,start+FLIP_TRACE_LIMIT_NS);
    assert(!t.start);
    t=saved;desktop_flip_marker(&t,1,0,next);assert(!t.start && t.ready);
    t=saved;desktop_flip_poll(&t,next,3);assert(!t.start);
    t=saved;desktop_flip_poll(&t,start-1,2);assert(!t.start);
    t=saved;flipQa.heads=1;desktop_flip_poll(&t,next,2);assert(!t.start);
    t=saved;flipQa.heads=2;++flipQa.generation;desktop_flip_poll(&t,next,2);assert(!t.start);
    --flipQa.generation;
    for(int e=0;e<2;++e){
        t=saved;flipQa.error=e?EPERM:EAGAIN;
        const unsigned calls=flipQa.calls;
        errno=E2BIG;desktop_flip_poll(&t,next,2);
        assert(!t.start && errno==E2BIG && flipQa.calls==calls+1);
    }
    for(unsigned test=0;test<11;++test){
        struct DesktopFlipHead h=saved.head[0];
        struct BrookGpuNvFlipLog log={.cursor=h.cursor+1,.count=1};
        struct BrookGpuNvFlipEvent *e=&log.events[0];
        *e=(struct BrookGpuNvFlipEvent){.armNs=start+15000,.completeNs=start+25000,.completes=h.seq+1,.slot=2,.serial=350};
        switch(test){
        case 0:log.dropped=1;break;
        case 1:log.count=BROOK_GPU_NV_FLIP_LOG_MAX;break;
        case 2:log.cursor=0;break;
        case 3:e->completes=1;break;
        case 4:e->completeNs=next+1;break;
        case 5:e->armNs=h.observed-1;break;
        case 6:e->serial=h.serial;break;
        case 7:e->slot=0;break;
        case 8:e->slot=4;break;
        case 9:h.seq=UINT32_MAX;e->completes=0;break;
        case 10:h.cursor=UINT64_MAX;log.cursor=0;break;
        }
        assert(!desktop_flip_page(&h,&log,0,start,next));
    }
    puts("NV flip trace QA passed");
    return 0;
}

static int nv_cursor_retry_qa(void)
{
    struct stat marker={.st_mode=S_IFREG|0600};
    assert(nv_retry_marker(&marker));
    marker.st_mode=S_IFLNK|0600;assert(!nv_retry_marker(&marker));
    marker.st_mode=S_IFIFO|0600;assert(!nv_retry_marker(&marker));
    marker.st_mode=S_IFREG|0666;assert(!nv_retry_marker(&marker));
    marker.st_mode=S_IFREG|0600;marker.st_uid=1000;assert(!nv_retry_marker(&marker));
    marker.st_uid=0;marker.st_size=1;assert(!nv_retry_marker(&marker));

    struct DesktopOverlayFrameState base={.valid=1,.width=7680,.height=2160,.cursor={.visible=1}};
    struct DesktopOverlayFrameState next=base;
    const int regional=BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL;
    next.cursor.serial++;
    assert(!nv_cursor_motion(regional,&base,&next));
    next.cursor.x=1;
    assert(nv_cursor_motion(regional,&base,&next));
    next.cursor.x=0;next.cursor.y=12;next.generation++;
    assert(nv_cursor_motion(BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS,&base,&next));
    assert(!nv_cursor_motion(BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME,&base,&next));
    assert(!nv_cursor_motion(BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING,&base,&next));
    assert(!nv_cursor_motion(BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL,&base,&next));
    assert(!nv_cursor_motion(BROOK_GPU_HANDOFF_NV_PRESENT,&base,&next));
    next.cursor.visible=0;assert(!nv_cursor_motion(regional,&base,&next));
    next.cursor.visible=1;base.valid=0;assert(!nv_cursor_motion(regional,&base,&next));

    g_nvPresentPoll=0;   /* the legacy schedule (nv-glass-present-poll off) */
    assert(nv_slot_retry_mode(regional,1,0,0)==DESKTOP_NV_SLOT_NORMAL);
    g_nvCursorRetry=1;
    assert(nv_slot_retry_mode(regional,0,0,0)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(regional,1,0,0)==DESKTOP_NV_SLOT_CURSOR && !g_nvFastRelease);
    g_nvFastRelease=1;
    assert(nv_slot_retry_mode(regional,1,0,0)==DESKTOP_NV_SLOT_FAST);
    g_nvFastRelease=g_nvCursorRetry=0;
    for(unsigned cycle=0;cycle<2;++cycle){
        unsigned maxNormal=0,maxCursor=0;
        uint64_t normal=0,cursor=0;
        for(unsigned phase=1;phase<=16667;++phase){
            const unsigned release=cycle*16667+phase;
            const unsigned a=nv_slot_ready_us(release,DESKTOP_NV_SLOT_NORMAL)-release;
            const unsigned b=nv_slot_ready_us(release,DESKTOP_NV_SLOT_CURSOR)-release;
            assert(b<=a && b<2000);
            normal+=a;cursor+=b;
            if(a>maxNormal)maxNormal=a;
            if(b>maxCursor)maxCursor=b;
        }
        assert(cursor<normal && maxNormal==15999 && maxCursor==1999);
        printf("HOST_NV_CURSOR_RETRY extra_refresh=%u mean_oversleep_us=%llu/%llu max_us=%u/%u\n",
               cycle,(unsigned long long)(normal/16667),(unsigned long long)(cursor/16667),maxNormal,maxCursor);
    }

    nv_cursor_timing(0,0,DESKTOP_NV_SLOT_NORMAL);
    nv_cursor_timing(4,33999999,DESKTOP_NV_SLOT_NORMAL);
    nv_cursor_timing(17,34000000,DESKTOP_NV_SLOT_CURSOR);
    assert(g_nvTiming.cursorFrames==3 && g_nvTiming.cursorCapped==1 && g_nvTiming.cursorRetries==21);
    assert(g_nvTiming.cursorLate==1 && g_nvTiming.cursorWaitMaxNs==34000000 && g_nvTiming.cursorWaitNs==67999999);
    assert(!g_nvTiming.earlyReleases);
    return 0;
}
static int nv_regional_retry_qa(void)
{
    const int regional=BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL;
    const int rects=BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS;
    const int other[]={BROOK_GPU_HANDOFF_NV_PRESENT,BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME,
        BROOK_GPU_HANDOFF_NV_DIRECT_REPLACEMENT,BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING,
        BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME,BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL};
    g_nvPresentPoll=0;   /* the legacy schedule (nv-glass-present-poll off) */
    assert(!g_nvRegionalRetry && nv_slot_retry_mode(regional,0,0,0)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(rects,1,0,0)==DESKTOP_NV_SLOT_NORMAL);
    g_nvRegionalRetry=1;
    for(unsigned i=0;i<sizeof(other)/sizeof(other[0]);++i)
        assert(nv_slot_retry_mode(other[i],0,0,0)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(regional,0,1,0)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(rects,0,1,0)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(regional,0,0,0)==DESKTOP_NV_SLOT_REGIONAL);
    assert(nv_slot_retry_mode(rects,1,0,0)==DESKTOP_NV_SLOT_REGIONAL);
    g_nvCursorRetry=1;
    assert(nv_slot_retry_mode(regional,1,0,0)==DESKTOP_NV_SLOT_CURSOR);
    assert(nv_slot_retry_mode(rects,0,0,0)==DESKTOP_NV_SLOT_REGIONAL);
    g_nvFastRelease=1;
    assert(nv_slot_retry_mode(regional,1,0,0)==DESKTOP_NV_SLOT_FAST);
    assert(nv_slot_retry_mode(rects,0,0,0)==DESKTOP_NV_SLOT_FAST);
    g_nvFastRelease=g_nvCursorRetry=g_nvRegionalRetry=0;
    assert(nv_slot_retry_mode(regional,0,0,0)==DESKTOP_NV_SLOT_NORMAL);
    /* nv-glass-present-poll (default on): every ordinary request, policy
     * frames included, polls a busy slot each millisecond; protected and
     * neutral transactions keep the backoff. */
    g_nvPresentPoll=1;
    assert(nv_slot_retry_mode(regional,0,0,0)==DESKTOP_NV_SLOT_FAST);
    assert(nv_slot_retry_mode(rects,1,0,0)==DESKTOP_NV_SLOT_FAST);
    assert(nv_slot_retry_mode(BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL,0,1,0)==DESKTOP_NV_SLOT_FAST);
    assert(nv_slot_retry_mode(BROOK_GPU_HANDOFF_NV_PRESENT,0,1,1)==DESKTOP_NV_SLOT_NORMAL);
    assert(nv_slot_retry_mode(BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME,0,1,1)==DESKTOP_NV_SLOT_NORMAL);
    assert(desktop_nv_slot_retry_next_us(0,DESKTOP_NV_SLOT_FAST)==1000u &&
           desktop_nv_slot_retry_next_us(1000u,DESKTOP_NV_SLOT_FAST)==1000u);
    g_nvPresentPoll=0;

    const uint64_t start=9000000000ull;
    assert(!desktop_nv_slot_retry_allowed(ESTALE,start,start));
    assert(!desktop_nv_slot_retry_allowed(EBUSY,start,start));
    assert(!desktop_nv_slot_retry_allowed(EAGAIN,start,0));
    assert(!desktop_nv_slot_retry_allowed(EAGAIN,start,start-1));
    assert(desktop_nv_slot_retry_allowed(EAGAIN,start,start+99999999));
    assert(!desktop_nv_slot_retry_allowed(EAGAIN,start,start+100000000));
    unsigned us=0,delay=0,n=0;
    while(desktop_nv_slot_retry_allowed(EAGAIN,start,start+us*1000ull)){
        delay=desktop_nv_slot_retry_next_us(delay,DESKTOP_NV_SLOT_REGIONAL);
        assert(delay==(n==0?1000u:n==1?2000u:4000u));
        us+=delay;
        ++n;assert(n<=27);
    }
    assert(us==103000 && n==27);
    printf("HOST_NV_REGIONAL_RETRY cap_us=4000 sleeps=%u elapsed_us=%u\n",n,us);
    return 0;
}
static int nv_timing_rate_qa(void)
{
    // At 60 Hz a five-second report retains all 300 samples.
    g_nvTiming.firstNs=1000000000ull;
    g_nvTiming.frames=20;
    nv_timing_report(7680,2160,1400000000ull);
    assert(g_nvTiming.frames==20);
    g_nvTiming.frames=300;
    g_nvTiming.client=300*2000ull;
    /* int30j retry line: 290 frames never retried, 10 waited 3 ms (one 17 ms). */
    g_nvTiming.retryHist[0]=290;g_nvTiming.retryHist[2]=9;g_nvTiming.retryHist[5]=1;
    g_nvTiming.retryWaitNs=9*3000000ull+17000000ull;g_nvTiming.retryWaitMaxNs=17000000ull;g_nvTiming.earlyReleases=300;
    nv_timing_report(7680,2160,6000000000ull-1);
    assert(g_nvTiming.frames==300);
    nv_timing_report(7680,2160,6000000000ull);
    assert(!g_nvTiming.frames && !g_nvTiming.client);
    g_nvTimingVerbose=1;
    g_nvTiming.firstNs=6100000000ull;
    g_nvTiming.frames=19;
    nv_timing_report(7680,2160,6420000000ull);
    assert(g_nvTiming.frames==19);
    ++g_nvTiming.frames;
    nv_timing_report(7680,2160,6440000000ull);
    assert(!g_nvTiming.frames);
    return 0;
}
static void test_stats_output(const char *prefix,const char *name,uint64_t time)
{
    static char path[192];
    const int size=snprintf(path,sizeof(path),"%s-%s.json",prefix,name);
    assert(size>0 && (size_t)size<sizeof(path));
    assert(setenv("BROOK_RENDER_STATS_PATH",path,1)==0);
    stats_init(2);
    stats_publish(time);
    assert(!g_statsOutput.failures && access(path,R_OK)==0);
}

static int rain_stats_qa(const char *prefix)
{
    glass_rain_init(&g_rain,1,0);
    g_rain.settings.driver=BROOK_RAIN_GPU;
    glass_rain_feed(&g_rain,1000000000ull,1ull<<32);
    test_stats_output(prefix,"unavailable",1000000000ull);
    g_rain.override=GLASS_RAIN_OVERRIDE_FORCED;
    g_rain.forced=0.7f;
    const uint64_t frame=glass_rain_frame(&g_rain,1100000000ull,1);
    assert(frame);
    glass_rain_submitted(&g_rain,frame);
    // Publish the intensity actually bound by the presented quad.
    glass_rain_record_presented(frame,1200000000ull,1,0.625f);
    test_stats_output(prefix,"presented",1200000000ull);
    g_rain.paused=1;
    const uint64_t cooling=glass_rain_frame(&g_rain,1300000000ull,1);
    assert(cooling && cooling!=frame);
    glass_rain_record_presented(cooling,1400000000ull,1,0.0f);
    test_stats_output(prefix,"paused",1400000000ull);
    return 0;
}

static int glass_policy_latch_qa(void)
{
    clientQa.enabled=1;
    g_nvGlass=1;
    g_nvLatchReadyBoot=1;
    g_blurPollNs=1;
    clientQa.policy=(struct BrookGpuGlassPolicy){
        .display=41,.revision=7,.version=BROOK_GPU_GLASS_POLICY_VERSION,
        .phase=BROOK_GPU_GLASS_POLICY_PENDING,.overrides=BROOK_GPU_GLASS_POLICY_LATCH,
        .active=BROOK_GPU_GLASS_POLICY_LATCH,.values=BROOK_GPU_GLASS_POLICY_LATCH};
    glass_blur_poll(2);
    g_glassPolicyPollNs=0;
    glass_blur_poll(3);
    assert(g_desktopGpuLatchRevision==7 && g_desktopGpuLatchReady);
    assert(!g_desktopGpuLatchConsumed && !clientQa.latchAcks);
    const struct BrookDesktopLayer layer={.window=2,.incarnation=7,.width=640,.height=384,
                                          .clientWidth=640,.clientHeight=384};
    struct BrookVkSceneLayer draw={0};
    K.win[1]=(struct FakeWindow){.live=1,.window=2,.incarnation=7};K.count=1;K.order[0]=1;
    struct DesktopGpuOffer *offer=client_scanout_qa_offer(0,101,1,1);
    offer->state=1;offer->uses[0]=0;
    offer->packet.width=640;offer->packet.height=384;
    offer->packet.stride=640;offer->packet.words=640u*384u;
    offer->packet.fourcc=0x34325258u;
    assert(desktop_gpu_channel_select(&g_gpuChannel,&layer,640,384,&draw,2)==offer);
    assert(g_desktopGpuLatchConsumed==7 && !clientQa.latchAcks);
    clientQa.latchAckError=EAGAIN;
    g_glassPolicyPollNs=0;
    glass_blur_poll(4);
    assert(g_desktopGpuLatchConsumed==7 && !clientQa.latchAcks);
    clientQa.latchAckError=0;
    g_glassPolicyPollNs=0;
    glass_blur_poll(5);
    assert(clientQa.latchAcks==1 && !g_desktopGpuLatchConsumed);
    assert(clientQa.latchAck.display==41 && clientQa.latchAck.revision==7 && clientQa.latchAck.enabled);
    clientQa.policyError=ENOSYS;
    g_glassPolicyPollNs=0;
    glass_blur_poll(6);
    assert(g_glassPolicyUnmatched && !g_glassPolicyKernel.overrides && !g_desktopGpuLatchRevision);
    close(offer->buffer);close(offer->fence);
    puts("HOST_GLASS_POLICY_LATCH_PASS");
    return 0;
}

static int glass_policy_stats_qa(const char *prefix)
{
    g_nvGlass=1;
    glass_rain_init(&g_rain,0,0);
    desktop_glass_policy_request(&g_glassPolicy,true,false);
    const uint64_t on=g_glassPolicy.blur_revision;
    desktop_glass_policy_handoff(&g_glassPolicy,on,true,true,true,false,10);
    test_stats_output(prefix,"no-material",20);
    desktop_glass_policy_handoff(&g_glassPolicy,on,true,true,true,true,30);
    test_stats_output(prefix,"handoff",40);
    desktop_glass_policy_request(&g_glassPolicy,false,true);
    desktop_glass_policy_handoff(&g_glassPolicy,on,true,true,true,true,50);
    test_stats_output(prefix,"pending",60);
    desktop_glass_policy_handoff(&g_glassPolicy,g_glassPolicy.blur_revision,true,true,false,false,70);
    test_stats_output(prefix,"off",80);
    return 0;
}

int main(int argc,char **argv){
    if(argc==2 && !strcmp(argv[1],"--nv-flip-trace-qa"))return nv_flip_trace_qa();
    if(argc==2 && !strcmp(argv[1],"--nv-cursor-retry-qa"))return nv_cursor_retry_qa();
    if(argc==2 && !strcmp(argv[1],"--nv-regional-retry-qa"))return nv_regional_retry_qa();
    if(argc==2 && !strcmp(argv[1],"--glass-policy-latch-qa"))return glass_policy_latch_qa();
    if(argc==3 && !strcmp(argv[1],"--glass-policy-stats-qa"))return glass_policy_stats_qa(argv[2]);
    if(argc==3 && !strcmp(argv[1],"--rain-stats-qa"))return rain_stats_qa(argv[2]);
    if(argc==2 && !strcmp(argv[1],"--nv-timing-rate-qa"))return nv_timing_rate_qa();
    if(argc==2 && !strcmp(argv[1],"--scanout-backpressure-qa"))return scanout_backpressure_qa();
    if(argc==2 && !strcmp(argv[1],"--client-scanout-qa"))return client_scanout_qa();
    if(argc==2 && !strcmp(argv[1],"--nv-direct-scanout-qa"))return nv_direct_scanout_qa();
    const char *frames=argc>1?argv[1]:"60";
    for(int n=128;n<136 && !K.intel;++n){char path[32];snprintf(path,sizeof(path),"/dev/dri/renderD%d",n);
        int fd=open(path,O_RDWR|O_CLOEXEC);if(fd<0)continue;
        char name[32]={0};struct {int a,b,c;size_t nameLen;char *name;size_t dl;char *d;size_t el;char *e;} v={0,0,0,sizeof(name)-1,name,0,0,0,0};
        if(!ioctl(fd,IOC(0x00,sizeof(v)),&v) && !strcmp(name,"i915"))K.intel=fd;else close(fd);}
    if(!K.intel){fprintf(stderr,"HOST_E2E_NO_INTEL\n");return 2;}
    K.display=7;K.backdropGeneration=3;K.overlayGeneration=1;
    for(uint32_t i=0;i<FW*FH;++i)K.backdrop[i]=0xff000000u|(i*2654435761u>>8);
    for(uint32_t i=0;i<FW*BAND;++i)K.band[i]=(i%3?0xc0000000u:0xff000000u)|(i*40503u&0xffffffu);
    for(uint32_t i=0;i<64*64;++i)K.cursor[i]=(i&1)?0x80ffffffu:0xff102030u;
    const char *delay=getenv("HOST_E2E_PRESENT_DELAY_US");K.presentDelayNs=delay?strtoull(delay,NULL,10)*1000ull:2000000ull;
    K.overlayFeedback=getenv("HOST_E2E_OVERLAY_FEEDBACK")!=NULL;K.staleBase=getenv("HOST_E2E_STALE_BASE")!=NULL;
    K.lateClose=getenv("HOST_E2E_LATE_CLOSE")!=NULL;K.game=getenv("HOST_E2E_GAME")!=NULL;
    K.gameScaled=K.game && getenv("HOST_E2E_GAME_SCALED")!=NULL;
    K.noClientKeep=getenv("HOST_E2E_OLD_KERNEL_NO_CLIENT_KEEP")!=NULL;
    K.oldSurfaces=getenv("HOST_E2E_OLD_KERNEL_NO_SURFACES")!=NULL;
    K.panelShadow=!K.oldSurfaces && !K.game && getenv("HOST_E2E_PANEL_SHADOW")!=NULL;
    K.peer=-1;K.direct=getenv("HOST_E2E_DIRECT") && strcmp(getenv("HOST_E2E_DIRECT"),"0");
    K.layers=K.direct && getenv("HOST_E2E_LAYERS") && strcmp(getenv("HOST_E2E_LAYERS"),"0");
    if(K.direct){snprintf(K.socketPath,sizeof(K.socketPath),"/tmp/brook-host-e2e-%d.sock",(int)getpid());
        setenv("BROOK_DESKTOP_GPU_SOCKET",K.socketPath,1);}
    char *args[]={"brook-desktop-renderer","--frames",(char*)frames,NULL};
    const int result=renderer_main(3,args);
    provider_drain();
    printf("HOST_E2E steps=%u presents=%u partial=%u full=%u failures=%u presented_px=%llu small_presents=%u renderer=%d\n",K.step,K.presents,
        K.partials,K.fulls,K.failures,(unsigned long long)K.presentedPixels,(unsigned)K.presentedPixelsSmall,result);
    printf("HOST_E2E_HANDOFF max_outstanding=%u overlapped_reserves=%u dependent=%u full_only=%u stale_reserves=%u rejected_presents=%u queued=%u\n",
        K.maxOutstanding,K.overlapReserves,K.dependentReserves,K.fullOnlyReserves,K.staleReserves,K.rejected,K.queued);
    unsigned bad=0;
    if(K.direct){
        /* Window 2 closed at step 9: every one of its sources must be released. */
        unsigned held=0;for(unsigned i=0;i<POOL && !K.game;++i)if(K.pool[i].busy && K.pool[i].window==2)++held;
        printf("HOST_E2E_DIRECT offers=%u safes=%u presented=%u bad_replies=%u early_safes=%u closed_window_held=%u direct_layers=%llu\n",
            K.offers,K.safes,K.presentedReplies,K.badReplies,K.earlySafes,held,(unsigned long long)g_gpuDirectLayers);
        if(K.badReplies || K.earlySafes || held || !g_gpuDirectLayers || !K.safes || !K.presentedReplies)++bad;
        if(K.layers || K.gameScaled){printf("HOST_E2E_LAYERS layered_offers=%u\n",K.layeredOffers);if(!K.layeredOffers)++bad;}
    }
    printf("HOST_E2E_STATS pipeline=%u submitted_in_flight=%llu/%llu carried=%llu rebased=%llu wait_full=%llu full_forced=%llu forced_in_flight=%llu present_failures=%llu\n",
        g_pipeline,(unsigned long long)g_stats.pipeline.submitted[0],(unsigned long long)g_stats.pipeline.submitted[1],
        (unsigned long long)g_stats.pipeline.carried,(unsigned long long)g_stats.pipeline.rebased,(unsigned long long)g_stats.pipeline.waitFull,
        (unsigned long long)g_stats.fullForced.total,(unsigned long long)g_stats.fullForced.inFlight,(unsigned long long)g_stats.presentFailures);
    {const struct DesktopStatsWork *d=&g_stats.cls[DESKTOP_STATS_DIRECT].work,*n=&g_stats.cls[DESKTOP_STATS_NONDIRECT].work;
     const uint64_t frames=d->frames+n->frames;
     printf("HOST_E2E_WORK frames=%llu damage_px_avg=%llu shaded_px_avg=%llu layers_avg_x100=%llu presented_px_avg=%llu\n",(unsigned long long)frames,
        (unsigned long long)(frames?(d->damagePixels+n->damagePixels)/frames:0),(unsigned long long)(frames?(d->pixelsShaded+n->pixelsShaded)/frames:0),
        (unsigned long long)(frames?100*(d->layersDrawn+n->layersDrawn)/frames:0),(unsigned long long)(K.presents?K.presentedPixels/K.presents:0));}
    if(K.game){printf("HOST_E2E_GAME presents_over_game_rect=%u scaled=%d\n",K.gameOver,K.gameScaled);if(K.gameOver)++bad;}
    if(getenv("HOST_E2E_EXPECT_PIPELINE")){
        /* Overlap really happened, nothing was forced full or refused because
         * a frame was in flight, and the kernel never rejected a present. */
        if(g_pipeline!=2 || K.maxOutstanding<2 || !K.overlapReserves || !g_stats.pipeline.submitted[1] || !g_stats.pipeline.carried ||
           g_stats.fullForced.inFlight || K.fullOnlyReserves>K.fulls || (!K.staleBase && (K.rejected || g_stats.presentFailures)))++bad;
        /* Full frames only where no partial baseline exists: the first frame
         * and the backdrop change. */
        if(K.fulls>(K.staleBase?3u:2u))++bad;
    }
    printf("HOST_E2E_IDLE idle_polls=%llu overlay_bumps=%u overlay_captures=%llu stale_base_rejects=%u present_failures=%llu\n",
        (unsigned long long)g_stats.idleSkips,K.overlayBumps,(unsigned long long)g_stats.overlayCaptures,K.staleBaseRejects,(unsigned long long)g_stats.presentFailures);
    if(K.lateClose){uint64_t shown=0;
        for(unsigned i=0;i<DESKTOP_STATS_WINDOWS;++i)if(g_stats.windows[i].lastUse && g_stats.windows[i].window==4 && g_stats.windows[i].lastGpu)
            shown=g_stats.windows[i].displayed;
        printf("HOST_E2E_LATE_WINDOW gpu_displayed=%llu\n",(unsigned long long)shown);
        if(shown<5)++bad;}
    printf("HOST_E2E_CHROME keeps=%u keep_misses=%u captures=%u span_captures=%u surface_queries=%u shadows=%llu opaque_spans=%llu\n",
        K.chromeKeeps,K.chromeKeepMisses,K.chromeCaptures,K.chromeSpanCaptures,K.surfaceQueries,g_surfaceStats.shadows,g_surfaceStats.opaqueSpans);
    /* Records on: shadows drawn, spans captured and opaque; refused (old kernel): none of it. */
    if(!K.oldSurfaces && (!K.chromeSpanCaptures || !g_surfaceStats.shadows || (g_quadSubmitted && g_chromeSpans && !g_surfaceStats.opaqueSpans)))++bad;
    if(K.panelShadow && !g_overlayRecordCaptures)++bad;
    if(K.oldSurfaces && (K.chromeSpanCaptures || g_surfaceStats.shadows || g_surfaceStats.opaqueSpans || g_surfaceRecords))++bad;
    printf("HOST_E2E_CLIENT keeps=%u keep_misses=%u captures=%u bytes_copied=%llu\n",K.clientKeeps,K.clientKeepMisses,K.clientCaptures,K.clientBytes);
    /* Unchanged CPU windows are kept; published changes (steps 3 and the
     * random pixel edits) force refused keeps. */
    if(getenv("HOST_E2E_EXPECT_CLIENT_KEEP") && (K.clientKeeps<=K.clientCaptures || !K.clientKeepMisses))++bad;
    /* Unchanged chrome is kept, not recaptured; the title change (step 8)
     * forces at least one refused keep. */
    if(getenv("HOST_E2E_EXPECT_CHROME_KEEP") && (K.chromeKeeps<=K.chromeCaptures || !K.chromeKeepMisses))++bad;
    if(getenv("HOST_E2E_MIN_IDLE") && g_stats.idleSkips<strtoull(getenv("HOST_E2E_MIN_IDLE"),NULL,10))++bad;
    if(getenv("HOST_E2E_MAX_FAILURES") && g_stats.presentFailures>strtoull(getenv("HOST_E2E_MAX_FAILURES"),NULL,10))++bad;
    /* The experimental path reports blur only once the atlas is ready. */
    printf("HOST_E2E_CAPS reports=%u requested=%#lx\n",K.capsReports,(unsigned long)K.capsRequested);
    if(!K.oldSurfaces){
        const unsigned blur=g_backdropBlur && g_quadSubmitted?BROOK_DESKTOP_CAP_BACKDROP_BLUR:0;
        const unsigned expected=blur | (blur && g_rain.enabled?BROOK_DESKTOP_CAP_GLASS_FRAME_EDGES:0);
        if(K.capsReports!=(blur?2u:1u) || K.capsRequested!=(long)expected)++bad;
    }
    if(bad)printf("HOST_E2E_EXPECTATION_FAILED\n");
    else if(!K.failures && !result)printf("HOST_E2E_PASS\n");
    if(K.direct)unlink(K.socketPath);
    return result || K.failures || bad?1:0;
}
