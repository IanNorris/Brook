#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#define BROOK_MOTION_WINDOW_NS 900000000ull
#define BROOK_MOTION_JOLT_NS 120000000ull

struct BrookMotionAxis {
    double extreme, pivot;
    uint64_t turns[3];
    int sign;
    unsigned count;
};

struct BrookMotionGesture {
    struct BrookMotionAxis axis[2];
    double position[2], velocity[2];
    uint64_t sampled_ns, jolted_ns;
    int initialized, jolted;
};

struct BrookMotionResult {
    double vx, vy;
    double shed;
    int shake;
};

static inline int brook_motion_reversal(struct BrookMotionAxis *axis, double position,
                                        double velocity, uint64_t now, double scale)
{
    if (axis->sign * (position - axis->extreme) > 0.0) axis->extreme = position;
    if (fabs(velocity) < 1400.0 * scale) return 0;
    const int sign = velocity > 0 ? 1 : -1;
    if (!axis->sign) {
        axis->sign = sign;
        axis->pivot = axis->extreme = position;
        return 0;
    }
    if (axis->sign == sign) return 0;

    const double travelled = fabs(axis->extreme - axis->pivot);
    axis->pivot = axis->extreme;
    axis->extreme = position;
    axis->sign = sign;
    if (travelled < 60.0 * scale) {
        axis->count = 0;
        return 0;
    }
    if (axis->count && now - axis->turns[axis->count - 1] > BROOK_MOTION_WINDOW_NS)
        axis->count = 0;
    if (axis->count == 3) {
        axis->turns[0] = axis->turns[1];
        axis->turns[1] = axis->turns[2];
        axis->count = 2;
    }
    axis->turns[axis->count++] = now;
    return axis->count == 3 && now - axis->turns[0] <= BROOK_MOTION_WINDOW_NS;
}

/* Coordinates and results are screen pixels, y positive down. The caller
 * supplies the head scale, a grip multiplier, and playback-independent time. */
static inline struct BrookMotionResult brook_motion_sample(struct BrookMotionGesture *motion,
    double x, double y, uint64_t now, double scale, double grip)
{
    struct BrookMotionResult result = {0, 0, 0, 0};
    scale = scale < 0.5 ? 0.5 : scale > 1.5 ? 1.5 : scale;
    grip = grip > 0.0 ? grip : 1.0;
    if (!motion->initialized || now < motion->sampled_ns ||
        now - motion->sampled_ns > BROOK_MOTION_WINDOW_NS) {
        memset(motion, 0, sizeof(*motion));
        motion->initialized = 1;
        motion->position[0] = x;
        motion->position[1] = y;
        motion->sampled_ns = now;
        return result;
    }
    const double dt = (double)(now - motion->sampled_ns) * 1e-9;
    if (!dt) return result;
    const double weight = -expm1(-dt / 0.04);
    const double positions[] = {x, y};
    double acceleration[2];
    int reversed[2];
    for (unsigned i = 0; i < 2; ++i) {
        const double old = motion->velocity[i];
        const double next = old + ((positions[i] - motion->position[i]) / dt - old) * weight;
        acceleration[i] = (next - old) / dt;
        motion->velocity[i] = next;
        motion->position[i] = positions[i];
        reversed[i] = brook_motion_reversal(&motion->axis[i], positions[i], next, now, scale);
    }
    motion->sampled_ns = now;
    result.vx = motion->velocity[0];
    result.vy = motion->velocity[1];
    const unsigned dominant = fabs(result.vy) > fabs(result.vx);
    if (reversed[dominant]) {
        result.shake = 1;
        motion->axis[0].count = motion->axis[1].count = 0;
    } else if (!motion->jolted || now - motion->jolted_ns >= BROOK_MOTION_JOLT_NS) {
        const double a = hypot(acceleration[0], acceleration[1]) / (scale * grip);
        if (acceleration[1] >= 9000.0 * scale * grip) result.shed = 0.5;
        else if (a > 6000.0) result.shed = 0.35 * fmin(1.0, (a - 6000.0) / 24000.0);
        if (result.shed > 0.0) {
            motion->jolted = 1;
            motion->jolted_ns = now;
        }
    }
    return result;
}
