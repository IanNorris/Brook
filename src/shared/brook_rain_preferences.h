#pragma once

#include <stddef.h>
#include <string.h>
#include "brook_experience_config.h"

#define BROOK_RAIN_FILE_NAME "rain.ini"
#define BROOK_RAIN_GROUP "Rain"
#define BROOK_RAIN_MODE_KEY "mode"
#define BROOK_RAIN_SCALE_KEY "scale_percent"
#define BROOK_RAIN_DRIVER_KEY "driver"

enum BrookRainMode {
    BROOK_RAIN_OFF, BROOK_RAIN_APP_DECIDES, BROOK_RAIN_ON, BROOK_RAIN_ALWAYS,
    BROOK_RAIN_MODE_COUNT
};

enum BrookRainDriver {
    BROOK_RAIN_SYSTEM, BROOK_RAIN_CPU, BROOK_RAIN_GPU, BROOK_RAIN_DRIVER_COUNT
};

enum { BROOK_RAIN_SCALE_DEFAULT=100, BROOK_RAIN_SCALE_MAX=200, BROOK_RAIN_FILE_MAX=512 };

struct BrookRainPreferences {
    enum BrookRainMode mode;
    unsigned scale;
    enum BrookRainDriver driver;
};

static const char *const brook_rain_mode_keys[]={"off","app-decides","on","always"};
static const char *const brook_rain_driver_keys[]={"system","cpu","gpu"};

static inline struct BrookRainPreferences brook_rain_defaults(void)
{
    return (struct BrookRainPreferences){BROOK_RAIN_ON,BROOK_RAIN_SCALE_DEFAULT,BROOK_RAIN_SYSTEM};
}

static inline int brook_rain_preferences_equal(struct BrookRainPreferences a,struct BrookRainPreferences b)
{
    return a.mode==b.mode && a.scale==b.scale && a.driver==b.driver;
}

static inline int brook_rain_preferences_path(const char *settings,char *out,size_t capacity)
{
    if(!settings || !*settings)settings=BROOK_USER_SETTINGS_DEFAULT_PATH;
    const char *slash=strrchr(settings,'/');
    const size_t parent=slash?(size_t)(slash-settings+1):0;
    if(parent+sizeof(BROOK_RAIN_FILE_NAME)>capacity)return 0;
    memcpy(out,settings,parent);
    memcpy(out+parent,BROOK_RAIN_FILE_NAME,sizeof(BROOK_RAIN_FILE_NAME));
    return 1;
}

static inline char *brook_rain_trim(char *s)
{
    while(*s==' ' || *s=='\t' || *s=='\r' || *s=='\n')++s;
    char *end=s+strlen(s);
    while(end>s && (end[-1]==' ' || end[-1]=='\t' || end[-1]=='\r' || end[-1]=='\n'))*--end=0;
    return s;
}

static inline int brook_rain_value(const char *value,const char *const choices[],unsigned n)
{
    for(unsigned i=0;i<n;++i)
        if(!strcmp(value,choices[i]))return (int)i;
    return -1;
}

static inline int brook_rain_scale(const char *value)
{
    unsigned scale=0,n=0;
    for(;*value;++value){
        if(*value<'0' || *value>'9' || ++n>3)return -1;
        scale=scale*10u+(unsigned)(*value-'0');
    }
    return n && scale<=BROOK_RAIN_SCALE_MAX?(int)scale:-1;
}

/* The caller owns text and includes a NUL terminator. The result always has
 * safe defaults for missing/invalid fields. Return true only for a complete,
 * valid snapshot so live reload can preserve a prior working configuration. */
static inline int brook_rain_parse_preferences(char *text,struct BrookRainPreferences *out)
{
    *out=brook_rain_defaults();
    int inRain=0,valid=1;
    unsigned seen=0;
    for(char *line=text;line;){
        char *next=strchr(line,'\n');
        if(next)*next++=0;
        char *entry=brook_rain_trim(line);
        line=next;
        if(!*entry || *entry=='#' || *entry==';')continue;
        if(*entry=='['){
            inRain=!strcmp(entry,"[" BROOK_RAIN_GROUP "]");
            continue;
        }
        if(!inRain)continue;
        char *value=strchr(entry,'=');
        if(!value){valid=0;continue;}
        *value++=0;
        entry=brook_rain_trim(entry);
        value=brook_rain_trim(value);
        unsigned key;
        int choice;
        if(!strcmp(entry,BROOK_RAIN_MODE_KEY)){
            key=1;
            choice=brook_rain_value(value,brook_rain_mode_keys,BROOK_RAIN_MODE_COUNT);
            if(choice>=0)out->mode=(enum BrookRainMode)choice;
        }else if(!strcmp(entry,BROOK_RAIN_SCALE_KEY)){
            key=2;
            choice=brook_rain_scale(value);
            if(choice>=0)out->scale=(unsigned)choice;
        }else if(!strcmp(entry,BROOK_RAIN_DRIVER_KEY)){
            key=4;
            choice=brook_rain_value(value,brook_rain_driver_keys,BROOK_RAIN_DRIVER_COUNT);
            if(choice>=0)out->driver=(enum BrookRainDriver)choice;
        }else continue;
        if((seen&key) || choice<0)valid=0;
        seen|=key;
    }
    return valid && seen==7;
}
