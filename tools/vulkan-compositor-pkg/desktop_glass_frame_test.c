#include "desktop_chrome_spans.h"
#include "desktop_glass_frame.h"

#include <assert.h>
#include <stdio.h>

static const struct QuadRect outer={-2,10,218,170},hole={2,38,214,166};
static const struct QuadRect taskbar={0,170,256,180},popup={48,116,96,168};
static const struct BrookDesktopSurface frame={
    .kind=BROOK_DESKTOP_SURFACE_FRAME,.material=BROOK_DESKTOP_MATERIAL_GLASS,.level=8,
    .x=-2,.y=10,.width=220,.height=160,.clientX=2,.clientY=38,.clientWidth=212,.clientHeight=128
};

static int same_rect(struct QuadRect a,struct QuadRect b)
{
    return quad_rect_contains(a,b) && quad_rect_contains(b,a);
}

static void layer(uint32_t *scene,unsigned index,struct QuadRect r,int opaque)
{
    const unsigned width=(unsigned)(r.x1-r.x0),height=(unsigned)(r.y1-r.y0);
    const struct BrookVkSceneLayer l={0,width,width,height,0,0,width,height,
        r.x0,r.y0,width,height,0,0,scene[0],scene[1],
        255u | BROOK_VK_STRAIGHT_ALPHA | (opaque?BROOK_VK_OPAQUE_SOURCE:0)};
    memcpy(scene+BROOK_VK_SCENE_HEADER+index*BROOK_VK_LAYER_WORDS,&l,sizeof(l));
}

static struct QuadBackdrop frame_plan(int tracked,int withEdges,int withHole)
{
    uint32_t scene[BROOK_VK_SCENE_HEADER+8*BROOK_VK_LAYER_WORDS]={256,180,0,0};
    struct QuadRect holes[8]={0};
    const uint64_t keys[8]={1,2,3,3,3,3,4,5};
    struct QuadBackdrop plan={0};
    struct DesktopGlassFrameEdges edges={0};

    layer(scene,0,(struct QuadRect){0,0,256,180},1);
    layer(scene,1,hole,1);
    unsigned count=2;
    if(tracked){
        const struct BrookDesktopLayer client={.window=1,.incarnation=2,.clientX=2,.clientY=38,
            .clientWidth=212,.clientHeight=128};
        const struct BrookDesktopLayer chrome={.window=1,.incarnation=2,.clientX=-2,.clientY=10,
            .width=220,.height=160};
        struct DesktopChromeSpan spans[4];
        unsigned n=desktop_chrome_spans(&client,&chrome,spans);
        assert(n==4);
        for(unsigned i=0;i<n;++i){
            const struct DesktopChromeSpan s=spans[i];
            const int32_t x=outer.x0+(int32_t)s.x,y=outer.y0+(int32_t)s.y;
            const struct QuadRect r={x,y,x+(int32_t)s.width,y+(int32_t)s.height};
            layer(scene,count,r,0);
            desktop_glass_frame(&plan,withEdges?&edges:NULL,&frame,hole,r,count++,1);
        }
        /* An extra output-layer clip trims the left edge to one pixel. */
        scene[BROOK_VK_SCENE_HEADER+4*BROOK_VK_LAYER_WORDS+12]=1;
    }else{
        layer(scene,count,outer,0);
        if(withHole)holes[count]=hole;
        scene[BROOK_VK_SCENE_HEADER+count*BROOK_VK_LAYER_WORDS+12]=1;
        desktop_glass_frame(&plan,withEdges?&edges:NULL,&frame,hole,outer,count++,1);
    }
    layer(scene,count,taskbar,0);
    quad_backdrop_add(&plan,taskbar,count,count,2);
    ++count;
    layer(scene,count,popup,0);
    quad_backdrop_add(&plan,popup,count,count,2);
    scene[2]=++count;
    assert(edges.count==(withEdges?3u:0u));
    assert(quad_backdrop_layout_edges(&plan,scene,holes,keys,edges.tiles,edges.count));
    return plan;
}

static void check_frame_plan(int tracked,int withHole)
{
    const struct QuadRect expected[]={{1,10,218,38},taskbar,popup,
        {1,38,2,166},{214,38,217,166},{1,166,217,169}};
    const struct QuadBackdrop before=frame_plan(tracked,0,withHole);
    const struct QuadBackdrop after=frame_plan(tracked,1,withHole);
    assert(before.count==3 && after.count==6);
    for(unsigned i=0;i<before.count;++i){
        assert(after.tiles[i].key==before.tiles[i].key);
        assert(after.tiles[i].base==before.tiles[i].base);
        assert(same_rect(after.tiles[i].atlas,before.tiles[i].atlas));
    }
    for(unsigned i=0;i<sizeof(expected)/sizeof(expected[0]);++i){
        unsigned match=0;
        for(unsigned j=0;j<after.count;++j)match+=same_rect(expected[i],after.tiles[j].screen);
        /* The tracked layer clip applies to the left edge alone. */
        if(tracked && (i==0 || i==5)){
            struct QuadRect r=expected[i];
            r.x0=0;
            for(unsigned j=0;j<after.count;++j)match+=same_rect(r,after.tiles[j].screen);
        }
        assert(match==1);
    }
    for(unsigned i=0;i<after.count;++i){
        assert(quad_rect_empty(quad_rect_intersect(hole,after.tiles[i].screen)) || i==2);
        assert(after.tiles[i].rainMist==(i>=3));
        for(unsigned j=0;j<i;++j)
            assert(quad_rect_empty(quad_rect_intersect(after.tiles[i].atlas,after.tiles[j].atlas)));
    }
}

static void check_unrecognized(void)
{
    struct QuadBackdrop plan={0};
    struct DesktopGlassFrameEdges edges={0};
    struct BrookDesktopSurface surface=frame;
    surface.material=BROOK_DESKTOP_MATERIAL_OPAQUE;
    desktop_glass_frame(&plan,&edges,&surface,hole,outer,3,1);
    assert(!plan.count && !edges.count);
    surface=frame;
    desktop_glass_frame(&plan,&edges,&surface,(struct QuadRect){3,38,214,166},outer,3,1);
    assert(plan.count==1 && !edges.count);
    plan.count=0;
    desktop_glass_frame(&plan,&edges,&surface,(struct QuadRect){0},outer,3,1);
    assert(plan.count==1 && !edges.count);
    plan.count=0;
    surface.kind=BROOK_DESKTOP_SURFACE_CAPTION_BLOCK;
    desktop_glass_frame(&plan,&edges,&surface,hole,outer,3,1);
    assert(plan.count==1 && !edges.count && same_rect(plan.tiles[0].screen,outer));
}

static void check_budget(void)
{
    uint32_t scene[BROOK_VK_SCENE_HEADER+(QUAD_BACKDROP_TILES+3)*BROOK_VK_LAYER_WORDS]={4096,4096,6,0};
    uint64_t keys[QUAD_BACKDROP_TILES+3]={0};
    struct QuadBackdrop primaries={0};
    layer(scene,0,(struct QuadRect){0,0,4096,4096},1);
    for(unsigned i=1;i<=3;++i){
        const struct QuadRect r={0,(int32_t)i*800,4096,(int32_t)i*800+1000};
        layer(scene,i,r,0);
        quad_backdrop_add(&primaries,r,i,i,8);
    }
    const struct QuadRect small={0,0,15,200},big={20,0,30,1600};
    layer(scene,4,small,0);
    layer(scene,5,big,0);
    const struct QuadBackdropTile edges[]={
        {.screen=small,.layer=4,.below=4,.radius=8},
        {.screen=big,.layer=5,.below=5,.radius=8}
    };
    struct QuadBackdrop augmented=primaries;
    assert(quad_backdrop_layout(&primaries,scene,NULL,keys));
    assert(quad_backdrop_layout_edges(&augmented,scene,NULL,keys,edges,2));
    assert(primaries.count==3 && augmented.count==4);
    assert(same_rect(augmented.tiles[3].screen,small));
    for(unsigned i=0;i<primaries.count;++i){
        assert(augmented.tiles[i].key==primaries.tiles[i].key);
        assert(augmented.tiles[i].base==1);
    }

    /* An opaque higher layer entirely hides the small optional strip. */
    scene[2]=7;
    layer(scene,6,small,1);
    assert(quad_backdrop_layout_edges(&primaries,scene,NULL,keys,edges,2) && primaries.count==3);

    scene[0]=scene[1]=256;
    scene[2]=QUAD_BACKDROP_TILES+2;
    primaries=(struct QuadBackdrop){0};
    layer(scene,0,(struct QuadRect){0,0,256,256},1);
    const struct QuadRect dense={0,0,4,4};
    for(unsigned i=1;i<=QUAD_BACKDROP_TILES;++i){
        layer(scene,i,dense,0);
        quad_backdrop_add(&primaries,dense,i,i,2);
    }
    layer(scene,QUAD_BACKDROP_TILES+1,dense,0);
    const struct QuadBackdropTile last={.screen=dense,.layer=QUAD_BACKDROP_TILES+1,.below=1,.radius=2};
    assert(quad_backdrop_layout_edges(&primaries,scene,NULL,keys,&last,1));
    assert(primaries.count==QUAD_BACKDROP_TILES);
}

static void check_mist_threshold(void)
{
    uint32_t scene[BROOK_VK_SCENE_HEADER+4*BROOK_VK_LAYER_WORDS]={512,256,4,0};
    uint64_t keys[4]={0};
    struct QuadBackdrop plan={0};
    layer(scene,0,(struct QuadRect){0,0,512,256},1);
    const struct QuadRect strips[]={{0,0,7,50},{20,0,28,50},{-32,61,2,90}};
    for(unsigned i=0;i<3;++i){
        layer(scene,i+1,strips[i],0);
        quad_backdrop_add(&plan,strips[i],i+1,1,2);
    }
    assert(quad_backdrop_layout(&plan,scene,NULL,keys) && plan.count==3);
    assert(plan.tiles[0].rainMist && !plan.tiles[1].rainMist);
    // This was broad material before output clipping.
    assert(plan.tiles[2].screen.x1-plan.tiles[2].screen.x0==2 && !plan.tiles[2].rainMist);
}

int main(void)
{
    check_frame_plan(0,0);
    check_frame_plan(0,1);
    check_frame_plan(1,0);
    check_unrecognized();
    check_budget();
    check_mist_threshold();
    puts("DESKTOP_GLASS_FRAME_PASS");
}
