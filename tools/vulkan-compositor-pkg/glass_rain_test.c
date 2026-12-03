#include "glass_rain.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

#define MS 1000000ull
#define S 1000000000ull
static uint64_t word(unsigned cpu,int gpuValid,unsigned gpu){
    return (uint64_t)cpu|((uint64_t)gpu<<16)|(1ull<<32)|(gpuValid?1ull<<33:0);
}

static void parse(void){
    float f=-1.0f;
    assert(glass_rain_parse(NULL,0,&f)==GLASS_RAIN_AUTO);
    assert(glass_rain_parse("auto\n",5,&f)==GLASS_RAIN_AUTO);
    assert(glass_rain_parse("0\n",2,&f)==GLASS_RAIN_OFF);
    assert(glass_rain_parse("0.0",3,&f)==GLASS_RAIN_OFF);
    assert(glass_rain_parse(" 0.7 \n",6,&f)==GLASS_RAIN_FORCED && fabsf(f-0.7f)<1e-6f);
    assert(glass_rain_parse("1",1,&f)==GLASS_RAIN_FORCED && f==1.0f);
    assert(glass_rain_parse("1.5",3,&f)==GLASS_RAIN_AUTO);
    assert(glass_rain_parse("-0.2",4,&f)==GLASS_RAIN_AUTO);
    assert(glass_rain_parse("rain",4,&f)==GLASS_RAIN_AUTO);
    assert(glass_rain_parse("nan",3,&f)==GLASS_RAIN_AUTO);
}

static void load_word(void){
    assert(glass_rain_load_sample(0)<0.0f);                       /* older kernel: nothing */
    assert(fabsf(glass_rain_load_sample(word(300,0,900))-0.3f)<1e-6f); /* GPU not valid: CPU only */
    assert(fabsf(glass_rain_load_sample(word(300,1,900))-0.9f)<1e-6f); /* max(CPU, GPU) */
    assert(fabsf(glass_rain_load_sample(word(700,1,200))-0.7f)<1e-6f);
    assert(glass_rain_load_sample(word(4000,1,0))==1.0f);
}

/* Exponential smoothing with tau = 6 s, independent of the sampling rate. */
static void smoothing(void){
    struct GlassRain a,b;glass_rain_init(&a,1,0);glass_rain_init(&b,1,0);
    glass_rain_feed(&a,1*S,0.0f);glass_rain_feed(&b,1*S,0.0f);
    assert(a.load==0.0f);
    for(uint64_t t=1*S+16*MS;t<=7*S;t+=16*MS)glass_rain_feed(&a,t,1.0f);   /* 60 Hz polls */
    glass_rain_feed(&b,1*S+500*MS,1.0f);
    for(uint64_t t=1*S+500*MS;t<=7*S;t+=500*MS)glass_rain_feed(&b,t,1.0f); /* 2 Hz samples */
    /* After one tau about 63 % of the step, either way. */
    const float want=1.0f-expf(-1.0f);
    assert(fabsf(a.load-want)<0.01f && fabsf(b.load-want)<0.01f);
    for(uint64_t t=7*S;t<=40*S;t+=16*MS)glass_rain_feed(&a,t,1.0f);
    assert(a.load>0.99f);
    /* A step down eases out the same way. */
    for(uint64_t t=40*S+16*MS;t<=46*S;t+=16*MS)glass_rain_feed(&a,t,0.0f);
    assert(fabsf(a.load-expf(-1.0f))<0.015f);
    /* A long gap (renderer stalled, or the glass hidden for a minute) restarts from the sample. */
    glass_rain_feed(&a,200*S,0.5f);
    assert(a.load==0.5f);
    glass_rain_feed(&a,201*S,-1.0f);          /* no sample: unchanged */
    assert(a.load==0.5f);
}

static void target(void){
    struct GlassRain r;glass_rain_init(&r,1,0);
    assert(glass_rain_target(&r)==0.0f);      /* no load yet */
    glass_rain_feed(&r,1,0.05f);
    assert(glass_rain_target(&r)==0.0f);      /* quiet desktop: dry */
    r.load=GLASS_RAIN_LOAD_LOW;assert(glass_rain_target(&r)==0.0f);
    r.load=0.5f;const float mid=glass_rain_target(&r);assert(mid>0.3f && mid<0.7f);
    r.load=0.95f;assert(glass_rain_target(&r)==1.0f);
    r.mode=GLASS_RAIN_OFF;assert(glass_rain_target(&r)==0.0f);
    r.mode=GLASS_RAIN_FORCED;r.forced=0.3f;r.load=0.0f;assert(glass_rain_target(&r)==0.3f);
    r.enabled=0;assert(glass_rain_target(&r)==0.0f); /* boot feature off wins */
}

/* Damage: at most 30 Hz while raining, none without glass, one clearing
 * frame when it stops, then nothing. */
static void frames(void){
    struct GlassRain r;glass_rain_init(&r,1,0);
    unsigned n=0;
    for(uint64_t t=0;t<10*S;t+=1*MS)n+=glass_rain_frame(&r,t,1);   /* dry: never */
    assert(n==0 && r.drawn==0.0f);
    r.mode=GLASS_RAIN_FORCED;r.forced=0.5f;
    uint64_t last=0;n=0;
    for(uint64_t t=10*S;t<20*S;t+=1*MS)if(glass_rain_frame(&r,t,1)){
        glass_rain_presented(&r,t);
        if(n)assert(t-last>=GLASS_RAIN_FRAME_NS);
        last=t;++n;
        assert(r.drawn==0.5f && r.time>=0.0f && r.time<256.0f);
    }
    assert(n>=295 && n<=300);
    /* 60 Hz polls: every other poll. */
    n=0;for(uint64_t t=20*S;t<21*S;t+=16666667ull)if(glass_rain_frame(&r,t,1)){glass_rain_presented(&r,t);++n;}
    assert(n>=29 && n<=31);
    /* No glass on screen (fullscreen game): no damage, values kept. */
    n=0;for(uint64_t t=21*S;t<25*S;t+=1*MS)n+=glass_rain_frame(&r,t,0);
    assert(n==0 && r.drawn==0.5f);
    /* Glass back: drawn at once. */
    assert(glass_rain_frame(&r,25*S,1)==1);glass_rain_presented(&r,25*S);
    /* A deferred rain frame is asked for again at the next poll. */
    assert(glass_rain_frame(&r,25*S+40*MS,1)==1);
    assert(glass_rain_frame(&r,25*S+56*MS,1)==1);glass_rain_presented(&r,25*S+56*MS);
    assert(glass_rain_frame(&r,25*S+72*MS,1)==0);
    /* Off: one clearing frame (again until it is presented), then idle. */
    r.mode=GLASS_RAIN_OFF;
    assert(glass_rain_frame(&r,25*S+100*MS,1)==1 && r.drawn==0.0f);
    assert(glass_rain_frame(&r,25*S+116*MS,1)==1 && r.drawn==0.0f);
    glass_rain_presented(&r,25*S+116*MS);
    n=0;for(uint64_t t=26*S;t<30*S;t+=1*MS)n+=glass_rain_frame(&r,t,1);
    assert(n==0);
    /* At or below the threshold counts as dry. */
    r.mode=GLASS_RAIN_FORCED;r.forced=GLASS_RAIN_MIN;
    assert(!glass_rain_frame(&r,31*S,1));
    /* Auto: load ramps the rain in gradually; time wraps every 256 s. */
    glass_rain_init(&r,1,0);
    float prev=0.0f;int started=0;
    for(uint64_t t=0;t<60*S;t+=16*MS){
        glass_rain_feed(&r,t,t<1*S?0.0f:1.0f);
        if(glass_rain_frame(&r,t,1)){
            glass_rain_presented(&r,t);
            assert(r.drawn>=prev-1e-6f);
            if(!started){started=1;assert(r.drawn<0.05f && t>1*S);}
            prev=r.drawn;
        }
    }
    assert(started && prev>0.99f);
    /* A focused fullscreen client pauses auto rain: one dry frame clears the
     * drops, then nothing until it loses focus. Forced rain is unaffected. */
    r.paused=1;
    assert(glass_rain_frame(&r,61*S,1)==1 && r.drawn==0.0f);glass_rain_presented(&r,61*S);
    n=0;for(uint64_t t=61*S+16*MS;t<62*S;t+=16*MS){glass_rain_feed(&r,t,1.0f);n+=glass_rain_frame(&r,t,1);}
    assert(n==0);
    r.paused=0;assert(glass_rain_frame(&r,62*S,1)==1 && r.drawn>0.99f);
    r.mode=GLASS_RAIN_FORCED;r.forced=0.5f;r.paused=1;assert(glass_rain_target(&r)==0.5f);
    glass_rain_init(&r,1,5*S);r.mode=GLASS_RAIN_FORCED;r.forced=1.0f;
    assert(glass_rain_frame(&r,5*S+256*S+1500*MS,1) && fabsf(r.time-1.5f)<1e-3f);
}

int main(void){
    parse();load_word();smoothing();target();frames();
    printf("GLASS_RAIN_TEST_PASS\n");
    return 0;
}
