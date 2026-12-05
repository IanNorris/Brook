#pragma once

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define GLASS_SNOW_TUNE_PATH "/tmp/brook-glass-snow-params"
enum { GLASS_SNOW_TUNE_FILE_MAX = 2048 };

enum GlassSnowTuneKey {
    GLASS_SNOW_TUNE_SPEED,
    GLASS_SNOW_TUNE_WIND,
    GLASS_SNOW_TUNE_SWAY,
    GLASS_SNOW_TUNE_DENSITY,
    GLASS_SNOW_TUNE_SIZE,
    GLASS_SNOW_TUNE_NEAR,
    GLASS_SNOW_TUNE_FRONT,
    GLASS_SNOW_TUNE_SETTLE_RATE,
    GLASS_SNOW_TUNE_MAX_HEIGHT,
    GLASS_SNOW_TUNE_MELT,
    GLASS_SNOW_TUNE_SPARKLE,
    GLASS_SNOW_TUNE_GRIP,
    GLASS_SNOW_TUNE_BURST,
    GLASS_SNOW_TUNE_GRAVITY,
    GLASS_SNOW_TUNE_BRUSH,
    GLASS_SNOW_TUNE_KEYS,
};

struct GlassSnowTune { float v[GLASS_SNOW_TUNE_KEYS]; };
struct GlassSnowTuneSpec { const char *name; float minimum,maximum,initial; const char *description; };

static const struct GlassSnowTuneSpec glassSnowTuneKeys[GLASS_SNOW_TUNE_KEYS]={
    {"speed",.25f,4,1,"the snow clock"},
    {"wind",0,4,1,"horizontal wind and gust strength"},
    {"sway",0,4,1,"flake sway amplitude"},
    {"density",0,2,1,"the number of falling flakes"},
    {"size",.5f,2,1,"falling flake size"},
    {"near",0,2,1,"the number of near flakes"},
    {"front",0,1,0,"experimental fraction of near flakes in front of windows"},
    {"settle_rate",0,4,1,"cap accumulation rate"},
    {"max_height",0,2,1,"maximum cap height"},
    {"melt",0,4,1,"cap melt rate between showers"},
    {"sparkle",0,2,1,"cap glint intensity"},
    {"grip",.25f,4,1,"acceleration thresholds for shedding snow"},
    {"burst",0,2,1,"shed particle count"},
    {"gravity",0,4,1,"shed particle gravity"},
    {"brush",0,4,1,"reserved for the Phase 2 cursor brush"},
};

static inline void glass_snow_tune_defaults(struct GlassSnowTune *t)
{
    for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i)t->v[i]=glassSnowTuneKeys[i].initial;
}

static inline int glass_snow_tune_key(const char *name,size_t n)
{
    for(unsigned i=0;i<GLASS_SNOW_TUNE_KEYS;++i)
        if(strlen(glassSnowTuneKeys[i].name)==n && !memcmp(name,glassSnowTuneKeys[i].name,n))return (int)i;
    return -1;
}

static inline int glass_snow_tune_space(char ch)
{
    return ch==' ' || ch=='\t' || ch=='\r';
}

static inline int glass_snow_tune_value(unsigned key,const char *value,size_t n,float *out,int *clamped)
{
    char buffer[64];
    if(key>=GLASS_SNOW_TUNE_KEYS || !n || n>=sizeof(buffer) || memchr(value,0,n) || memchr(value,'\n',n))return 0;
    memcpy(buffer,value,n);
    buffer[n]=0;
    char *end=NULL;
    const double parsed=strtod(buffer,&end);
    if(end==buffer || !isfinite(parsed))return 0;
    while(glass_snow_tune_space(*end))++end;
    if(*end)return 0;
    const struct GlassSnowTuneSpec *spec=&glassSnowTuneKeys[key];
    const double bounded=parsed<spec->minimum?spec->minimum:parsed>spec->maximum?spec->maximum:parsed;
    *out=bounded==0?0.0f:(float)bounded;
    if(clamped)*clamped=bounded!=parsed;
    return 1;
}

/* Start from the built-in values. Unknown or malformed lines are ignored.
 * Finite values are clamped; repeated keys use the last valid entry.
 * The result counts valid assignments, including repeats. */
static inline unsigned glass_snow_tune_parse(const char *text,size_t n,struct GlassSnowTune *t)
{
    unsigned assignments=0;
    glass_snow_tune_defaults(t);
    if(n>GLASS_SNOW_TUNE_FILE_MAX)return 0;
    for(size_t first=0;text && first<n;){
        size_t end=first;
        while(end<n && text[end]!='\n')++end;
        size_t comment=first;
        while(comment<end && text[comment]!='#')++comment;
        size_t start=first;
        while(start<comment && glass_snow_tune_space(text[start]))++start;
        size_t equals=start;
        while(equals<comment && text[equals]!='=')++equals;
        if(equals<comment){
            size_t trim=equals;
            while(trim>start && glass_snow_tune_space(text[trim-1]))--trim;
            const int key=glass_snow_tune_key(text+start,trim-start);
            if(key>=0 && glass_snow_tune_value((unsigned)key,text+equals+1,comment-equals-1,&t->v[key],NULL))
                ++assignments;
        }
        first=end+1;
    }
    return assignments;
}
