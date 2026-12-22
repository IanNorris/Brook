#ifndef BROOK_TASKBAR_MEDIA_H
#define BROOK_TASKBAR_MEDIA_H
#include "brook_taskbar.h"
enum {
    BROOK_TASKBAR_OP_GET_MEDIA = 4,
    BROOK_TASKBAR_OP_SET_MEDIA = 5
};
static inline int brook_taskbar_media_setting(int prior, const char *line) {
    const char *key = "taskbar_media=";
    while (*key && *line == *key) { ++line; ++key; }
    if (*key || (*line != '0' && *line != '1')) return prior;
    const int value = *line++ - '0';
    while (*line == ' ' || *line == '\t' || *line == '\r') ++line;
    return *line ? prior : value;
}
#endif
