#pragma once

#include <stddef.h>
#include "glass_snow.h"
#include "quad_plan.h"

enum {
    SNOW_AIR, SNOW_CAP, SNOW_BURST, SNOW_PASS_COUNT,
    SNOW_BURST_MAX = 1024, SNOW_BATCH_MAX = 80, SNOW_CLIP_MAX = 256,
    SNOW_HEAD_MAX = 4
};

struct SnowPush {
    float rect[4], output[2], scale, time;
    float motion[4], appearance[4];
    uint32_t info[4];
};

struct SnowBurst { float position[2], velocity[2], start; uint32_t seed; };
struct SnowBatch {
    struct SnowPush push;
    uint16_t before_layer, first, count, clip_start, clip_count, kind;
};

/* Only populated before submission. The pass records the plan immediately
 * and stages any referenced mutable data in storage owned by its fence. */
struct SnowPassFrame {
    struct SnowBatch batches[SNOW_BATCH_MAX];
    struct QuadRect clips[SNOW_CLIP_MAX];
    const uint8_t *rows[GLASS_SNOW_MAX_LEDGES];
    const struct SnowBurst *bursts;
    unsigned batch_count, clip_count;
    /* Optional output rectangles (by output index) for head-scoped GPU timing:
     * each batch's draws are split at head edges and timed per head. Pixels
     * outside every head (never scanned out) are drawn untagged unless that
     * remainder fragments past QUAD_PLAN_MAX_PIECES. head_count 0 draws and
     * times each batch whole, as before. */
    struct QuadRect heads[SNOW_HEAD_MAX];
    unsigned head_count;
};
