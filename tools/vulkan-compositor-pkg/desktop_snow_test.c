#define _GNU_SOURCE
#include "desktop_snow.h"
#include <assert.h>
#include <stdio.h>

static uint32_t known_event;
static uint32_t lifecycle(uint32_t window,uint64_t incarnation)
{
    return window==4 && incarnation==7?known_event:BROOK_DESKTOP_SNOW_UNKNOWN;
}

static uint64_t prepare(struct DesktopSnow *snow,struct SnowPassFrame *plan,
    struct BrookWeatherPreferences prefs,uint64_t tick,const struct DesktopSnowLedgeInput *ledges,
    unsigned count,int pause,double prefill)
{
    const struct QuadRect blocker={200,150,1800,850};
    const unsigned z=2;
    const struct DesktopSnowStyle style=desktop_snow_style();
    return desktop_snow_prepare(snow,plan,&prefs,&style,ledges,count,&blocker,&z,1,3840,2160,4,
                                tick,pause,0,prefill,lifecycle);
}

int main(void)
{
    static struct DesktopSnow snow;
    static struct SnowPassFrame plan;
    desktop_snow_set_outputs(&snow,NULL,0,3840,2160);
    struct BrookWeatherPreferences prefs=brook_weather_defaults();
    uint64_t now=1000000000ull;
    assert(!prepare(&snow,&plan,prefs,now,NULL,0,0,-1) && !plan.batch_count);
    prefs.kind=BROOK_WEATHER_SNOW;
    const struct DesktopSnowLedgeInput ledge={
        .surface={.kind=BROOK_DESKTOP_SURFACE_FRAME,.window=4,.incarnation=7,
                  .x=200,.y=150,.width=1600,.height=700,.opacity=255},
        .layer=3
    };
    assert(prepare(&snow,&plan,prefs,now,&ledge,1,0,1));
    assert(plan.batch_count==1 && plan.batches[0].kind==SNOW_CAP && plan.batches[0].before_layer==3);
    desktop_snow_retire(&snow,snow.revision,1);
    assert(prepare(&snow,&plan,prefs,now+=1000000000ull,&ledge,1,0,1));
    assert(plan.batch_count>1 && plan.batches[0].kind==SNOW_AIR && plan.batches[0].before_layer==1);
    for (unsigned i=0;i<plan.batch_count;++i) if (plan.batches[i].kind==SNOW_AIR) {
        const struct SnowBatch *b=&plan.batches[i];
        for (unsigned j=0;j<b->clip_count;++j)
            assert(quad_rect_empty(quad_rect_intersect(plan.clips[b->clip_start+j],
                                                      (struct QuadRect){200,150,1800,850})));
    }
    const uint64_t revision=snow.revision;
    desktop_snow_submit(&snow,revision);
    assert(!prepare(&snow,&plan,prefs,now+1000000ull,&ledge,1,0,1));
    desktop_snow_retire(&snow,revision,0);
    assert(prepare(&snow,&plan,prefs,now+=2000000ull,&ledge,1,0,1)==revision);
    desktop_snow_retire(&snow,revision,1);
    assert(!snow.owed.count && snow.frames==2);

    const uint64_t beforePause=snow.clock;
    assert(!prepare(&snow,&plan,prefs,now+=10000000000ull,&ledge,1,1,1));
    assert(!plan.batch_count && snow.clock==beforePause && snow.paused);
    (void)prepare(&snow,&plan,prefs,now+=10000000000ull,&ledge,1,0,1);
    assert(snow.clock==beforePause && !snow.paused);
    desktop_snow_retire(&snow,snow.revision,1);

    snow.shower.falling=0;
    snow.shower.remaining=360;
    snow.shower.density=0;
    (void)prepare(&snow,&plan,prefs,now+=3000000ull,&ledge,1,0,1);
    desktop_snow_retire(&snow,snow.revision,1);
    assert(!prepare(&snow,&plan,prefs,now+=500000000ull,&ledge,1,0,1));
    assert(plan.batch_count==1 && plan.batches[0].kind==SNOW_CAP);
    assert(desktop_snow_throttle(&snow,3840,2160));
    assert(!snow.footprint.count && snow.paused && snow.owed.count);
    desktop_snow_retire(&snow,snow.revision,1);
    assert(!desktop_snow_throttle(&snow,3840,2160));
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,&ledge,1,0,1);

    struct DesktopSnowLedgeInput snapped=ledge;
    snapped.surface.y=0;
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,&snapped,1,0,-1);
    assert(snow.ledge_count==1 && !snow.particles);
    (void)prepare(&snow,&plan,prefs,now+=250000000ull,&snapped,1,0,-1);
    assert(!snow.ledge_count && !snow.particles);
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,&ledge,1,0,1);

    known_event=BROOK_DESKTOP_SNOW_MINIMIZED;
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,NULL,0,0,-1);
    assert(snow.ledge_count==1 && snow.particles==0);
    (void)prepare(&snow,&plan,prefs,now+=200000000ull,NULL,0,0,-1);
    assert(snow.ledge_count==0 && snow.particles==0);
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,&ledge,1,0,-1);
    assert(snow.ledge_count==0); // restore starts bare
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,NULL,0,0,-1);
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,&ledge,1,0,1);
    known_event=BROOK_DESKTOP_SNOW_CLOSED;
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,NULL,0,0,-1);
    assert(snow.ledge_count==0 && snow.particles>0 && snow.particles<=120);
    assert(plan.batches[plan.batch_count-1].kind==SNOW_BURST && plan.batches[plan.batch_count-1].before_layer==4);

    prefs.kind=BROOK_WEATHER_RAIN;
    (void)prepare(&snow,&plan,prefs,now+=50000000ull,NULL,0,0,-1);
    assert(snow.leaving);
    (void)prepare(&snow,&plan,prefs,now+=4000000000ull,NULL,0,0,-1);
    assert(!snow.leaving && !plan.batch_count);
    desktop_snow_retire(&snow,snow.revision,1);
    assert(!prepare(&snow,&plan,prefs,now+=1000000000ull,NULL,0,0,-1));
    printf("SNOW_DESKTOP_HOST_PASS state_bytes=%zu plan_bytes=%zu\n",sizeof(snow),sizeof(plan));
}
