#pragma once

#include "brook_weather_preferences.h"
#include "glass_rain_preferences_file.h"

struct DesktopWeatherFile {
    struct GlassRainPreferencesFile file;
    struct BrookWeatherPreferences settings;
    uint64_t read_at;
    double prefill;
};

static inline struct BrookWeatherPreferences desktop_weather_requested(struct DesktopWeatherFile *state)
{
    struct BrookWeatherPreferences out=state->settings;
    state->prefill=-1;
    struct stat identity;
    const int fd=glass_rain_open_config("/tmp/brook-glass-weather",&identity);
    if (fd<0) return out;
    char text[192],*next=NULL;
    const size_t count=glass_rain_read_text(fd,text,sizeof(text));
    close(fd);
    if (!count || count>=sizeof(text) || memchr(text,0,count)) return out;
    text[count]=0;
    const char *mode=strtok_r(text," \t\r\n",&next);
    if (!mode) return out;
    const int kind=brook_rain_value(mode,brook_weather_kind_keys,4);
    if (kind>=0 && kind!=BROOK_WEATHER_SEASONAL) out.kind=(enum BrookWeatherKind)kind;
    else if (strcmp(mode,"auto")) return state->settings;
    for (const char *token=strtok_r(NULL," \t\r\n",&next);token;token=strtok_r(NULL," \t\r\n",&next)) {
        const char *value=strchr(token,'=');
        if (!value) continue;
        char *end=NULL;
        const double v=strtod(value+1,&end);
        if (end==value+1 || *end) continue;
        const size_t length=(size_t)(value-token);
        if (length==6 && !memcmp(token,"amount",6) && v>=0 && v<=2)
            out.amount_percent=(unsigned)(v*100+0.5);
        if (length==6 && !memcmp(token,"settle",6) && v>=0 && v<=1)
            state->prefill=v;
    }
    return out;
}

static inline struct BrookWeatherPreferences desktop_weather_reload(struct DesktopWeatherFile *state)
{
    struct stat identity;
    char path[512];
    const int fd=brook_weather_preferences_path(getenv("BROOK_USER_SETTINGS"),path,sizeof(path)) ?
        glass_rain_open_config(path,&identity):-1;
    if (fd<0 && (!state->file.initialized || errno==ENOENT)) {
        state->settings=brook_weather_defaults();
        state->file.initialized=1;state->file.present=0;
    } else if (fd>=0) {
        if (!state->file.present || !glass_rain_file_same(&state->file.identity,&identity)) {
            char text[BROOK_RAIN_FILE_MAX+1];
            const size_t n=glass_rain_read_text(fd,text,sizeof(text));
            struct BrookWeatherPreferences parsed;
            if (n<sizeof(text) && !memchr(text,0,n)) {
                text[n]=0;
                if (brook_weather_parse_preferences(text,&parsed)) state->settings=parsed;
            }
            state->file.identity=identity;state->file.initialized=1;state->file.present=1;
        }
        close(fd);
    }
    struct BrookWeatherPreferences out=desktop_weather_requested(state);
    if (out.kind==BROOK_WEATHER_SEASONAL) {
        const time_t now=time(NULL);
        struct tm local;
        out.kind=brook_weather_resolve(out.kind,localtime_r(&now,&local)?(unsigned)local.tm_mon+1:0);
    }
    return out;
}
