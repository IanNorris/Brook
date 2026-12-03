#pragma once
/* Renderer-side rain state. Load and frame clocks are separate so the
 * renderer can retire asynchronous submissions without crediting a frame
 * that was dropped or a newer policy that has not reached the screen. */
#include "brook_rain_preferences.h"
#include <stdint.h>
#include <stdlib.h>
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
    uint64_t epochNs,frameNs;
    uint64_t revision,submitted;
    float time,drawn;
    int owed;
};

static inline void glass_rain_init(struct GlassRain *r,int enabled,uint64_t now)
{
    *r=(struct GlassRain){.settings=brook_rain_defaults(),.enabled=enabled!=0,.epochNs=now};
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
        r->time=(float)((double)((now-r->epochNs)%GLASS_RAIN_PERIOD_NS)/1e9);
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
