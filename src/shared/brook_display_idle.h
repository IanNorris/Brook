#ifndef BROOK_DISPLAY_IDLE_H
#define BROOK_DISPLAY_IDLE_H

#include <stdint.h>

#define BROOK_DISPLAY_IDLE_KEY "display_idle_seconds"
enum {
    BROOK_DISPLAY_IDLE_DEFAULT = 600,
    BROOK_DISPLAY_IDLE_MAX = 86400,
    BROOK_APPEARANCE_OP_DISPLAY_IDLE_QUERY = 2,
    BROOK_APPEARANCE_OP_DISPLAY_IDLE_SET = 3,
};

static inline uint32_t brook_display_idle_setting(uint32_t before, const char* line)
{
    const char* prefix = BROOK_DISPLAY_IDLE_KEY "=";
    while (*prefix && *line == *prefix) { ++line; ++prefix; }
    if (*prefix) return before;

    uint32_t seconds = 0;
    unsigned digits = 0;
    while (*line >= '0' && *line <= '9' && digits < 5) {
        seconds = seconds * 10 + (uint32_t)(*line++ - '0');
        ++digits;
    }
    while (*line == ' ' || *line == '\t' || *line == '\r') ++line;
    return digits && !*line && seconds <= BROOK_DISPLAY_IDLE_MAX ? seconds : before;
}

#endif
