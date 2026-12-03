#include "task_glass.h"

#include <assert.h>
#include <string.h>

int main(void)
{
    const char fixture[] =
        "{\"schema\":\"brook-desktop-stats/1\",\"pid\":42,\"started_ns\":100,"
        "\"seq\":12,\"monotonic_ns\":1000000000,"
        "\"frame_work\":{\"cpu_thread\":{\"count\":9,\"sum_ns\":9000000},"
        "\"gpu_timestamp\":{\"count\":0,\"sum_ns\":0},\"app_gpu_execution\":null},"
        "\"measured_waits\":{"
        "\"pacing_or_idle\":{\"count\":7,\"sum_ns\":100000000},"
        "\"own_fence\":{\"count\":1,\"sum_ns\":0},"
        "\"client_latch\":{\"count\":0,\"sum_ns\":0},"
        "\"present_handoff\":{\"count\":10,\"sum_ns\":10000000}}}";
    struct TaskGlassSample sample = {0};
    assert(task_glass_parse(fixture, strlen(fixture), 1000000000, &sample));
    assert(!task_glass_parse(fixture, strlen(fixture), 4000000001ULL, &sample));
    assert(!task_glass_parse(fixture, strlen(fixture), 999999999, &sample));
    assert(!task_glass_parse("[]", 2, 1000000000, &sample));
    assert(!task_glass_parse(fixture, sizeof(fixture) - 2, 1000000000, &sample));
    assert(!task_glass_parse(fixture, 32769, 1000000000, &sample));
    assert(task_glass_delta(&sample, &sample, TASK_GLASS_CPU) < 0);

    struct TaskGlassSample next = sample;
    ++next.seq;
    next.monotonic += 1000000000;
    next.duration[TASK_GLASS_CPU].count += 3;
    next.duration[TASK_GLASS_CPU].ns += 6000000;
    next.duration[TASK_GLASS_FENCE].ns += 20000000;
    ++next.duration[TASK_GLASS_FENCE].count;
    assert(task_glass_delta(&sample, &next, TASK_GLASS_CPU) == 2.0);
    assert(task_glass_delta(&sample, &next, TASK_GLASS_GPU) < 0);
    assert(task_glass_delta(&sample, &next, TASK_GLASS_FENCE) == 20.0);
    assert(task_glass_delta(&sample, &next, TASK_GLASS_LATCH) == 0.0);
    --next.duration[TASK_GLASS_FENCE].count;
    assert(task_glass_delta(&sample, &next, TASK_GLASS_FENCE) < 0);
    ++next.pid;
    assert(task_glass_delta(&sample, &next, TASK_GLASS_CPU) < 0);
    return 0;
}
