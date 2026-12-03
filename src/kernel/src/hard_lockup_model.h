#pragma once

#include <stdint.h>

namespace brook::hardlockup {

inline constexpr uint8_t FixedCounter = 2; // architected unhalted reference cycles
inline constexpr uint64_t FixedEnable = uint64_t{1} << (32 + FixedCounter);
inline constexpr uint64_t FixedControl = uint64_t{0xb} << (4 * FixedCounter);
inline constexpr uint32_t ApicMask = 1u << 16;
inline constexpr uint32_t ApicNmi = 4u << 8;
inline constexpr uint8_t StaleSamples = 3;
inline constexpr uint32_t MaxFrames = 12;

inline constexpr bool CanClaim(uint8_t version, uint8_t counters, uint8_t width,
                               uint8_t maxLvt, bool nativeIntel, uint64_t cycles,
                               uint64_t global, uint64_t fixed, uint64_t overflow,
                               uint32_t lvt)
{
    return nativeIntel && version >= 2 && counters > FixedCounter &&
        width >= 32 && width <= 63 && cycles >= 1000000 && cycles < (uint64_t{1} << (width - 1)) &&
        maxLvt >= 4 && (lvt & ApicMask) && !global && !fixed && !(overflow & FixedEnable);
}

inline constexpr uint64_t ReloadValue(uint8_t width, uint64_t cycles)
{
    return (uint64_t{1} << width) - cycles;
}

struct Heartbeat {
    uint64_t latched = 0;
    uint8_t stale = 0;

    bool Observe(uint64_t current)
    {
        if (current != latched) {
            latched = current;
            stale = 0;
            return false;
        }
        if (stale >= StaleSamples) return false;
        return ++stale == StaleSamples;
    }
};

inline constexpr bool FrameInsideStack(uint64_t rbp, uint64_t rsp, uint64_t base, uint64_t top)
{
    constexpr uint64_t kernelBase = 0xffff800000000000ull;
    return base >= kernelBase && top >= base && top - base >= 16 &&
        rsp >= base && rsp < top && rbp >= rsp && rbp <= top - 16 &&
        ((rbp ^ rsp) >> 12) == 0 && (rbp & 4095) <= 4080 && !(rbp & 7);
}

} // namespace brook::hardlockup
