#define _POSIX_C_SOURCE 200809L
#include "glass_rain.h"
#include "glass_rain_preferences_file.h"
#include <assert.h>
#include <stdio.h>

#define MS 1000000ull
#define S (1000*MS)

static uint64_t sample(unsigned cpu,int cpuValid,unsigned gpu,int gpuValid)
{
    return cpu | (uint64_t)gpu<<16 | (uint64_t)!!cpuValid<<32 | (uint64_t)!!gpuValid<<33;
}

static void debug_override(void)
{
    float value=0;
    assert(glass_rain_parse_override(NULL,0,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("junk",4,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("auto\n",5,&value)==GLASS_RAIN_OVERRIDE_AUTO);
    assert(glass_rain_parse_override("0\n",2,&value)==GLASS_RAIN_OVERRIDE_OFF);
    assert(glass_rain_parse_override(" 0.7 \n",6,&value)==GLASS_RAIN_OVERRIDE_FORCED && fabsf(value-0.7f)<1e-6f);
    assert(glass_rain_parse_override("1.5",3,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("nan",3,&value)==GLASS_RAIN_OVERRIDE_NONE);
    assert(glass_rain_parse_override("0.7\0junk",8,&value)==GLASS_RAIN_OVERRIDE_NONE);
}

static void drivers_and_modes(void)
{
    struct GlassRain rain;
    glass_rain_init(&rain,1,0);
    assert(rain.settings.mode==BROOK_RAIN_ON && rain.settings.scale==100);
    assert(!glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    glass_rain_feed(&rain,S,sample(95,1,999,1));
    assert(glass_rain_target(&rain)==1);  // System uses the maximum.
    rain.settings.driver=BROOK_RAIN_CPU;
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    rain.settings.driver=BROOK_RAIN_GPU;
    for(unsigned scale=0;scale<=200;scale=scale?scale*2:50){
        rain.settings.scale=scale;
        assert(glass_rain_target(&rain)==fminf((float)scale/100,1));
    }
    rain.settings.scale=50;
    glass_rain_feed(&rain,2*S,sample(999,1,999,0));
    assert(!glass_rain_source_available(&rain) && glass_rain_target(&rain)==0);
    assert(!strcmp(glass_rain_status(&rain),"load-unavailable"));
    rain.settings.driver=BROOK_RAIN_SYSTEM;
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0.5);
    glass_rain_feed(&rain,3*S,sample(999,0,999,1));
    assert(glass_rain_source_available(&rain) && glass_rain_target(&rain)==0.5);
    rain.settings.mode=BROOK_RAIN_OFF;
    assert(glass_rain_target(&rain)==0);
    assert(!glass_rain_tile_eligible(&rain,0,0) && !glass_rain_tile_eligible(&rain,1,1));
    rain.settings.mode=BROOK_RAIN_APP_DECIDES;
    assert(glass_rain_target(&rain)==0.5);
    assert(!glass_rain_tile_eligible(&rain,0,0) && !glass_rain_tile_eligible(&rain,1,0));
    assert(glass_rain_tile_eligible(&rain,1,1));
    rain.settings.mode=BROOK_RAIN_ALWAYS;
    assert(glass_rain_target(&rain)==0.5);
    assert(glass_rain_tile_eligible(&rain,0,0) && glass_rain_tile_eligible(&rain,1,1));
    assert(!glass_rain_tile_eligible(&rain,1,0));
    rain.settings.scale=0;
    assert(glass_rain_target(&rain)==0);
    rain.settings.scale=200;
    assert(glass_rain_target(&rain)==1);
    rain.override=GLASS_RAIN_OVERRIDE_OFF;
    assert(glass_rain_target(&rain)==0);
    rain.settings.mode=BROOK_RAIN_OFF;
    rain.settings.driver=BROOK_RAIN_CPU;
    rain.settings.scale=0;
    rain.override=GLASS_RAIN_OVERRIDE_AUTO;
    assert(glass_rain_target(&rain)==1); // Debug auto picks System and 100%.
    rain.override=GLASS_RAIN_OVERRIDE_FORCED;
    rain.forced=0.7f;
    assert(glass_rain_target(&rain)==0.7f);
    rain.paused=1;
    assert(glass_rain_target(&rain)==0 && glass_rain_effective_override(&rain)==GLASS_RAIN_OVERRIDE_NONE);
    rain.paused=0;rain.enabled=0;
    assert(glass_rain_target(&rain)==0 && glass_rain_effective_override(&rain)==GLASS_RAIN_OVERRIDE_NONE);
}

static void smoothing(void)
{
    struct GlassRain a,b;
    glass_rain_init(&a,1,0);
    glass_rain_init(&b,1,0);
    glass_rain_feed(&a,S,sample(0,1,0,0));
    glass_rain_feed(&b,S,sample(0,1,0,0));
    for(uint64_t t=S+10*MS;t<=7*S;t+=10*MS)
        glass_rain_feed(&a,t,sample(1000,1,0,0));
    for(uint64_t t=S+500*MS;t<=7*S;t+=500*MS)
        glass_rain_feed(&b,t,sample(1000,1,0,0));
    assert(fabsf(a.load[BROOK_RAIN_SYSTEM].value-b.load[BROOK_RAIN_SYSTEM].value)<1e-5f);
    assert(fabsf(a.load[BROOK_RAIN_SYSTEM].value-(1.0f-expf(-1.0f)))<1e-5f);
}

static void frame_lifecycle(void)
{
    struct GlassRain rain;
    glass_rain_init(&rain,1,0);
    assert(!glass_rain_frame(&rain,S,1));
    rain.override=GLASS_RAIN_OVERRIDE_FORCED;rain.forced=0.7f;
    uint64_t revision=glass_rain_frame(&rain,2*S,1);
    assert(revision && rain.drawn==0.7f);
    glass_rain_submitted(&rain,revision);
    assert(!glass_rain_frame(&rain,2*S+10*MS,1));
    glass_rain_retired(&rain,revision,2*S+11*MS,0);
    assert(glass_rain_frame(&rain,2*S+12*MS,1)==revision);
    glass_rain_submitted(&rain,revision);
    glass_rain_retired(&rain,revision,2*S+13*MS,1);
    assert(!glass_rain_frame(&rain,2*S+43*MS,1));
    revision=glass_rain_frame(&rain,2*S+47*MS,1);
    assert(revision);
    glass_rain_submitted(&rain,revision);

    // A fullscreen transition owns its own clearing frame even with a wet
    // submission in flight. Retiring the older frame cannot clear that debt.
    rain.paused=1;
    const uint64_t dry=glass_rain_frame(&rain,2*S+48*MS,1);
    assert(dry && dry!=revision && rain.drawn==0);
    glass_rain_retired(&rain,revision,2*S+49*MS,1);
    assert(glass_rain_frame(&rain,2*S+50*MS,1)==dry);
    glass_rain_submitted(&rain,dry);
    assert(!glass_rain_frame(&rain,2*S+51*MS,1));
    glass_rain_retired(&rain,dry,2*S+52*MS,1);
    for(uint64_t t=3*S;t<5*S;t+=MS)assert(!glass_rain_frame(&rain,t,1));
    rain.paused=0;
    unsigned frames=0;
    for(uint64_t t=5*S;t<6*S;t+=MS){
        revision=glass_rain_frame(&rain,t,1);
        if(revision){++frames;glass_rain_retired(&rain,revision,t,1);}
    }
    assert(frames==30);
    assert(!glass_rain_frame(&rain,6*S,0) && rain.drawn==0);
}

static void replace(const char *path,const char *text)
{
    char temporary[512];
    assert(snprintf(temporary,sizeof(temporary),"%s.tmp",path)>0);
    FILE *file=fopen(temporary,"w");
    assert(file && fputs(text,file)>=0 && !fclose(file));
    assert(!rename(temporary,path));
}

static void preferences_reload(void)
{
    char temp[]="/tmp/brook-rain-test-XXXXXX",path[512],desktop[512];
    assert(mkdtemp(temp));
    assert(snprintf(desktop,sizeof(desktop),"%s/settings.ini",temp)>0);
    assert(brook_rain_preferences_path(desktop,path,sizeof(path)));
    assert(strstr(path,"/rain.ini"));
    struct GlassRainPreferencesFile file={0};
    struct BrookRainPreferences preferences=brook_rain_defaults();

    // Initial invalid value uses the default, with the other fields retained.
    replace(path,"[Rain]\nmode=app-decides\nscale_percent=garbage\ndriver=gpu\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_APP_DECIDES && preferences.scale==100 && preferences.driver==BROOK_RAIN_GPU);
    replace(path,"[Rain]\nmode=always\nscale_percent=200\ndriver=cpu\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_ALWAYS && preferences.scale==200 && preferences.driver==BROOK_RAIN_CPU);
    // An incomplete live replacement keeps the last valid snapshot.
    replace(path,"[Rain]\nmode=off\nscale_percent=0\n");
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(preferences.mode==BROOK_RAIN_ALWAYS && preferences.scale==200 && preferences.driver==BROOK_RAIN_CPU);
    assert(!unlink(path));
    glass_rain_reload_preferences(&file,path,&preferences);
    assert(brook_rain_preferences_equal(preferences,brook_rain_defaults()));
    assert(!rmdir(temp));
}

/* Live tuning: the params file's text, clamping, the bytes for the shader
 * and the clock's speed. */
static void tune(void){
    struct GlassRainTune t;uint32_t w[4];
    assert(glass_rain_tune_parse(NULL,0,&t)==0);
    for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)assert(t.v[i]==1.0f);
    glass_rain_tune_pack(&t,w);
    assert(w[0]==0x40404040u && w[1]==0x40404040u && w[2]==0x40404040u && w[3]==0x40u);   /* the built-in look */
    const char *text="# tuning\nrunner_speed=2\n  beads = 0.5  \nfoo=3\nglint=1.5 # brighter\nspeed=0.5\r\nsize\n=3\nmist=\nfilm=abc\nswell=nan\nmeander=1e99\n";
    assert(glass_rain_tune_parse(text,strlen(text),&t)==4);            /* unknown keys and bad values are ignored */
    assert(t.v[GLASS_RAIN_TUNE_RUNNER_SPEED]==2.0f && t.v[GLASS_RAIN_TUNE_BEADS]==0.5f && t.v[GLASS_RAIN_TUNE_GLINT]==1.5f);
    assert(t.v[GLASS_RAIN_TUNE_SPEED]==0.5f && t.v[GLASS_RAIN_TUNE_SIZE]==1.0f && t.v[GLASS_RAIN_TUNE_MIST]==1.0f);
    assert(t.v[GLASS_RAIN_TUNE_FILM]==1.0f && t.v[GLASS_RAIN_TUNE_SWELL]==1.0f && t.v[GLASS_RAIN_TUNE_MEANDER]==1.0f);
    glass_rain_tune_pack(&t,w);                                          /* bytes in 64ths, in the shader's order */
    assert(w[0]==0x40404080u && w[1]==0x20404040u && w[2]==0x60404040u && w[3]==0x40u);
    text="speed=100\nrunner_speed=0\nslide_speed=0.2\nmeander=0\nbeads=7\nsize=0.1\nglint=2\nfilm=3.98\nfade=3";   /* clamped */
    assert(glass_rain_tune_parse(text,strlen(text),&t)==9);
    assert(t.v[GLASS_RAIN_TUNE_SPEED]==4.0f && t.v[GLASS_RAIN_TUNE_RUNNER_SPEED]==0.5f && t.v[GLASS_RAIN_TUNE_SLIDE_SPEED]==0.5f);
    assert(t.v[GLASS_RAIN_TUNE_MEANDER]==0.0f && t.v[GLASS_RAIN_TUNE_BEADS]==2.0f && t.v[GLASS_RAIN_TUNE_SIZE]==0.5f);
    assert(t.v[GLASS_RAIN_TUNE_FADE]==1.0f);
    glass_rain_tune_pack(&t,w);
    assert((w[0]&255u)==32u && ((w[0]>>24)&255u)==0u && ((w[1]>>24)&255u)==128u && ((w[2]>>8)&255u)==32u && ((w[2]>>16)&255u)==255u && (w[2]>>24)==128u);
    /* The switches: 0 turns a part off (for slide_speed and film it is the one value allowed below the range). */
    text="runners=0\nslide_speed=0\nfilm=-1\nbeads=0\nmist=0\nfade=0\nstreaks=0";
    assert(glass_rain_tune_parse(text,strlen(text),&t)==7);
    assert(t.v[GLASS_RAIN_TUNE_RUNNERS]==0.0f && t.v[GLASS_RAIN_TUNE_SLIDE_SPEED]==0.0f && t.v[GLASS_RAIN_TUNE_FILM]==0.0f);
    glass_rain_tune_pack(&t,w);
    assert(w[0]==0x40400040u && w[1]==0x00000040u && w[2]==0x40004000u && w[3]==0u);
    assert(glass_rain_tune_parse("beads=0.25",10,&t)==1 && t.v[GLASS_RAIN_TUNE_BEADS]==0.25f && t.v[GLASS_RAIN_TUNE_SPEED]==1.0f);
    assert(glass_rain_tune_key("glint",5)==GLASS_RAIN_TUNE_GLINT && glass_rain_tune_key("glin",4)<0);
    /* The clock: at speed 1 the time since init; at speed 2 twice as fast
     * from then on, without a jump; always inside the 256 s period. */
    struct GlassRain r;glass_rain_init(&r,1,5*S);r.override=GLASS_RAIN_OVERRIDE_FORCED;r.forced=1.0f;
    assert(glass_rain_frame(&r,6*S,1) && fabsf(r.time-1.0f)<1e-6f);glass_rain_retired(&r,r.revision,6*S,1);
    glass_rain_set_speed(&r,6*S,2.0f);
    assert(glass_rain_frame(&r,6*S+500*MS,1) && fabsf(r.time-2.0f)<1e-6f);glass_rain_retired(&r,r.revision,6*S+500*MS,1);
    glass_rain_set_speed(&r,6*S+500*MS,0.25f);
    assert(glass_rain_frame(&r,10*S+500*MS,1) && fabsf(r.time-3.0f)<1e-6f);glass_rain_retired(&r,r.revision,10*S+500*MS,1);
    glass_rain_set_speed(&r,10*S+500*MS,4.0f);
    assert(glass_rain_frame(&r,10*S+500*MS+70*S,1) && fabsf(r.time-27.0f)<1e-4f && r.time<256.0f);
}

/* ---- The pointer's nudges ---- */
static struct GlassRainTune g_tune;
static unsigned g_trimmed,g_full;

/* Rain at full strength, at rain time 0 when the clock started at 0. */
static void nudge_rain(struct GlassRain *r)
{
    glass_rain_init(r,1,0);
    r->override=GLASS_RAIN_OVERRIDE_FORCED;r->forced=1.0f;
    assert(glass_rain_frame(r,10*S,1) && r->drawn==1.0f);
}
/* A bead of the small layer resting at rain time t, well inside the screen. */
static struct GlassRainBead nudge_bead(float t,float scale,int *gx,int *gy)
{
    struct GlassRainBeads layers[2];struct GlassRainBead b;
    glass_rain_bead_layers(1.0f,&g_tune,scale,layers);
    for(int y=10;y<40;++y)for(int x=10;x<60;++x)
        if(glass_rain_bead_at(&layers[0],x,y,t,&b) && b.size>3.0f*scale && b.age<12.0f){*gx=x;*gy=y;return b;}
    assert(!"no bead");
    return b;
}
/* Move the pointer from (x0,y0) by (dx,dy) a frame for n frames of 'frame' ns. */
static unsigned nudge_move(struct GlassRain *r,uint64_t *now,float *x,float *y,float dx,float dy,unsigned n,uint64_t frame,
                           int over,int fullscreen,float scale)
{
    unsigned made=0;
    for(unsigned i=0;i<n;++i){
        const struct GlassRainPointer p={*x,*y,scale,1,over,fullscreen};
        made+=(unsigned)glass_rain_cursor(r,*now,&p,&g_tune);
        *x+=dx;*y+=dy;*now+=frame;
    }
    return made;
}

/* The mirror of rain_bead: deterministic, and inside its column of cells. */
static void nudge_lattice(void)
{
    struct GlassRainBeads layers[2];
    glass_rain_bead_layers(1.0f,&g_tune,1.0f,layers);
    assert(layers[0].cell==22.0f && layers[1].cell==64.0f && fabsf(layers[0].density-0.95f)<1e-6f);
    unsigned found=0;
    for(int gy=0;gy<40;++gy)for(int gx=0;gx<40;++gx){
        struct GlassRainBead a,b;
        const int has=glass_rain_bead_at(&layers[0],gx,gy,37.5f,&a);
        assert(has==glass_rain_bead_at(&layers[0],gx,gy,37.5f,&b));
        if(!has)continue;
        ++found;
        assert(!memcmp(&a,&b,sizeof(a)));
        assert(a.cx-a.size>=gx*22.0f-1e-3f && a.cx+a.size<=(gx+1)*22.0f+1e-3f);
        assert(a.age>=a.land && a.age<16.0f && a.delay>=1.2f && a.delay<=2.8f);
    }
    assert(found>200);   /* heavy rain: most cells hold a bead */
    glass_rain_bead_layers(0.0f,&g_tune,1.0f,layers);
    assert(layers[0].density==0.0f);
}

/* Only a pointer moving at a moderate speed nudges. */
static void nudge_speed(void)
{
    struct GlassRain r;int gx,gy;
    for(unsigned k=0;k<4;++k){
        nudge_rain(&r);
        const struct GlassRainBead b=nudge_bead(glass_rain_clock_at(&r,10*S),1.0f,&gx,&gy);
        /* 16 ms frames; the pointer passes straight through the bead. */
        const float speeds[4]={40.0f,300.0f,1200.0f,3000.0f};   /* px/s */
        const float step=speeds[k]*0.016f;
        float x=b.cx-6.0f*step,y=b.cy;uint64_t now=10*S;
        const unsigned made=nudge_move(&r,&now,&x,&y,step,0.0f,12,16*MS,1,0,1.0f);
        assert(k==0 || k==3?made==0:made>=1);
    }
}

/* The beads the newest event took (the lattice replayed with every event),
 * checked to be within its reach; at most GLASS_RAIN_NUDGE_TAKE. */
static unsigned nudge_taken(const struct GlassRain *r,float scale,const struct GlassRainTune *t)
{
    const struct GlassRainNudgeEvent *e=glass_rain_nudge_event(&r->nudge,r->nudge.count-1);
    struct GlassRainBeads layers[2];
    glass_rain_bead_layers(r->drawn,t,scale,layers);
    unsigned taken=0;
    for(unsigned l=0;l<2;++l)
        for(int gy=(int)floorf((e->seg[3]-80.0f*scale)/layers[l].cell);gy<=(int)floorf((e->seg[3]+80.0f*scale)/layers[l].cell);++gy)
            for(int gx=(int)floorf((fminf(e->seg[0],e->seg[2])-80.0f*scale)/layers[l].cell);
                gx<=(int)floorf((fmaxf(e->seg[0],e->seg[2])+80.0f*scale)/layers[l].cell);++gx){
                struct GlassRainBead b;float cleared,from;
                if(!glass_rain_bead_at(&layers[l],gx,gy,e->t,&b))continue;
                if(glass_rain_nudge_replay(&r->nudge,e->t,&b,b.age+1e-3f,&cleared,&from) && fabsf(cleared-b.age)<1e-3f){
                    assert(glass_rain_segment_distance(e->seg,b.cx,b.cy)<=e->radius+b.size);
                    ++taken;
                }
            }
    assert(taken<=GLASS_RAIN_NUDGE_TAKE);
    return taken;
}

/* The reach: 20-30 logical px (wider when faster), times the scale; drawn
 * in when more than three beads are within it. */
static void nudge_radius(void)
{
    for(unsigned scale=1;scale<=2;++scale)for(unsigned fast=0;fast<2;++fast)for(unsigned near=0;near<2;++near){
        struct GlassRain r;int gx,gy;
        nudge_rain(&r);
        const float s=(float)scale,clock=glass_rain_clock_at(&r,10*S);
        const struct GlassRainBead b=nudge_bead(clock,s,&gx,&gy);
        const float speed=fast?GLASS_RAIN_NUDGE_SPEED_MAX-1.0f:GLASS_RAIN_NUDGE_SPEED_MIN+1.0f;
        const float reach=(fast?30.0f:20.0f)*s;
        /* One step at that speed whose path ends beside the bead, just
         * inside or just outside the reach of its edge. */
        const float gap=reach+b.size+(near?-1.0f:1.0f);
        const float step=speed*s*0.016f;
        struct GlassRainPointer p={b.cx+gap,b.cy-step,s,1,1,0};
        assert(!glass_rain_cursor(&r,10*S,&p,&g_tune));
        p.y=b.cy;
        const int made=glass_rain_cursor(&r,10*S+16*MS,&p,&g_tune);
        if(!near){
            /* Beyond this bead the stretch may still reach another one;
             * if it did, it did not take this one. */
            if(made){
                const struct GlassRainNudgeEvent *e=glass_rain_nudge_event(&r.nudge,0);
                assert(e->radius<=reach+0.05f*s);
                assert(nudge_taken(&r,s,&g_tune)>=1);
                float cleared,from;
                struct GlassRainBead now=b;now.age+=0.016f;
                assert(!glass_rain_nudge_replay(&r.nudge,clock+0.016f,&now,now.age+1.0f,&cleared,&from));
            }
            continue;
        }
        assert(made==1 && r.nudge.count==1);
        const struct GlassRainNudgeEvent *e=glass_rain_nudge_event(&r.nudge,0);
        const unsigned taken=nudge_taken(&r,s,&g_tune);
        assert(taken>=1 && e->radius<=reach+0.05f*s);
        if(e->radius<reach-0.05f*s){   /* more were in reach: the nearest three (fewer on a tie) */
            ++g_trimmed;
            continue;
        }
        ++g_full;
        assert(e->drop[2]>=b.size-1e-3f && e->drop[3]>=b.size-1e-3f);
        /* The bead runs into the drop, is gone, and lands again later. */
        struct GlassRainBead later=b;
        const float t0=e->t;
        later.age=b.age+(t0-clock)+0.05f;
        const float merging=glass_rain_nudge_keep(&r.nudge,t0+0.05f,&later,later.age);
        assert(merging>0.0f && merging<1.0f);
        later.age=b.age+(t0-clock)+1.0f;
        if(later.age<16.0f)assert(glass_rain_nudge_keep(&r.nudge,t0+1.0f,&later,later.age)==0.0f);
        later.age=b.age+(t0-clock)+b.delay+0.5f;
        if(later.age<16.0f)assert(glass_rain_nudge_keep(&r.nudge,t0+b.delay+0.5f,&later,later.age)==1.0f);
    }
}

/* At most two at once, then 1.5 a second: a wiggling pointer cannot
 * empty the glass. Events end after their life and free their places. */
static void nudge_rate(void)
{
    struct GlassRain r;
    nudge_rain(&r);
    /* Wiggle across the middle of the screen at 600 px/s for 10 s. */
    uint64_t now=10*S;float x=400.0f,y=400.0f;
    unsigned made=0,first=0;
    for(unsigned i=0;i<625;++i){
        const float dx=((i/20)%2?-1.0f:1.0f)*9.6f;
        const unsigned m=nudge_move(&r,&now,&x,&y,dx,0.0f,1,16*MS,1,0,1.0f);
        made+=m;
        if(m)assert(nudge_taken(&r,1.0f,&g_tune)>=1);   /* and at most three */
        if(now<=10*S+300*MS)first+=m;
        assert(r.nudge.count<=GLASS_RAIN_NUDGE_MAX);
    }
    assert(first<=2 && first>=1);
    assert(made<=2+(unsigned)(10.0f*GLASS_RAIN_NUDGE_RATE)+1);   /* the burst, then the rate */
    assert(made>=10 && r.nudge.refused>0);
    /* Only the last eight seconds' events are kept. */
    const float clock=glass_rain_clock_at(&r,now);
    for(unsigned i=0;i<r.nudge.count;++i)
        assert(glass_rain_mod(clock-glass_rain_nudge_event(&r.nudge,i)->t,256.0f)<=GLASS_RAIN_NUDGE_LIFE+0.05f);
    /* The pointer at rest: everything expires; then a burst again. */
    const struct GlassRainPointer still={x,y,1.0f,1,1,0};
    now+=9*S;
    assert(!glass_rain_cursor(&r,now,&still,&g_tune) && r.nudge.count==0);
    made=0;
    for(unsigned i=0;i<12;++i)made+=nudge_move(&r,&now,&x,&y,9.6f,0.0f,1,16*MS,1,0,1.0f);
    assert(made>=1 && made<=2);
}

/* No nudges while a fullscreen app has focus, off glass, with the tuning's
 * nudge at 0, before it rains, or while the pointer is unknown. */
static void nudge_suppressed(void)
{
    for(unsigned k=0;k<6;++k){
        struct GlassRain r;
        nudge_rain(&r);
        struct GlassRainTune t=g_tune;
        if(k==2)t.v[GLASS_RAIN_TUNE_NUDGE]=0.0f;
        if(k==3)r.drawn=0.0f;
        if(k==4)r.paused=1;
        uint64_t now=10*S;float x=400.0f,y=400.0f;unsigned made=0;
        for(unsigned i=0;i<60;++i){
            const struct GlassRainPointer p={x,y,1.0f,k!=5,k!=1,k==0};
            made+=(unsigned)glass_rain_cursor(&r,now,&p,&t);
            x+=9.6f;now+=16*MS;
        }
        assert(made==0 && r.nudge.count==0 && !r.nudge.refused);
    }
    /* Leaving fullscreen starts afresh: the first sample measures nothing. */
    struct GlassRain r;nudge_rain(&r);
    struct GlassRainPointer p={100.0f,400.0f,1.0f,1,1,1};
    assert(!glass_rain_cursor(&r,10*S,&p,&g_tune));
    p.fullscreen=0;p.x=400.0f;
    assert(!glass_rain_cursor(&r,10*S+16*MS,&p,&g_tune));
    /* The tuning: 0 is off, otherwise 0.25-3, default 1; the shader's bytes are unchanged. */
    struct GlassRainTune t;uint32_t w[4];
    assert(glass_rain_tune_parse("nudge=0",7,&t)==1 && t.v[GLASS_RAIN_TUNE_NUDGE]==0.0f);
    assert(glass_rain_tune_parse("nudge=9",7,&t)==1 && t.v[GLASS_RAIN_TUNE_NUDGE]==3.0f);
    assert(glass_rain_tune_parse("nudge=0.1",9,&t)==1 && t.v[GLASS_RAIN_TUNE_NUDGE]==0.25f);
    glass_rain_tune_pack(&t,w);
    assert(w[0]==0x40404040u && w[1]==0x40404040u && w[2]==0x40404040u && w[3]==0x40u);
}

/* The same pointer path and seed give the same events, bit for bit; another
 * seed changes only the slide's jitter. */
static void nudge_determinism(void)
{
    struct GlassRain a,b,c;
    nudge_rain(&a);nudge_rain(&b);nudge_rain(&c);
    c.nudge.seed=0x1234567u;
    for(unsigned k=0;k<3;++k){
        struct GlassRain *r=k==0?&a:k==1?&b:&c;
        uint64_t now=10*S;float x=300.0f,y=300.0f;
        for(unsigned i=0;i<300;++i)nudge_move(r,&now,&x,&y,7.0f,(i/40)%2?3.0f:-3.0f,1,16*MS,1,0,1.0f);
    }
    assert(a.nudge.count>=3 && a.nudge.count==b.nudge.count && a.nudge.made==b.nudge.made);
    struct GlassRainNudgeBlock pa,pb,pc;
    glass_rain_nudge_pack(&a,&pa);glass_rain_nudge_pack(&b,&pb);glass_rain_nudge_pack(&c,&pc);
    assert(!memcmp(&pa,&pb,sizeof(pa)) && pa.count==a.nudge.count);
    assert(pc.count==pa.count);
    for(unsigned i=0;i<pa.count;++i){
        assert(!memcmp(pa.events[i].seg,pc.events[i].seg,sizeof(pa.events[i].seg)) && pa.events[i].t==pc.events[i].t);
        assert(!memcmp(pa.events[i].drop,pc.events[i].drop,sizeof(pa.events[i].drop)));
        assert(pa.events[i].from[2]>0.0f && pa.events[i].from[2]<1.0f);
    }
    assert(memcmp(&pa,&pc,sizeof(pa)));
    /* Oldest first, and none once the rain has stopped. */
    for(unsigned i=1;i<pa.count;++i)assert(pa.events[i].t>=pa.events[i-1].t);
    a.drawn=0.0f;
    glass_rain_nudge_pack(&a,&pa);
    assert(pa.count==0);
}

/* A bead the pointer took and that had not landed again by its turn does
 * not slide off then (rain_sliders), and a merged drop keeps the volume. */
static void nudge_merge(void)
{
    struct GlassRain r;int gx,gy;
    nudge_rain(&r);
    const float clock=glass_rain_clock_at(&r,10*S);
    const struct GlassRainBead b=nudge_bead(clock,1.0f,&gx,&gy);
    struct GlassRainPointer p={b.cx-12.0f,b.cy,1.0f,1,1,0};
    assert(!glass_rain_cursor(&r,10*S,&p,&g_tune));
    p.x=b.cx;
    assert(glass_rain_cursor(&r,10*S+16*MS,&p,&g_tune));
    const struct GlassRainNudgeEvent *e=glass_rain_nudge_event(&r.nudge,0);
    assert(e->drop[2]>=e->drop[3] && e->drop[2]<=1.5f*e->drop[3]+1e-3f);
    assert(fabsf(e->push)>0.0f && fabsf(e->push)<=4.0f && e->wobble>0.0f && e->wobble<=0.35f);
    /* Its turn to let go comes 16-age seconds after now: it slides only if it is back. */
    struct GlassRainBead atTurn=b;
    const float since=e->t-clock;
    atTurn.age=16.0f+0.1f;
    const float now=clock+(16.0f-b.age)+0.1f;
    const float keep=glass_rain_nudge_keep(&r.nudge,now,&atTurn,16.0f);
    if(b.age+since+b.delay+0.12f<16.0f)assert(keep==1.0f);
    else if(b.age+since+b.delay>=16.0f)assert(keep==0.0f);
}

int main(void)
{
    debug_override();
    drivers_and_modes();
    smoothing();
    frame_lifecycle();
    preferences_reload();
    tune();
    glass_rain_tune_defaults(&g_tune);
    nudge_lattice();
    nudge_speed();
    nudge_radius();
    assert(g_trimmed+g_full==4);
    printf("GLASS_RAIN_NUDGE reach_full=%u reach_trimmed=%u\n",g_full,g_trimmed);
    nudge_rate();
    nudge_suppressed();
    nudge_determinism();
    nudge_merge();
    puts("GLASS_RAIN_PREFERENCES_RUNTIME_PASS");
}
