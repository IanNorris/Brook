#pragma once
#include <stdint.h>

namespace brook::nvdisp {

// SOR training pattern selectors. Each active lane uses the low five bits
// of one byte. The high bits are separate controls and survive masked writes.
inline constexpr uint32_t DpSourcePatternMask = 0x1f1f1f1fu;
inline constexpr uint32_t DpSourcePatternVideo = 0x10101010u;
inline constexpr uint32_t DpSourcePatternTps1 = 0x01010101u;

inline constexpr uint32_t DpSourcePatternRegister(unsigned sor, unsigned link)
{
    return ((link & 1) ? 0x61c110u : 0x61c12cu) + sor * 0x800;
}

inline bool DpSourcePatternIs(uint32_t reg, uint32_t pattern, unsigned lanes)
{
    if (lanes != 1 && lanes != 2 && lanes != 4) return false;
    const uint32_t mask = DpSourcePatternMask & (0xffffffffu >> ((4 - lanes) * 8));
    return (reg & mask) == (pattern & mask);
}

} // namespace brook::nvdisp
