#ifndef BROOK_GLASS_STRESS_METRICS_H
#define BROOK_GLASS_STRESS_METRICS_H

#include <stdbool.h>
#include <stdint.h>

#define STRESS_DESKTOP_STATS_PATH "/tmp/brook-desktop-stats.json"

struct stress_counter {
    uint64_t value;
    bool valid;
    bool seen;
};

struct stress_proc_stats {
    struct stress_counter switches;
    struct stress_counter runnable;
    struct stress_counter blocked;
};

void stress_proc_stats_line(struct stress_proc_stats *stats, const char *line);
double stress_context_switch_rate(struct stress_proc_stats first, uint64_t first_ns,
                                  struct stress_proc_stats last, uint64_t last_ns);
double stress_runnable(struct stress_proc_stats stats);
double stress_tagged_io_blocked(struct stress_proc_stats stats, bool brook);
double stress_rain_intensity(const char *path, uint64_t now_ns);

#endif
