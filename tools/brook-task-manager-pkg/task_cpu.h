#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct TaskCpuCounters {
    uint64_t busy;
    uint64_t unavailable;
} TaskCpuCounters;

// Read the aggregate /proc/stat line. Guest ticks are already included in
// user/nice. Idle, I/O wait and stolen time are not CPU work on this system.
static inline bool task_cpu_parse(const char *line, TaskCpuCounters *out)
{
    if (strncmp(line, "cpu ", 4) != 0)
        return false;

    const char *cursor = line + 4;
    TaskCpuCounters sample = {0};
    for (unsigned field = 0; field < 8; ++field) {
        cursor += strspn(cursor, " \t");
        if (*cursor == '\n' || *cursor == '\0') {
            if (field < 4)
                return false;
            break;
        }
        if (*cursor < '0' || *cursor > '9')
            return false;
        char *end;
        errno = 0;
        const unsigned long long ticks = strtoull(cursor, &end, 10);
        if (errno == ERANGE || (*end && !strchr(" \t\n", *end)))
            return false;
        uint64_t *subtotal = (field == 3 || field == 4 || field == 7) ?
            &sample.unavailable : &sample.busy;
        if (ticks > UINT64_MAX - *subtotal)
            return false;
        *subtotal += ticks;
        cursor = end;
    }
    *out = sample;
    return true;
}

static inline double task_cpu_total_percent(TaskCpuCounters current, TaskCpuCounters previous)
{
    if (current.busy < previous.busy || current.unavailable < previous.unavailable)
        return -1;
    const double busy = (double)(current.busy - previous.busy);
    const double unavailable = (double)(current.unavailable - previous.unavailable);
    return busy + unavailable > 0 ? 100.0 * busy / (busy + unavailable) : -1;
}
