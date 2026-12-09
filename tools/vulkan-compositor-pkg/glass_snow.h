#pragma once

#include "brook_weather_preferences.h"
#include "desktop_layers_abi.h"
#include <math.h>
#include <stdint.h>

enum {
    GLASS_SNOW_LAYERS = 3, GLASS_SNOW_MAX_FLAKES = 512,
    GLASS_SNOW_MAX_LEDGES = 64, GLASS_SNOW_MAX_SAMPLES = 512
};
#define GLASS_SNOW_FRAME_NS 33333334ull
#define GLASS_SNOW_DEPOSIT_NS 500000000ull
#define GLASS_SNOW_AIR_FADE_NS 2000000000ull
#define GLASS_SNOW_CAP_FADE_NS 4000000000ull
#define GLASS_SNOW_SHEAR_NS 300000000ull
#define GLASS_SNOW_MAXIMISE_NS 200000000ull
#define GLASS_SNOW_MINIMISE_NS 150000000ull
#define GLASS_SNOW_STILL_NS 500000000ull

struct GlassSnowRect { int32_t x0, y0, x1, y1; };

struct GlassSnowLayer {
    double size_min, size_max, alpha, softness;
    double speed, sway, period_min, period_max, parallax;
    unsigned count;
};

/* Look pass (9 Dec, preview at 4K): mid/near diameters 1.4x, far at least
 * 3 px, a little more alpha and ~18% more flakes so the air reads on the
 * dark foreground without becoming a blizzard. Speeds are unchanged. */
static const struct GlassSnowLayer glass_snow_layers[GLASS_SNOW_LAYERS] = {
    {3, 4, 0.42, 1, 50, 8, 5, 8, 0.5, 150},
    {5.5, 8.5, 0.70, 1.75, 90, 16, 4, 6, 1, 85},
    {12.5, 18, 0.50, 5, 150, 28, 3, 5, 1.6, 24}
};

static inline double glass_snow_scale(unsigned head_height)
{
    return fmin(1.5, fmax(0.5, head_height / 2160.0));
}

static inline uint32_t glass_snow_hash(uint32_t seed)
{
    seed ^= seed >> 16;
    seed *= 0x7feb352du;
    seed ^= seed >> 15;
    seed *= 0x846ca68bu;
    return seed ^ (seed >> 16);
}

static inline double glass_snow_unit(uint32_t seed)
{
    return glass_snow_hash(seed) * (1.0 / 4294967296.0);
}

static inline unsigned glass_snow_counts(unsigned width, unsigned height, unsigned amount,
                                         int lite, unsigned counts[GLASS_SNOW_LAYERS])
{
    double factor = ((double)width * height / (3840.0 * 2160.0)) * fmin(200, amount) / 100;
    if (lite) factor *= 0.5;
    const unsigned nominal = lite ? 235 : 259; /* far + mid (+ near) at 100% */
    factor = fmin(factor, (double)GLASS_SNOW_MAX_FLAKES / nominal);
    unsigned count = 0;
    for (unsigned i = 0; i < GLASS_SNOW_LAYERS; ++i) {
        counts[i] = lite && i == 2 ? 0 : (unsigned)floor(glass_snow_layers[i].count * factor + 0.5);
        if (counts[i] > GLASS_SNOW_MAX_FLAKES - count) counts[i] = GLASS_SNOW_MAX_FLAKES - count;
        count += counts[i];
    }
    return count;
}

struct GlassSnowShower {
    double remaining, density;
    uint32_t seed;
    enum BrookSnowFall mode;
    int falling, initialized;
};

static inline double glass_snow_shower_interval(uint32_t seed, int falling)
{
    return (falling ? 240.0 : 360.0) * (1.0 + glass_snow_unit(seed));
}

/* A suspended head supplies no elapsed time. Consume phase boundaries in
 * order so a long inactive frame does not bias a shower or its density ramp. */
static inline void glass_snow_shower_step(struct GlassSnowShower *state, double seconds,
    enum BrookSnowFall mode, unsigned amount, int active)
{
    if (!active || !(seconds >= 0.0) || !isfinite(seconds)) return;
    if (!state->initialized || state->mode != mode) {
        state->initialized = state->falling = 1;
        state->mode = mode;
        state->remaining = glass_snow_shower_interval(state->seed, 1);
    }
    const double amount_scale = fmin(200, amount) / 100;
    while (seconds > 0.0) {
        const double step = mode == BROOK_SNOW_STEADY ? seconds : fmin(seconds, state->remaining);
        const double target = state->falling ? amount_scale : 0;
        state->density += (target - state->density) * -expm1(-step / 6.0);
        seconds -= step;
        if (mode == BROOK_SNOW_STEADY) break;
        state->remaining -= step;
        if (state->remaining <= 0) {
            state->falling = !state->falling;
            state->seed += 0x9e3779b9u;
            state->remaining = glass_snow_shower_interval(state->seed, state->falling);
        }
    }
    if ((!state->falling || !amount) && state->density < 0.01) state->density = 0;
}

struct GlassSnowTransition {
    double air_alpha, cap_alpha;
    int allow_rain, changing;
};

/* elapsed counts only active, unpaused time since leaving Snow. Rain
 * waits for the last cap; do not schedule extra clearing frames when the
 * caller has already published the zero endpoint. */
static inline struct GlassSnowTransition glass_snow_switch_away(enum BrookWeatherKind target,
                                                                uint64_t elapsed)
{
    const struct GlassSnowTransition state = {
        1 - fmin(1, (double)elapsed / GLASS_SNOW_AIR_FADE_NS),
        1 - fmin(1, (double)elapsed / GLASS_SNOW_CAP_FADE_NS),
        target == BROOK_WEATHER_RAIN && elapsed >= GLASS_SNOW_CAP_FADE_NS,
        elapsed < GLASS_SNOW_CAP_FADE_NS
    };
    return state;
}

struct GlassSnowHead {
    double fall[GLASS_SNOW_LAYERS], drift[GLASS_SNOW_LAYERS];
    uint32_t seed;
};

static inline double glass_snow_wind(double weather_seconds, uint32_t shared_seed)
{
    const double tau = 6.2831853071795864769;
    const double wander = 25 * sin(tau * (weather_seconds / 40 + glass_snow_unit(shared_seed)));
    const double cycle = floor(weather_seconds / 120);
    const uint32_t seed = shared_seed ^ (uint32_t)fmod(cycle, 4294967296.0);
    // A bounded random start in each 120-second cycle leaves at least
    // 90 seconds between starts, even across the cycle boundary.
    const double onset = 30 * glass_snow_unit(seed + 19);
    const double gust = weather_seconds - cycle * 120 - onset;
    return gust > 0 && gust < 3 ?
        wander + (glass_snow_unit(seed + 41) < 0.5 ? -60 : 60) * sin(tau * gust / 6) : wander;
}

static inline double glass_snow_wrap(double value, double span)
{
    const double wrapped = fmod(value, span);
    return wrapped < 0 ? wrapped + span : wrapped;
}

/* Advance integrated offsets rather than rescaling absolute time. Heads
 * share a wind sample but keep their own clock, origin seed and layout. */
static inline void glass_snow_head_step(struct GlassSnowHead *head, double seconds, double speed,
    double wind, unsigned width, unsigned height, int active)
{
    if (!active || !(seconds > 0) || !width || !height) return;
    const double scale = glass_snow_scale(height);
    const double dt = scale * seconds * speed;
    for (unsigned i = 0; i < GLASS_SNOW_LAYERS; ++i) {
        head->fall[i] = glass_snow_wrap(head->fall[i] + glass_snow_layers[i].speed * dt,
                                       100 * (height + 32 * scale));
        head->drift[i] = glass_snow_wrap(head->drift[i] + glass_snow_layers[i].parallax * wind * dt, width);
    }
}

struct GlassSnowLedge {
    int32_t x, top;
    unsigned width, samples;
    double scale, room, radius;
};

struct GlassSnowRow {
    uint16_t height[GLASS_SNOW_MAX_SAMPLES]; /* Q8.8 physical pixels */
    uint8_t texels[GLASS_SNOW_MAX_SAMPLES];  /* R8 in quarter pixels */
};

static inline int glass_snow_ledge_kind(unsigned kind)
{
    return kind == BROOK_DESKTOP_SURFACE_FRAME || kind == BROOK_DESKTOP_SURFACE_CAPTION_BLOCK ||
        kind == BROOK_DESKTOP_SURFACE_TASKBAR || kind == BROOK_DESKTOP_SURFACE_DOCK;
}

static inline int glass_snow_ledge_geometry(struct GlassSnowLedge *ledge, unsigned kind,
    int32_t x, int32_t top, unsigned width, double room, double radius, double scale)
{
    if (!glass_snow_ledge_kind(kind) || width < 120 * scale || room < 8 * scale) return 0;
    unsigned intervals = (unsigned)ceil(width / (8 * scale));
    if (intervals >= GLASS_SNOW_MAX_SAMPLES) intervals = GLASS_SNOW_MAX_SAMPLES - 1;
    const struct GlassSnowLedge next = {x, top, width, intervals + 1, scale, room, radius};
    *ledge = next;
    return 1;
}

/* Window ledges may span outputs. Clip this screen-space strip to each head
 * later, so geometry and height stay continuous across output boundaries. */
static inline struct GlassSnowRect glass_snow_strip(const struct GlassSnowLedge *ledge)
{
    const struct GlassSnowRect strip = {ledge->x, ledge->top - (int32_t)ceil(30 * ledge->scale),
        ledge->x + (int32_t)ledge->width, ledge->top + (int32_t)ceil(5 * ledge->scale)};
    return strip;
}

static inline int glass_snow_clip_rect(struct GlassSnowRect *rect, const struct GlassSnowRect *head)
{
    if (rect->x0 < head->x0) rect->x0 = head->x0;
    if (rect->y0 < head->y0) rect->y0 = head->y0;
    if (rect->x1 > head->x1) rect->x1 = head->x1;
    if (rect->y1 > head->y1) rect->y1 = head->y1;
    return rect->x0 < rect->x1 && rect->y0 < rect->y1;
}

/* Preserve both strips on window moves, removals or ledge replacement.
 * A visible unchanged strip emits no damage during clear or idle. */
static inline unsigned glass_snow_cap_damage(const struct GlassSnowLedge *old, const struct GlassSnowLedge *next,
    const struct GlassSnowRect *head, int paused, int row_changed, struct GlassSnowRect damage[2])
{
    if (paused || (!old && !next)) return 0;
    if (old && next && old->x == next->x && old->top == next->top &&
        old->width == next->width && old->scale == next->scale) {
        if (!row_changed) return 0;
        damage[0] = glass_snow_strip(next);
        return glass_snow_clip_rect(&damage[0], head);
    }
    unsigned count = 0;
    if (old) {
        damage[count] = glass_snow_strip(old);
        count += glass_snow_clip_rect(&damage[count], head);
    }
    if (next) {
        damage[count] = glass_snow_strip(next);
        count += glass_snow_clip_rect(&damage[count], head);
    }
    return count;
}

static inline double glass_snow_sample_x(const struct GlassSnowLedge *ledge, unsigned index)
{
    return (double)index * ledge->width / (ledge->samples - 1);
}

static inline int glass_snow_sheltered(const struct GlassSnowLedge *ledge, unsigned index,
                                       const struct GlassSnowRect *higher, unsigned count)
{
    const double x = ledge->x + glass_snow_sample_x(ledge, index);
    for (unsigned i = 0; i < count; ++i)
        if (x >= higher[i].x0 && x < higher[i].x1 && higher[i].y0 < ledge->top &&
            higher[i].y1 > ledge->top - 48 * ledge->scale) return 1;
    return 0;
}

static inline double glass_snow_max_height(const struct GlassSnowLedge *ledge, unsigned index, uint32_t seed)
{
    const double x = glass_snow_sample_x(ledge, index);
    const double taper = fmin(1.0, fmin(x, ledge->width - x) / fmax(ledge->radius, 20 * ledge->scale));
    const double wavelength = (150 + 250 * glass_snow_unit(seed)) * ledge->scale;
    const double hummock = 0.85 + 0.15 * cos(6.283185307179586 * (x / wavelength + glass_snow_unit(seed + 1)));
    return fmin(ledge->room, 28 * ledge->scale * hummock * taper);
}

static inline void glass_snow_flow(struct GlassSnowRow *row, const uint16_t *capacity,
                                    unsigned from, unsigned to, int slope)
{
    const int difference = row->height[from] - row->height[to];
    const int room = capacity[to] - row->height[to];
    if (difference <= slope || room <= 0) return;
    const int excess = (difference - slope + 1) / 2;
    const uint16_t flow = (uint16_t)(excess < room ? excess : room);
    row->height[from] -= flow;
    row->height[to] += flow;
}

static inline void glass_snow_repose(struct GlassSnowRow *row, const struct GlassSnowLedge *ledge,
                                     const uint16_t *capacity)
{
    const unsigned n = ledge->samples;
    const int limit = (int)(3 * ledge->scale * 256);
    if (capacity) {
        for (unsigned i = 1; i + 2 < n; ++i) glass_snow_flow(row, capacity, i, i+1, limit);
        for (unsigned i = n-2; i > 1; --i) glass_snow_flow(row, capacity, i, i-1, limit);
    }
    /* The zero-height ends are fixed. Clamp excess at either boundary so
     * the result always meets the repose limit after an abrupt edit. */
    for (unsigned i = 1; i < n; ++i)
        if (row->height[i] > row->height[i-1] + limit) row->height[i] = (uint16_t)(row->height[i-1] + limit);
    for (unsigned i = n-1; i > 0; --i)
        if (row->height[i-1] > row->height[i] + limit) row->height[i-1] = (uint16_t)(row->height[i] + limit);
}

static inline int glass_snow_publish_row(struct GlassSnowRow *row, unsigned count, unsigned threshold)
{
    int changed = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned q = (row->height[i] + 32u) / 64u;
        const unsigned old = row->texels[i];
        if (q != old && (q == 0 || (q > old ? q - old : old - q) >= threshold)) changed = 1;
    }
    if (changed) for (unsigned i = 0; i < count; ++i) row->texels[i] = (uint8_t)((row->height[i] + 32u) / 64u);
    return changed;
}

/* sheltered, if supplied, is one previously evaluated higher-window bit
 * per sample. Use the 2 Hz interval while falling and accumulated clear
 * time on an existing/lazy melt wake. Heights keep sub-texel precision. */
static inline int glass_snow_row_step(struct GlassSnowRow *row, const struct GlassSnowLedge *ledge,
    const uint8_t *sheltered, uint32_t seed, uint32_t step, double seconds, unsigned amount, int falling)
{
    if (!(seconds > 0) || !isfinite(seconds) || ledge->samples < 2) return 0;
    if (!falling) {
        const double melt = exp(-seconds / 2700.0);
        for (unsigned i = 0; i < ledge->samples; ++i)
            row->height[i] = (uint16_t)floor(row->height[i] * melt + 0.5);
    } else {
        const double deposit = seconds * fmin(200, amount) / 24000.0;
        const double spacing = ledge->width / (double)(ledge->samples - 1);
        const double wavelength = (150 + 250 * glass_snow_unit(seed)) * ledge->scale;
        const double phase = 6.283185307179586 * glass_snow_unit(seed + 1);
        const double advance = 6.283185307179586 * spacing / wavelength;
        const double turnCos = cos(advance), turnSin = sin(advance);
        double waveCos = cos(phase), waveSin = sin(phase);
        uint16_t capacity[GLASS_SNOW_MAX_SAMPLES];
        for (unsigned i = 0; i < ledge->samples; ++i) {
            const double x = spacing * i;
            const double taper = fmin(1.0, fmax(0.0, fmin(x, ledge->width - x)) /
                                      fmax(ledge->radius, 20 * ledge->scale));
            const double hummock = 0.85 + 0.15 * waveCos;
            const double limit = 256 * fmin(ledge->room, 28 * ledge->scale * hummock * taper);
            const double nextCos = waveCos * turnCos - waveSin * turnSin;
            waveSin = waveSin * turnCos + waveCos * turnSin;
            waveCos = nextCos;
            double value = fmin(row->height[i], limit);
            const int exposed = !sheltered || !sheltered[i];
            if (exposed && value < limit) {
                const double noise = 0.7 + 0.6 * glass_snow_unit(seed + step * 131u + i * 977u);
                const double dose = deposit * noise;
                const double growth = dose <= 0.01 ? dose * (1 - dose / 2) : -expm1(-dose);
                value += (limit - value) * growth;
            }
            row->height[i] = (uint16_t)floor(value + 0.5);
            capacity[i] = exposed ? (uint16_t)floor(limit + 0.5) : row->height[i];
        }
        glass_snow_repose(row, ledge, capacity);
    }
    return glass_snow_publish_row(row, ledge->samples, falling ? 1 :
                                  (unsigned)ceil(4 * ledge->scale));
}

static inline int glass_snow_row_prefill(struct GlassSnowRow *row, const struct GlassSnowLedge *ledge,
                                         uint32_t seed, double fraction)
{
    if (ledge->samples < 2) return 0;
    fraction = fmin(1, fmax(0, fraction));
    for (unsigned i = 0; i < ledge->samples; ++i)
        row->height[i] = (uint16_t)floor(256 * fraction * glass_snow_max_height(ledge, i, seed) + 0.5);
    glass_snow_repose(row, ledge, NULL);
    return glass_snow_publish_row(row, ledge->samples, 1);
}

static inline int glass_snow_row_shed(struct GlassSnowRow *row, const struct GlassSnowLedge *ledge,
                                      double fraction, double *removed_area)
{
    if (ledge->samples < 2) {
        if (removed_area) *removed_area = 0;
        return 0;
    }
    double removed = 0;
    fraction = fmin(1, fmax(0, fraction));
    for (unsigned i = 0; i < ledge->samples; ++i) {
        const unsigned cut = (unsigned)floor(row->height[i] * fraction + 0.5);
        row->height[i] -= (uint16_t)cut;
        removed += cut / 256.0;
    }
    if (removed_area) *removed_area = removed * ledge->width / (ledge->samples - 1);
    return glass_snow_publish_row(row, ledge->samples, 1);
}

/* Convert successive positions in the 300 ms shake interval into the
 * fraction of the remaining cap to shed on this frame. */
static inline double glass_snow_shake_fraction(uint64_t previous, uint64_t elapsed)
{
    if (elapsed <= previous || previous >= GLASS_SNOW_SHEAR_NS) return 0;
    if (elapsed >= GLASS_SNOW_SHEAR_NS) return 1;
    return (double)(elapsed - previous) / (GLASS_SNOW_SHEAR_NS - previous);
}

/* Build into a distinct empty row. A simple move keeps the same row; only a
 * resize reprojects the retained samples at the same screen-space x. */
static inline double glass_snow_row_resize(struct GlassSnowRow *next, const struct GlassSnowRow *previous,
    const struct GlassSnowLedge *old, const struct GlassSnowLedge *ledge)
{
    if (old->samples < 2 || ledge->samples < 2) return 0;
    double removed = 0;
    for (unsigned i = 0; i < old->samples; ++i) {
        const double x = old->x + glass_snow_sample_x(old, i);
        if (x <= ledge->x || x >= ledge->x + (double)ledge->width) removed += previous->height[i] / 256.0;
    }
    for (unsigned i = 1; i + 1 < ledge->samples; ++i) {
        const double x = ledge->x + glass_snow_sample_x(ledge, i) - old->x;
        if (x <= 0 || x >= old->width) continue;
        const double coordinate = x * (old->samples - 1) / old->width;
        const unsigned a = (unsigned)coordinate;
        if (a + 1 >= old->samples) continue;
        const double fraction = coordinate - a;
        const double value = previous->height[a] * (1 - fraction) + previous->height[a+1] * fraction;
        next->height[i] = (uint16_t)fmin(value, 256 * fmin(ledge->room, 28 * ledge->scale));
    }
    glass_snow_repose(next, ledge, NULL);
    glass_snow_publish_row(next, ledge->samples, 1);
    return removed * old->width / (old->samples - 1);
}

static inline int glass_snow_air_damage(const struct GlassSnowShower *state, int paused,
                                        unsigned visible_wallpaper, uint64_t now, uint64_t previous, int lite)
{
    return !paused && visible_wallpaper > 0 && state->density > 0 &&
        now >= previous && now - previous >= (lite ? 50000000ull : GLASS_SNOW_FRAME_NS);
}
