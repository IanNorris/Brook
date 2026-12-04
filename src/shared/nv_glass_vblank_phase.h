#pragma once
#include "gpu_output_abi.h"

enum { BROOK_NV_VBLANK_MAX_AGE_US = 250000 };

static inline int BrookNvVblankPhase(struct BrookGpuNvVblankPhase *out, uint64_t observedUs,
                                     uint32_t periodUs, uint32_t line,
                                     uint32_t totalLines, uint32_t blankStart)
{
    if (!observedUs || periodUs < 4000 || periodUs > 50000 ||
        !totalLines || line >= totalLines || blankStart >= totalLines)
        return 0;
    const uint32_t sinceBlank = line >= blankStart ? line - blankStart :
        totalLines - blankStart + line;
    const uint64_t phaseDelay = (uint64_t)sinceBlank * periodUs / totalLines;
    if (phaseDelay >= observedUs) return 0;
    out->observedUs = observedUs;
    out->phaseUs = observedUs - phaseDelay;
    out->periodUs = periodUs;
    out->reserved = 0;
    return 1;
}

/* Use a fresh measured phase, skipping missed periods. A small phase
 * correction cannot schedule twice for the same refresh. */
static inline int BrookNvVblankDelayAfterMs(const struct BrookGpuNvVblankPhase *phase,
                                            uint64_t *deadlineUs, uint64_t nowUs,
                                            uint64_t notBeforeUs)
{
    const uint64_t period = phase->periodUs;
    if (phase->reserved || period < 4000 || period > 50000 ||
        !phase->phaseUs || phase->phaseUs > phase->observedUs ||
        phase->observedUs > nowUs || nowUs - phase->observedUs > BROOK_NV_VBLANK_MAX_AGE_US)
        return 0;
    uint64_t after = nowUs;
    if (*deadlineUs && *deadlineUs <= nowUs && nowUs - *deadlineUs < period / 2)
        after = *deadlineUs + period / 2;
    if (notBeforeUs > after) after = notBeforeUs;
    const uint64_t since = after - phase->phaseUs;
    const uint64_t next = after + period - since % period;
    *deadlineUs = next;
    return (int)((next - nowUs + 999) / 1000);
}

static inline int BrookNvVblankDelayMs(const struct BrookGpuNvVblankPhase *phase,
                                      uint64_t *deadlineUs, uint64_t nowUs)
{
    return BrookNvVblankDelayAfterMs(phase, deadlineUs, nowUs, nowUs);
}
