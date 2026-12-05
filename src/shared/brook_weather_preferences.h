#pragma once

#include "brook_rain_preferences.h"

#define BROOK_WEATHER_FILE_NAME "weather.ini"
#define BROOK_WEATHER_GROUP "Weather"
#define BROOK_WEATHER_KIND_KEY "kind"
#define BROOK_SNOW_GROUP "Snow"
#define BROOK_SNOW_AMOUNT_KEY "amount_percent"
#define BROOK_SNOW_FALL_KEY "fall"
#define BROOK_SNOW_SETTLE_KEY "settle"

enum BrookWeatherKind { BROOK_WEATHER_OFF, BROOK_WEATHER_RAIN, BROOK_WEATHER_SNOW, BROOK_WEATHER_SEASONAL };
enum BrookSnowFall { BROOK_SNOW_SHOWERS, BROOK_SNOW_STEADY };

struct BrookWeatherPreferences {
    enum BrookWeatherKind kind;
    unsigned amount_percent;
    enum BrookSnowFall fall;
    int settle;
};

static const char *const brook_weather_kind_keys[] = {"off", "rain", "snow", "seasonal"};
static const char *const brook_snow_fall_keys[] = {"showers", "steady"};
static const char *const brook_snow_settle_keys[] = {"off", "on"};

static inline struct BrookWeatherPreferences brook_weather_defaults(void)
{
    const struct BrookWeatherPreferences defaults = {BROOK_WEATHER_RAIN, 100, BROOK_SNOW_SHOWERS, 1};
    return defaults;
}

static inline enum BrookWeatherKind brook_weather_resolve(enum BrookWeatherKind kind, unsigned local_month)
{
    if (kind != BROOK_WEATHER_SEASONAL) return kind;
    return local_month == 12 || local_month == 1 || local_month == 2 ?
        BROOK_WEATHER_SNOW : BROOK_WEATHER_RAIN;
}

static inline int brook_weather_preferences_path(const char *settings, char *out, size_t capacity)
{
    if (!settings || !*settings) settings = BROOK_USER_SETTINGS_DEFAULT_PATH;
    const char *slash = strrchr(settings, '/');
    const size_t prefix = slash ? (size_t)(slash - settings + 1) : 0;
    if (prefix + sizeof(BROOK_WEATHER_FILE_NAME) > capacity) return 0;
    memcpy(out, settings, prefix);
    memcpy(out + prefix, BROOK_WEATHER_FILE_NAME, sizeof(BROOK_WEATHER_FILE_NAME));
    return 1;
}

/* Missing file keeps the rain path. Accept a kind with optional Snow
 * overrides. Return false on malformed/duplicate known entries, so live
 * reload can keep the last successful snapshot. */
static inline int brook_weather_parse_preferences(char *text, struct BrookWeatherPreferences *out)
{
    struct BrookWeatherPreferences candidate = brook_weather_defaults();
    *out = candidate;
    unsigned group = 0, seen = 0;
    for (char *line = text; line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *entry = brook_rain_trim(line);
        line = next;
        if (!*entry || *entry == '#' || *entry == ';') continue;
        if (*entry == '[') {
            group = !strcmp(entry, "[Weather]") ? 1 : !strcmp(entry, "[Snow]") ? 2 : 0;
            continue;
        }
        if (!group) continue;
        char *value = strchr(entry, '=');
        if (!value) return 0;
        *value++ = 0;
        entry = brook_rain_trim(entry);
        value = brook_rain_trim(value);
        unsigned key;
        int choice;
        if (group == 1 && !strcmp(entry, BROOK_WEATHER_KIND_KEY)) {
            key = 1;
            choice = brook_rain_value(value, brook_weather_kind_keys, 4);
            if (choice >= 0) candidate.kind = (enum BrookWeatherKind)choice;
        } else if (group == 2 && !strcmp(entry, BROOK_SNOW_AMOUNT_KEY)) {
            key = 2;
            choice = brook_rain_scale(value);
            if (choice >= 0) candidate.amount_percent = (unsigned)choice;
        } else if (group == 2 && !strcmp(entry, BROOK_SNOW_FALL_KEY)) {
            key = 4;
            choice = brook_rain_value(value, brook_snow_fall_keys, 2);
            if (choice >= 0) candidate.fall = (enum BrookSnowFall)choice;
        } else if (group == 2 && !strcmp(entry, BROOK_SNOW_SETTLE_KEY)) {
            key = 8;
            choice = brook_rain_value(value, brook_snow_settle_keys, 2);
            if (choice >= 0) candidate.settle = choice;
        } else continue;
        if (choice < 0 || (seen & key)) return 0;
        seen |= key;
    }
    if (!(seen & 1)) return 0;
    *out = candidate;
    return 1;
}
