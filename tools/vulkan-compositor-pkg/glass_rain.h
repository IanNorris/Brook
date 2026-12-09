#pragma once
/* Renderer-side rain state. Load and frame clocks are separate so the
 * renderer can retire asynchronous submissions without crediting a frame
 * that was dropped or a newer policy that has not reached the screen. */
#include "brook_rain_preferences.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define GLASS_RAIN_TAU_NS 6000000000ull
#define GLASS_RAIN_FRAME_NS 33333334ull
#define GLASS_RAIN_PERIOD_NS 256000000000ull
#define GLASS_RAIN_MIN 0.01f
#define GLASS_RAIN_LOAD_LOW 0.15f
#define GLASS_RAIN_LOAD_HIGH 0.90f

enum GlassRainOverride {
    GLASS_RAIN_OVERRIDE_NONE, GLASS_RAIN_OVERRIDE_OFF,
    GLASS_RAIN_OVERRIDE_AUTO, GLASS_RAIN_OVERRIDE_FORCED
};

/* The tuning keys: speed, then the twelve of quad.frag in its order (RAIN_TUNE_*). */
enum { GLASS_RAIN_TUNE_SPEED=0, GLASS_RAIN_TUNE_RUNNER_SPEED, GLASS_RAIN_TUNE_SLIDE_SPEED, GLASS_RAIN_TUNE_SWELL,
       GLASS_RAIN_TUNE_MEANDER, GLASS_RAIN_TUNE_MEANDER_FREQ, GLASS_RAIN_TUNE_RUNNERS, GLASS_RAIN_TUNE_STREAKS,
       GLASS_RAIN_TUNE_BEADS, GLASS_RAIN_TUNE_MIST, GLASS_RAIN_TUNE_SIZE, GLASS_RAIN_TUNE_FILM, GLASS_RAIN_TUNE_GLINT,
       GLASS_RAIN_TUNE_FADE, GLASS_RAIN_TUNE_NUDGE, GLASS_RAIN_TUNE_COUNT };
enum { GLASS_RAIN_TUNE_SHADER_COUNT=GLASS_RAIN_TUNE_NUDGE };   /* speed and quad.frag's thirteen; nudge is the renderer's (glass_rain_cursor) */
struct GlassRainTuneKey { const char *name; float lo,hi; int off; const char *what; };   /* off: 0 is allowed below lo, and switches the part off */
static const struct GlassRainTuneKey glassRainTuneKeys[GLASS_RAIN_TUNE_COUNT]={
    {"speed",0.25f,4.0f,0,"the rain's clock: everything, at once"},
    {"runner_speed",0.5f,3.0f,0,"how fast runners dart and run off, and followers"},
    {"slide_speed",0.5f,3.0f,1,"how fast a bead slides off once it lets go (0: beads do not slide)"},
    {"swell",0.25f,3.98f,0,"how long a runner swells before it breaks away"},
    {"meander",0.0f,3.0f,0,"how far the channel swings to either side"},
    {"meander_freq",0.25f,3.98f,0,"how often it swings"},
    {"runners",0.0f,3.98f,0,"how many lanes have a runner in a cycle (0: no runners, films or followers)"},
    {"streaks",0.0f,3.0f,0,"how many runners are followed by a streak"},
    {"beads",0.0f,2.0f,0,"how many beads and large drops rest on the glass"},
    {"mist",0.0f,2.0f,0,"how much mist"},
    {"size",0.5f,2.0f,0,"the size of beads, drops and runners"},
    {"film",0.25f,3.98f,1,"how long the wet film behind a runner lasts (0: no films or thin tails)"},
    {"glint",0.0f,2.0f,0,"the strength of the glint on a drop"},
    {"fade",0.0f,1.0f,0,"a switch: moving water fades as it nears content (0: it is only hidden while touching)"},
    {"nudge",0.25f,3.0f,1,"how hard the mouse pointer nudges drops on the glass (0: the pointer leaves the rain alone)"},
};
struct GlassRainTune { float v[GLASS_RAIN_TUNE_COUNT]; };   /* multipliers, 1 = built in */

static inline void glass_rain_tune_defaults(struct GlassRainTune *t)
{
    for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)t->v[i]=1.0f;
}
/* The key's index, or -1. */
static inline int glass_rain_tune_key(const char *name,size_t n)
{
    for(unsigned i=0;i<GLASS_RAIN_TUNE_COUNT;++i)
        if(strlen(glassRainTuneKeys[i].name)==n && !memcmp(glassRainTuneKeys[i].name,name,n))return (int)i;
    return -1;
}
static inline float glass_rain_tune_clamp(unsigned key,float v)
{
    const struct GlassRainTuneKey *k=&glassRainTuneKeys[key];
    if(k->off && v<=0.0f)return 0.0f;
    return v<k->lo?k->lo:v>k->hi?k->hi:v;
}
/* The params file's text: key=value lines (spaces allowed around both; '#'
 * starts a comment). Starts from the defaults; unknown keys and values that
 * are not finite numbers are ignored, the rest clamped. Returns how many
 * keys it set. */
static inline unsigned glass_rain_tune_parse(const char *text,size_t n,struct GlassRainTune *t)
{
    unsigned set=0;
    glass_rain_tune_defaults(t);
    for(size_t i=0;text && i<n;){
        size_t end=i;while(end<n && text[end]!='\n')++end;
        size_t a=i;while(a<end && (text[a]==' ' || text[a]=='\t'))++a;
        size_t eq=a;while(eq<end && text[eq]!='=' && text[eq]!='#')++eq;
        if(eq<end && text[eq]=='='){
            size_t k=eq;while(k>a && (text[k-1]==' ' || text[k-1]=='\t'))--k;
            const int key=glass_rain_tune_key(text+a,k-a);
            char b[32];size_t m=end-eq-1;
            if(key>=0 && m<sizeof(b)){
                memcpy(b,text+eq+1,m);b[m]=0;
                for(size_t j=0;j<m;++j)if(b[j]=='#' || b[j]=='\r'){b[j]=0;break;}
                char *stop=NULL;const double v=strtod(b,&stop);
                while(stop && (*stop==' ' || *stop=='\t'))++stop;
                if(stop && stop!=b && !*stop && v==v && v>-1e9 && v<1e9){
                    t->v[key]=glass_rain_tune_clamp((unsigned)key,(float)v);++set;
                }
            }
        }
        i=end+1;
    }
    return set;
}
/* quad.frag's thirteen bytes (the keys after speed, in order), four to a
 * word, low byte first: each value in 64ths. The defaults give 0x40404040
 * thrice and 0x40. */
static inline void glass_rain_tune_pack(const struct GlassRainTune *t,uint32_t words[4])
{
    words[0]=words[1]=words[2]=words[3]=0;
    for(unsigned i=1;i<GLASS_RAIN_TUNE_SHADER_COUNT;++i){
        long b=lroundf(glass_rain_tune_clamp(i,t->v[i])*64.0f);
        if(b<0)b=0;
        if(b>255)b=255;
        words[(i-1)/4]|=(uint32_t)b<<(8*((i-1)%4));
    }
}

/* ---- The pointer nudges drops (quad.frag rain_nudge*) ----
 * The rain is drawn in closed form from the pixel and the rain clock, so a
 * nudge is an event the shader replays: where the pointer passed (a short
 * stretch of its path), when (rain clock), how far it reaches, and the drop
 * it made. glass_rain_cursor finds the beads at rest that the stretch passed
 * over or near (20-30 logical px, wider the faster it moved) with the
 * shader's own bead lattice (glass_rain_bead_at mirrors rain_bead), merges
 * the nearest three into one drop (volume kept, at their centre of
 * volume; the event's reach is drawn in so no other is taken), and the
 * shader draws that drop wobbling for a moment, pushed a little sideways,
 * then sliding off the glass on its thin tail; the beads it took are gone
 * until a new bead lands in their place a few seconds later (the same bead,
 * grown in again; 1.2-2.8 s, so the glass looks touched, not wiped).
 * Only a moving pointer (80-1600 logical px/s; slower is
 * hovering, faster a flick that skims past) over rainy glass nudges, never
 * while a fullscreen app has focus, at most two at once and then 1.5 a
 * second, and an event that took no bead costs nothing. Every event is kept
 * until nothing it did can show (GLASS_RAIN_NUDGE_LIFE of rain clock); when
 * all sixteen places are taken the pointer waits. */
#define GLASS_RAIN_NUDGE_MAX 16u
#define GLASS_RAIN_NUDGE_LIFE 8.0f              /* rain seconds: more than the latest landing again (2.8 s) and a slide (2 s) */
#define GLASS_RAIN_NUDGE_RADIUS_MIN 20.0f       /* logical px, at the slowest nudging speed */
#define GLASS_RAIN_NUDGE_RADIUS_MAX 30.0f       /* and at the fastest */
#define GLASS_RAIN_NUDGE_TAKE 3u                /* beads one nudge merges at most (the nearest) */
#define GLASS_RAIN_NUDGE_SEEN 24u               /* beads considered for them */
#define GLASS_RAIN_NUDGE_SPEED_MIN 80.0f        /* logical px/s */
#define GLASS_RAIN_NUDGE_SPEED_MAX 1600.0f
#define GLASS_RAIN_NUDGE_GAP_NS 100000000ull    /* samples further apart measure no motion */
#define GLASS_RAIN_NUDGE_SPACING_NS 80000000ull /* the least time between two events */
#define GLASS_RAIN_NUDGE_BURST 2.0f             /* events at once */
#define GLASS_RAIN_NUDGE_RATE 1.5f              /* and then a second */
#define GLASS_RAIN_NUDGE_MERGE 0.15f            /* seconds: the beads run together (quad.frag RAIN_NUDGE_*) */
#define GLASS_RAIN_NUDGE_HOLD 0.35f             /* the drop wobbles in place, then lets go */
#define GLASS_RAIN_NUDGE_RELAND 1.2f            /* a taken bead lands again 1.2-2.8 s later */
#define GLASS_RAIN_NUDGE_RELAND_SPAN 1.6f

/* One event, as quad.frag reads it (std140: four vec4). */
struct GlassRainNudgeEvent {
    float seg[4];      /* the pointer's path: from x,y to x,y (desktop px) */
    float t,radius,push,wobble;   /* rain clock (s), reach (px), sideways push (px), wobble amplitude */
    float drop[4];     /* the merged drop: centre x,y, radius; the largest bead's radius */
    float from[4];     /* the largest bead's centre x,y (the drop gathers there); slide jitter 0-1; unused */
};
_Static_assert(sizeof(struct GlassRainNudgeEvent)==64,"quad.frag RainNudge (std140)");
/* quad.frag's uniform block RainNudges (set 3): the events oldest first. */
struct GlassRainNudgeBlock { uint32_t count,pad[3]; struct GlassRainNudgeEvent events[GLASS_RAIN_NUDGE_MAX]; };
_Static_assert(sizeof(struct GlassRainNudgeBlock)==16+64*GLASS_RAIN_NUDGE_MAX,"quad.frag RainNudges (std140)");

struct GlassRainNudger {
    struct GlassRainNudgeEvent events[GLASS_RAIN_NUDGE_MAX];
    unsigned first,count;              /* a ring, oldest first */
    float x,y;uint64_t ns;int tracking;  /* the last pointer sample */
    float tokens;uint64_t tokenNs,lastNs;
    uint32_t seed,serial;
    uint64_t made,refused;             /* events made; moves that would have nudged but were rate limited */
};

struct GlassRainLoad {
    float value;
    int available;
    uint64_t ns;
};

struct GlassRain {
    struct BrookRainPreferences settings;
    struct GlassRainLoad load[BROOK_RAIN_DRIVER_COUNT];
    int enabled;
    int paused;
    enum GlassRainOverride override;
    float forced;
    uint64_t clockNs,clockAtNs,frameNs;
    float speed;
    uint64_t revision,submitted;
    float time,drawn;
    int owed;
    struct GlassRainNudger nudge;
};

static inline void glass_rain_init(struct GlassRain *r,int enabled,uint64_t now)
{
    *r=(struct GlassRain){.settings=brook_rain_defaults(),.enabled=enabled!=0,.clockAtNs=now,.speed=1.0f,
        .nudge={.seed=0x5eedb00cu}};
}

static inline enum GlassRainOverride glass_rain_parse_override(const char *text,size_t n,float *forced)
{
    char b[32];
    if(!text || !n || n>=sizeof(b) || memchr(text,0,n))return GLASS_RAIN_OVERRIDE_NONE;
    memcpy(b,text,n);
    b[n]=0;
    const char *s=brook_rain_trim(b);
    if(!strcmp(s,"auto"))return GLASS_RAIN_OVERRIDE_AUTO;
    char *end;
    const double value=strtod(s,&end);
    if(end==s || *end || !(value>=0.0 && value<=1.0))return GLASS_RAIN_OVERRIDE_NONE;
    if(value==0.0)return GLASS_RAIN_OVERRIDE_OFF;
    *forced=(float)value;
    return GLASS_RAIN_OVERRIDE_FORCED;
}

static inline float glass_rain_load_sample(uint64_t word,enum BrookRainDriver driver)
{
    const int cpuValid=(word>>32)&1u,gpuValid=(word>>33)&1u;
    uint32_t cpu=(uint32_t)(word&0xffffu),gpu=(uint32_t)((word>>16)&0xffffu);
    if(cpu>1000u)cpu=1000u;
    if(gpu>1000u)gpu=1000u;
    if(driver==BROOK_RAIN_CPU)return cpuValid?(float)cpu/1000.0f:-1.0f;
    if(driver==BROOK_RAIN_GPU)return gpuValid?(float)gpu/1000.0f:-1.0f;
    if(!cpuValid && !gpuValid)return -1.0f;
    if(!cpuValid)cpu=0;
    if(!gpuValid)gpu=0;
    return (float)(cpu>gpu?cpu:gpu)/1000.0f;
}

static inline void glass_rain_smooth(struct GlassRainLoad *load,uint64_t now,float sample)
{
    if(sample<0.0f){load->available=0;return;}
    if(!load->available || now<load->ns || now-load->ns>10*GLASS_RAIN_TAU_NS){
        *load=(struct GlassRainLoad){sample,1,now};
        return;
    }
    const double dt=(double)(now-load->ns);
    load->value+=(sample-load->value)*(float)(1.0-exp(-dt/(double)GLASS_RAIN_TAU_NS));
    load->ns=now;
}

static inline void glass_rain_feed(struct GlassRain *r,uint64_t now,uint64_t word)
{
    for(unsigned i=0;i<BROOK_RAIN_DRIVER_COUNT;++i)
        glass_rain_smooth(&r->load[i],now,glass_rain_load_sample(word,(enum BrookRainDriver)i));
}

static inline enum GlassRainOverride glass_rain_effective_override(const struct GlassRain *r)
{
    return r->enabled && !r->paused?r->override:GLASS_RAIN_OVERRIDE_NONE;
}

static inline enum BrookRainDriver glass_rain_effective_driver(const struct GlassRain *r)
{
    return r->override==GLASS_RAIN_OVERRIDE_AUTO?BROOK_RAIN_SYSTEM:r->settings.driver;
}

static inline int glass_rain_source_available(const struct GlassRain *r)
{
    return r->load[glass_rain_effective_driver(r)].available;
}

static inline float glass_rain_target(const struct GlassRain *r)
{
    if(!r->enabled || r->paused)return 0.0f;
    if(r->override==GLASS_RAIN_OVERRIDE_OFF)return 0.0f;
    if(r->override==GLASS_RAIN_OVERRIDE_FORCED)return r->forced;
    const int legacy=r->override==GLASS_RAIN_OVERRIDE_AUTO;
    const float scale=legacy?1.0f:(float)r->settings.scale/100.0f;
    if(!legacy){
        if(r->settings.mode==BROOK_RAIN_OFF)return 0.0f;
        if(r->settings.mode==BROOK_RAIN_ALWAYS)return fminf(1.0f,scale);
    }
    const struct GlassRainLoad *load=&r->load[glass_rain_effective_driver(r)];
    if(!load->available)return 0.0f;
    float x=(load->value-GLASS_RAIN_LOAD_LOW)/(GLASS_RAIN_LOAD_HIGH-GLASS_RAIN_LOAD_LOW);
    if(x<=0.0f)return 0.0f;
    if(x>1.0f)x=1.0f;
    return fminf(1.0f,x*x*(3.0f-2.0f*x)*scale);
}

static inline int glass_rain_tile_eligible(const struct GlassRain *r,int body,int optedIn)
{
    if(!r->enabled || r->paused || (body && !optedIn))return 0;
    if(r->override==GLASS_RAIN_OVERRIDE_OFF)return 0;
    if(r->override==GLASS_RAIN_OVERRIDE_FORCED || r->override==GLASS_RAIN_OVERRIDE_AUTO)return 1;
    return r->settings.mode!=BROOK_RAIN_OFF && (body || r->settings.mode!=BROOK_RAIN_APP_DECIDES);
}

static inline void glass_rain_advance_clock(struct GlassRain *r,uint64_t now)
{
    if(now<r->clockAtNs)return;
    const double elapsed=fmod((double)(now-r->clockAtNs)*r->speed,(double)GLASS_RAIN_PERIOD_NS);
    r->clockNs=(r->clockNs+(uint64_t)(elapsed+0.5))%GLASS_RAIN_PERIOD_NS;
    r->clockAtNs=now;
}

static inline void glass_rain_set_speed(struct GlassRain *r,uint64_t now,float speed)
{
    if(r->speed==speed)return;
    glass_rain_advance_clock(r,now);
    r->speed=speed;
}

static inline uint64_t glass_rain_frame(struct GlassRain *r,uint64_t now,int glassVisible)
{
    const float want=glass_rain_target(r);
    if(!glassVisible){
        if(r->owed || r->drawn>0.0f)++r->revision;
        r->drawn=0.0f;r->frameNs=0;r->owed=0;r->submitted=0;
        return 0;
    }
    if(want<=GLASS_RAIN_MIN){
        if(r->drawn>0.0f){
            r->drawn=0.0f;r->frameNs=0;r->owed=1;r->submitted=0;++r->revision;
        }
    }else if(!r->owed || r->drawn==0.0f){
        if(r->frameNs && now>=r->frameNs && now-r->frameNs<GLASS_RAIN_FRAME_NS)return 0;
        glass_rain_advance_clock(r,now);
        r->time=(float)((double)r->clockNs/1e9);
        r->drawn=want;r->owed=1;r->submitted=0;++r->revision;
    }
    return r->owed && !r->submitted?r->revision:0;
}

static inline void glass_rain_submitted(struct GlassRain *r,uint64_t revision)
{
    if(revision && revision==r->revision)r->submitted=revision;
}

static inline void glass_rain_retired(struct GlassRain *r,uint64_t revision,uint64_t now,int presented)
{
    if(!revision || revision!=r->revision)return;
    r->submitted=0;
    if(presented){
        r->owed=0;
        if(r->drawn>0.0f)r->frameNs=now;
    }
}

static inline const char *glass_rain_override_key(enum GlassRainOverride override)
{
    static const char *const values[]={"none","off","auto","forced"};
    return values[override];
}

static inline const char *glass_rain_status(const struct GlassRain *r)
{
    if(!r->enabled)return "boot-disabled";
    if(r->paused)return "fullscreen-paused";
    switch(r->override){
    case GLASS_RAIN_OVERRIDE_OFF:return "debug-off";
    case GLASS_RAIN_OVERRIDE_FORCED:return "debug-forced";
    case GLASS_RAIN_OVERRIDE_AUTO:break;
    case GLASS_RAIN_OVERRIDE_NONE:
        if(r->settings.mode==BROOK_RAIN_OFF)return "off";
        if(r->settings.mode==BROOK_RAIN_ALWAYS)return "constant";
        break;
    }
    return glass_rain_source_available(r)?"load":"load-unavailable";
}

/* ---- Nudges: the bead lattice (a mirror of quad.frag rain_bead) ---- */
struct GlassRainBeads { float cell,density,rMin,rMax,tail,size;uint32_t salt; };
struct GlassRainBead { float cx,cy,size,land,age,delay; };

static inline float glass_rain_mod(float x,float y){return x-y*floorf(x/y);}
static inline float glass_rain_smoothstep(float a,float b,float x)
{
    float u=(x-a)/(b-a);
    u=u<0.0f?0.0f:u>1.0f?1.0f:u;
    return u*u*(3.0f-2.0f*u);
}
/* A tuning value as the shader sees it (a byte in 64ths). */
static inline float glass_rain_tune_seen(const struct GlassRainTune *t,unsigned key)
{
    long b=lroundf(glass_rain_tune_clamp(key,t->v[key])*64.0f);
    return (float)(b<0?0:b>255?255:b)/64.0f;
}
static inline uint32_t glass_rain_hash(int x,int y,uint32_t z)
{
    const uint32_t kx=(uint32_t)(x+65536),ky=(uint32_t)(y+65536);
    uint32_t h=kx*0x8da6b343u+((ky*0xd8163841u)^(z*0xcb1ab31fu));
    h^=h>>15;h*=0x2c1b3c6du;h^=h>>12;h*=0x297a2d39u;h^=h>>15;h*=0x6b43a9b5u;h^=h>>16;
    return h;
}
static inline uint32_t glass_rain_more(uint32_t h){h^=h>>13;h*=0x9e3779b1u;h^=h>>16;return h;}
static inline void glass_rain_bytes(uint32_t h,float v[4])
{
    for(unsigned i=0;i<4;++i)v[i]=((float)((h>>(8*i))&255u)+0.5f)/256.0f;
}
/* quad.frag glass_rain's two sizes of bead at this intensity and tuning. */
static inline void glass_rain_bead_layers(float intensity,const struct GlassRainTune *t,float scale,struct GlassRainBeads out[2])
{
    const float I=intensity<0.0f?0.0f:intensity>1.0f?1.0f:intensity;
    const float beads=glass_rain_tune_seen(t,GLASS_RAIN_TUNE_BEADS),size=glass_rain_tune_seen(t,GLASS_RAIN_TUNE_SIZE);
    out[0]=(struct GlassRainBeads){22.0f*scale,0.95f*powf(I,1.8f)*beads,2.0f*scale,6.0f*scale,2.4f,size,0x23u};
    out[1]=(struct GlassRainBeads){64.0f*scale,0.6f*powf(I,2.5f)*beads,7.0f*scale,12.0f*scale,1.6f,size,0x37u};
}
/* The bead of cell (gx, gy) at rain time t once it has landed (rain_bead,
 * whose a.y and b.y also give its landing and, here, its landing again). */
static inline int glass_rain_bead_at(const struct GlassRainBeads *L,int gx,int gy,float t,struct GlassRainBead *out)
{
    if(L->density<=0.0f)return 0;
    float c[4],a[4],b[4];
    glass_rain_bytes(glass_rain_hash(gx,3,L->salt+0x77u),c);
    const float h=floorf(c[1]*16.0f),clock=t+c[0];
    const float life=(clock-glass_rain_mod(5.0f*(float)gy+h,16.0f))/16.0f;
    const float cycle=glass_rain_mod(floorf(life),16.0f),age=(life-floorf(life))*16.0f;
    const uint32_t hh=glass_rain_hash(gx,gy,L->salt+0x51u+(uint32_t)cycle*0x1000u);
    glass_rain_bytes(hh,a);
    const float present=glass_rain_smoothstep(a[0],a[0]+0.06f,L->density),land=(0.02f+0.43f*a[1])*16.0f;
    if(present<=0.0f || age<land)return 0;
    glass_rain_bytes(glass_rain_more(hh),b);
    const float size=fminf((L->rMin+(L->rMax-L->rMin)*powf(b[0],L->tail))*L->size,0.5f*L->cell)*present;
    if(size*glass_rain_smoothstep(land,land+0.12f,age)<0.45f)return 0;
    *out=(struct GlassRainBead){(float)gx*L->cell+size+a[2]*(L->cell-2.0f*size),((float)gy+a[3])*L->cell,size,land,age,
        GLASS_RAIN_NUDGE_RELAND+GLASS_RAIN_NUDGE_RELAND_SPAN*b[1]};
    return 1;
}
static inline float glass_rain_segment_distance(const float s[4],float x,float y)
{
    const float dx=s[2]-s[0],dy=s[3]-s[1],l2=dx*dx+dy*dy;
    float u=l2>0.0f?((x-s[0])*dx+(y-s[1])*dy)/l2:0.0f;
    u=u<0.0f?0.0f:u>1.0f?1.0f:u;
    return hypotf(x-s[0]-u*dx,y-s[1]-u*dy);
}
static inline const struct GlassRainNudgeEvent *glass_rain_nudge_event(const struct GlassRainNudger *n,unsigned i)
{
    return &n->events[(n->first+i)%GLASS_RAIN_NUDGE_MAX];
}
/* Replays the events (oldest first) on one bead (quad.frag rain_nudge_keep):
 * age is the bead's age at rain time now, and only what happened before the
 * bead was upto old counts. A bead the pointer reaches while it rests is
 * taken (*cleared: its age then) and lands again delay later (*from).
 * Returns whether any event took it. */
static inline int glass_rain_nudge_replay(const struct GlassRainNudger *n,float now,const struct GlassRainBead *b,float upto,
                                          float *cleared,float *from)
{
    *cleared=-1.0f;*from=b->land;
    for(unsigned i=0;i<n->count;++i){
        const struct GlassRainNudgeEvent *e=glass_rain_nudge_event(n,i);
        const float at=b->age-glass_rain_mod(now-e->t,256.0f);
        if(at<*from || at>=upto || glass_rain_segment_distance(e->seg,b->cx,b->cy)>e->radius+b->size)continue;
        *cleared=at;*from=at+b->delay;
    }
    return *cleared>=0.0f;
}
/* How much of a resting bead shows at age upto: 1 untouched or grown in
 * again; it runs into the merged drop over GLASS_RAIN_NUDGE_MERGE. */
static inline float glass_rain_nudge_keep(const struct GlassRainNudger *n,float now,const struct GlassRainBead *b,float upto)
{
    float cleared,from;
    if(!glass_rain_nudge_replay(n,now,b,upto,&cleared,&from))return 1.0f;
    if(upto<from)return 1.0f-glass_rain_smoothstep(cleared,cleared+GLASS_RAIN_NUDGE_MERGE,upto);
    return glass_rain_smoothstep(from,from+0.12f,upto);
}

/* The rain clock at now, in seconds (the frame's time, without moving it). */
static inline float glass_rain_clock_at(const struct GlassRain *r,uint64_t now)
{
    double ns=(double)r->clockNs;
    if(now>r->clockAtNs)ns+=fmod((double)(now-r->clockAtNs)*r->speed,(double)GLASS_RAIN_PERIOD_NS);
    return (float)(fmod(ns,(double)GLASS_RAIN_PERIOD_NS)/1e9);
}

/* The pointer this frame. scale: logical to desktop pixels (quad.frag's
 * height/1080, at least 1); overGlass: the pointer is over glass that it
 * rains on; fullscreen: a fullscreen app or game has focus. */
struct GlassRainPointer { float x,y,scale;int known,overGlass,fullscreen; };

static inline void glass_rain_nudge_expire(struct GlassRain *r,float now)
{
    struct GlassRainNudger *n=&r->nudge;
    while(n->count && glass_rain_mod(now-glass_rain_nudge_event(n,0)->t,256.0f)>GLASS_RAIN_NUDGE_LIFE){
        n->first=(n->first+1)%GLASS_RAIN_NUDGE_MAX;--n->count;
    }
}

/* Feed the pointer, once a frame, after glass_rain_frame. Returns 1 when it
 * nudged drops (a new event for quad.frag; glass_rain_nudge_pack). */
static inline int glass_rain_cursor(struct GlassRain *r,uint64_t now,const struct GlassRainPointer *p,const struct GlassRainTune *tune)
{
    struct GlassRainNudger *n=&r->nudge;
    const float clock=glass_rain_clock_at(r,now);
    glass_rain_nudge_expire(r,clock);
    if(!n->tokenNs)n->tokens=GLASS_RAIN_NUDGE_BURST;
    else if(now>n->tokenNs)n->tokens=fminf(GLASS_RAIN_NUDGE_BURST,n->tokens+(float)((double)(now-n->tokenNs)*1e-9)*GLASS_RAIN_NUDGE_RATE);
    n->tokenNs=now;
    const float strength=glass_rain_tune_clamp(GLASS_RAIN_TUNE_NUDGE,tune->v[GLASS_RAIN_TUNE_NUDGE]);
    if(!p->known || p->fullscreen || r->paused || !r->enabled || strength<=0.0f || r->drawn<=GLASS_RAIN_MIN || !(p->scale>0.0f)){
        n->tracking=0;return 0;
    }
    const float px=n->x,py=n->y;const uint64_t pns=n->ns;const int tracked=n->tracking;
    n->x=p->x;n->y=p->y;n->ns=now;n->tracking=1;
    if(!tracked || now<=pns || now-pns>GLASS_RAIN_NUDGE_GAP_NS)return 0;
    const float dx=p->x-px,dy=p->y-py,len=hypotf(dx,dy);
    const float speed=len/(float)((double)(now-pns)*1e-9)/p->scale;
    if(!(speed>=GLASS_RAIN_NUDGE_SPEED_MIN && speed<=GLASS_RAIN_NUDGE_SPEED_MAX) || !p->overGlass)return 0;
    if(n->lastNs && now-n->lastNs<GLASS_RAIN_NUDGE_SPACING_NS)return 0;
    if(n->tokens<1.0f || n->count>=GLASS_RAIN_NUDGE_MAX){++n->refused;return 0;}
    const float f=(speed-GLASS_RAIN_NUDGE_SPEED_MIN)/(GLASS_RAIN_NUDGE_SPEED_MAX-GLASS_RAIN_NUDGE_SPEED_MIN);
    const float radius=(GLASS_RAIN_NUDGE_RADIUS_MIN+(GLASS_RAIN_NUDGE_RADIUS_MAX-GLASS_RAIN_NUDGE_RADIUS_MIN)*f)*p->scale;
    const float reach=fminf(len,radius);
    struct GlassRainNudgeEvent e={
        .seg={p->x-dx/len*reach,p->y-dy/len*reach,p->x,p->y},.t=clock,.radius=radius,
        .push=dx/len*fminf(speed/1200.0f,1.0f)*4.0f*p->scale*strength,
        .wobble=fminf(0.35f,(0.10f+0.12f*f)*strength)};
    /* The beads it reaches, as the shader will see them (the earlier events replayed). */
    struct GlassRainBeads layers[2];
    glass_rain_bead_layers(r->drawn,tune,p->scale,layers);
    struct GlassRainBead found[GLASS_RAIN_NUDGE_SEEN];float gap[GLASS_RAIN_NUDGE_SEEN];unsigned seen=0;
    const float x0=fminf(e.seg[0],e.seg[2])-radius,x1=fmaxf(e.seg[0],e.seg[2])+radius;
    const float y0=fminf(e.seg[1],e.seg[3])-radius,y1=fmaxf(e.seg[1],e.seg[3])+radius;
    for(unsigned l=0;l<2;++l){
        const struct GlassRainBeads *L=&layers[l];
        if(L->density<=0.0f)continue;
        const float pad=0.5f*L->cell;   /* a bead's radius is at most half a cell */
        for(int gy=(int)floorf((y0-pad)/L->cell)-1;gy<=(int)floorf((y1+pad)/L->cell);++gy)
            for(int gx=(int)floorf((x0-pad)/L->cell);gx<=(int)floorf((x1+pad)/L->cell);++gx){
                struct GlassRainBead b;float cleared,from;
                if(!glass_rain_bead_at(L,gx,gy,clock,&b))continue;
                if(glass_rain_segment_distance(e.seg,b.cx,b.cy)>radius+b.size)continue;
                glass_rain_nudge_replay(n,clock,&b,b.age+1.0f,&cleared,&from);
                if(b.age<from)continue;   /* taken already, not landed again */
                /* Kept nearest first (by the gap from the path to the bead's edge). */
                const float g=glass_rain_segment_distance(e.seg,b.cx,b.cy)-b.size;
                unsigned at=seen<GLASS_RAIN_NUDGE_SEEN?seen++:GLASS_RAIN_NUDGE_SEEN;
                while(at>0 && gap[at-1]>g){if(at<GLASS_RAIN_NUDGE_SEEN){gap[at]=gap[at-1];found[at]=found[at-1];}--at;}
                if(at<GLASS_RAIN_NUDGE_SEEN){gap[at]=g;found[at]=b;}
            }
    }
    if(!seen)return 0;   /* nothing there: it costs nothing */
    /* At most GLASS_RAIN_NUDGE_TAKE beads: the reach is drawn in to between
     * the last one taken and the next, so the shader takes the same ones. */
    unsigned take=seen<GLASS_RAIN_NUDGE_TAKE?seen:GLASS_RAIN_NUDGE_TAKE;
    if(seen>take){
        while(take>1 && gap[take]-gap[take-1]<0.02f)--take;   /* a tie: take fewer rather than more */
        e.radius=0.5f*(gap[take-1]+gap[take]);
    }
    float volume=0.0f,mx=0.0f,my=0.0f,largest=0.0f,lx=0.0f,ly=0.0f;
    for(unsigned i=0;i<take;++i){
        const struct GlassRainBead *b=&found[i];
        const float v=b->size*b->size*b->size;
        volume+=v;mx+=v*b->cx;my+=v*b->cy;
        if(b->size>largest){largest=b->size;lx=b->cx;ly=b->cy;}
    }
    const float sizeTune=glass_rain_tune_seen(tune,GLASS_RAIN_TUNE_SIZE);
    float merged=cbrtf(volume);
    merged=fminf(merged,fmaxf(largest,fminf(1.5f*largest,14.0f*p->scale*sizeTune)));
    const uint32_t jitter=glass_rain_hash((int)n->serial,0,n->seed);
    e.drop[0]=mx/volume;e.drop[1]=my/volume;e.drop[2]=merged;e.drop[3]=largest;
    e.from[0]=lx;e.from[1]=ly;e.from[2]=((float)(jitter&0xffffu)+0.5f)/65536.0f;
    n->events[(n->first+n->count)%GLASS_RAIN_NUDGE_MAX]=e;++n->count;
    n->tokens-=1.0f;n->lastNs=now;++n->serial;++n->made;
    return 1;
}

/* The events for quad.frag, oldest first; none once rain has stopped. */
static inline void glass_rain_nudge_pack(const struct GlassRain *r,struct GlassRainNudgeBlock *out)
{
    memset(out,0,sizeof(*out));
    if(r->drawn<=0.0f)return;
    for(unsigned i=0;i<r->nudge.count;++i)out->events[i]=*glass_rain_nudge_event(&r->nudge,i);
    out->count=r->nudge.count;
}
