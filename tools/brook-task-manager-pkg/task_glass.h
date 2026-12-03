#pragma once

#include <glib.h>

enum TaskGlassMetric {
    TASK_GLASS_CPU, TASK_GLASS_GPU, TASK_GLASS_PACING, TASK_GLASS_FENCE,
    TASK_GLASS_LATCH, TASK_GLASS_HANDOFF, TASK_GLASS_METRICS
};

struct TaskGlassDuration {
    guint64 count;
    guint64 ns;
};

struct TaskGlassSample {
    guint64 pid, started, seq, monotonic;
    struct TaskGlassDuration duration[TASK_GLASS_METRICS];
};

gboolean task_glass_read(struct TaskGlassSample *sample);
gboolean task_glass_parse(const char *data, gsize length, guint64 now,
                          struct TaskGlassSample *sample);
double task_glass_delta(const struct TaskGlassSample *first,
                        const struct TaskGlassSample *last, enum TaskGlassMetric metric);
