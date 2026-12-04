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
       GLASS_RAIN_TUNE_FADE, GLASS_RAIN_TUNE_COUNT };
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
    for(unsigned i=1;i<GLASS_RAIN_TUNE_COUNT;++i){
        long b=lroundf(glass_rain_tune_clamp(i,t->v[i])*64.0f);
        if(b<0)b=0;
        if(b>255)b=255;
        words[(i-1)/4]|=(uint32_t)b<<(8*((i-1)%4));
    }
}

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
};

static inline void glass_rain_init(struct GlassRain *r,int enabled,uint64_t now)
{
    *r=(struct GlassRain){.settings=brook_rain_defaults(),.enabled=enabled!=0,.clockAtNs=now,.speed=1.0f};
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
