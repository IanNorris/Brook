#pragma once
/* Rain on glass: the renderer-side state (quad.frag glass_rain() draws it).
 *
 * Intensity follows system load. The kernel exports its latest CPU and GPU
 * busy samples (desktop_layers_abi.h, surfaces v3); the load is the larger of
 * the two (CPU alone when no GPU figure exists), smoothed here with an
 * exponential of time constant GLASS_RAIN_TAU_NS so rain builds and eases
 * over seconds. Load below GLASS_RAIN_LOAD_LOW is dry (a quiet desktop, and
 * the effect's own small cost, never start it); GLASS_RAIN_LOAD_HIGH pours.
 *
 * Control (polled about once a second): boot feature glass-rain (the
 * supervisor passes BROOK_RENDER_RAIN=0 when it is off) and the runtime
 * file /tmp/brook-glass-rain: "0" off, "auto" load-driven (also the default
 * without the file), or a number 0.0-1.0 forcing that intensity.
 *
 * Cost: while the drawn intensity is above GLASS_RAIN_MIN the renderer adds
 * damage over the visible glass rectangles at most every
 * GLASS_RAIN_FRAME_NS (30 Hz), and none when no glass is visible. When it
 * falls to the threshold one last frame draws the glass without rain; after
 * that nothing is added, so an idle desktop stays idle. A rain frame the
 * renderer defers or fails is asked for again at the next poll until
 * glass_rain_presented() (so the clearing frame cannot be lost). Pure
 * logic: no syscalls or files (glass_rain_test.c). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define GLASS_RAIN_TAU_NS 6000000000ull
#define GLASS_RAIN_FRAME_NS 33333334ull      /* 30 Hz */
#define GLASS_RAIN_PERIOD_NS 256000000000ull /* every timed pattern in quad.frag divides it */
#define GLASS_RAIN_MIN 0.01f
#define GLASS_RAIN_LOAD_LOW 0.15f
#define GLASS_RAIN_LOAD_HIGH 0.90f

enum GlassRainMode { GLASS_RAIN_OFF=0, GLASS_RAIN_AUTO=1, GLASS_RAIN_FORCED=2 };

struct GlassRain {
    int enabled;             /* boot feature on */
    enum GlassRainMode mode;
    float forced;            /* GLASS_RAIN_FORCED */
    float load;              /* smoothed 0..1 */
    int primed;              /* load holds a sample */
    uint64_t loadNs;         /* time of the last smoothing step */
    uint64_t epochNs;        /* rain clock origin */
    uint64_t frameNs;        /* last presented rain frame */
    float time,drawn;        /* what the glass shows: shader time and intensity */
    int owed;                /* a rain frame was asked for and not yet presented */
    int paused;              /* a fullscreen client has focus: auto mode stays dry on every head */
};

static inline void glass_rain_init(struct GlassRain *r,int enabled,uint64_t now)
{
    memset(r,0,sizeof(*r));
    r->enabled=enabled!=0;r->mode=GLASS_RAIN_AUTO;r->epochNs=now;
}

/* The runtime file's text: "0", "auto", or a number in [0,1]; anything else
 * (including a missing file, n == 0) is "auto". Returns the mode. */
static inline enum GlassRainMode glass_rain_parse(const char *text,size_t n,float *forced)
{
    char b[32];
    if(!text || !n)return GLASS_RAIN_AUTO;
    if(n>=sizeof(b))n=sizeof(b)-1;
    memcpy(b,text,n);b[n]=0;
    while(n && (b[n-1]=='\n' || b[n-1]=='\r' || b[n-1]==' ' || b[n-1]=='\t'))b[--n]=0;
    const char *s=b;while(*s==' ' || *s=='\t')++s;
    if(!strcmp(s,"auto") || !*s)return GLASS_RAIN_AUTO;
    char *end=NULL;const double v=strtod(s,&end);
    if(end==s || *end || !(v>=0.0 && v<=1.0))return GLASS_RAIN_AUTO;
    if(v==0.0)return GLASS_RAIN_OFF;
    *forced=(float)v;
    return GLASS_RAIN_FORCED;
}

/* Kernel load word (desktop_layers_abi.h BROOK_DESKTOP_LOAD_*) to 0..1, or
 * -1 when it carries nothing. max(CPU, GPU); CPU alone without a GPU figure. */
static inline float glass_rain_load_sample(uint64_t word)
{
    const int cpuValid=(word>>32)&1u,gpuValid=(word>>33)&1u;
    if(!cpuValid && !gpuValid)return -1.0f;
    uint32_t cpu=cpuValid?(uint32_t)(word&0xffffu):0u,gpu=gpuValid?(uint32_t)((word>>16)&0xffffu):0u;
    if(cpu>1000u)cpu=1000u;
    if(gpu>1000u)gpu=1000u;
    return (float)(cpu>gpu?cpu:gpu)/1000.0f;
}

/* One smoothing step toward sample (0..1) at now: x += (s - x)(1 - e^(-dt/tau)).
 * The first sample (or one after a gap of 10 tau) is taken as it is. */
static inline void glass_rain_feed(struct GlassRain *r,uint64_t now,float sample)
{
    if(sample<0.0f)return;
    if(sample>1.0f)sample=1.0f;
    if(!r->primed || now<r->loadNs || now-r->loadNs>10*GLASS_RAIN_TAU_NS){
        r->load=sample;r->primed=1;r->loadNs=now;return;
    }
    const double dt=(double)(now-r->loadNs);
    r->load+=(sample-r->load)*(float)(1.0-exp(-dt/(double)GLASS_RAIN_TAU_NS));
    r->loadNs=now;
}

/* The intensity the rain should have now (before the frame-rate gate). */
static inline float glass_rain_target(const struct GlassRain *r)
{
    if(!r->enabled || r->mode==GLASS_RAIN_OFF)return 0.0f;
    if(r->mode==GLASS_RAIN_FORCED)return r->forced;
    /* The load a fullscreen game makes is the game's, not the desktop's;
     * raining on the other head would only cost the game frames. */
    if(r->paused || !r->primed)return 0.0f;
    float x=(r->load-GLASS_RAIN_LOAD_LOW)/(GLASS_RAIN_LOAD_HIGH-GLASS_RAIN_LOAD_LOW);
    if(x<=0.0f)return 0.0f;
    if(x>1.0f)x=1.0f;
    return x*x*(3.0f-2.0f*x);
}

/* Once per renderer poll, before damage is decided. glassVisible: the frame
 * has at least one glass rectangle on screen. Returns 1 when this frame must
 * redraw the glass rectangles (add their damage); r->time and r->drawn are
 * then what every glass draw of the frame uses (other frames keep the
 * values of the last rain frame, so partial redraws match). */
static inline int glass_rain_frame(struct GlassRain *r,uint64_t now,int glassVisible)
{
    const float want=glass_rain_target(r);
    if(want>GLASS_RAIN_MIN){
        if(!glassVisible){r->owed=0;return 0;}
        if(!r->owed && r->frameNs && now>=r->frameNs && now-r->frameNs<GLASS_RAIN_FRAME_NS)return 0;
        r->time=(float)((double)((now-r->epochNs)%GLASS_RAIN_PERIOD_NS)/1e9);
        r->drawn=want;r->owed=1;
        return 1;
    }
    if(r->drawn>0.0f || r->owed){
        /* Dry again: one frame without rain clears the drops. Without glass
         * on screen there is nothing to clear; the next glass draw is plain. */
        r->drawn=0.0f;r->frameNs=0;r->owed=glassVisible;
        return glassVisible;
    }
    return 0;
}
/* The frame that glass_rain_frame() asked for reached the screen. */
static inline void glass_rain_presented(struct GlassRain *r,uint64_t now)
{
    if(!r->owed)return;
    r->owed=0;
    if(r->drawn>0.0f)r->frameNs=now;
}
