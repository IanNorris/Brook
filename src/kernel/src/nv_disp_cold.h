#pragma once
// The no-GOP trial supports just the two fixed DP routes on the qualified
// TU104. Its mode is HeadMode{} (3840x2160, CVT-RB, 533.25 MHz, RGB 8 bpc).
// Never pick that timing solely because a DP sink is present.
#include "nv_dp_edid.h"
#include "nv_disp_runner.h"
#include "nv_disp_head.h"

namespace brook::nvdisp {

// Reserve slot 0 for firmware. Slots 1..6 fit below the instance block
// in the 256 MiB aperture excluded from the DRM heap. RM must independently
// report the entire range as client VRAM before either plan can run.
constexpr uint64_t kColdStart = 34ull << 20;
constexpr uint64_t kColdEnd = 256ull << 20;

inline Config ColdWindowConfig()
{
    Config c = GopFlipConfig(3840, 2160, 16384, c57e::FORMAT_A8R8G8B8, kColdEnd);
    for (auto& s : c.surf) s.vram += kColdStart;
    c.coldWindow = true;
    c.gopHandle = false;
    c.gop.winIso = kHandleIsoPitch;
    c.gop.winOffset = kColdStart >> 8;
    // No firmware window to clone. Use the active RGB window's known
    // composition/scaler and identity matrices (058a8cd8 ARM window 0).
    // LUTs, semaphores and extra planes stay unbound.
    for (uint32_t i = 0; i < kReplayCount; ++i) {
        switch (kReplayMthds[i]) {
        case 0x2a8: c.replayVal[i] = 0x11; break;
        case 0x2ec: c.replayVal[i] = 0x10000; break;
        case 0x2f4: c.replayVal[i] = 1; break;
        case 0x400: case 0x414: case 0x428: c.replayVal[i] = 0xfffc; break;
        case 0x460: case 0x474: case 0x488:
        case 0x5a0: case 0x5b4: case 0x5c8: c.replayVal[i] = 0x10000; break;
        case 0x500: c.replayVal[i] = 1; break;
        case 0x508: c.replayVal[i] = 0x08000000; break;
        case 0x50c: case 0x514: case 0x51c: c.replayVal[i] = 0x00100100; break;
        case 0x510: c.replayVal[i] = 0x30001000; break;
        case 0x518: c.replayVal[i] = 0x3800; break;
        case 0x5d0: c.replayVal[i] = 0x3c000000; break;
        }
    }
    return c;
}

inline HeadConfig ColdPrimaryConfig(const Config& base)
{
    HeadConfig c{};
    c.base = base;
    c.coldPrimary = true;
    c.head = c.window = 0;
    c.sor = 1;
    c.windowFmtUsage = base.gop.coreFmtUsage;
    c.windowUsage = base.gop.coreUsage;
    return c;
}

inline bool ColdNativeMode(const uint8_t (&base)[128])
{
    if (!DpEdidBlockValid(base, true) || !(base[20] & 0x80)) return false;
    // Preferred detailed timing. 4000 x 2222 total, 48/32 and 3/5
    // front porch/sync widths, progressive, digital separate +H/-V.
    const uint8_t* d = base + 54;
    constexpr uint8_t timing[] = {
        0x4d,0xd0, 0x00,0xa0,0xf0, 0x70,0x3e,0x80, 0x30,0x20,0x35,0x00
    };
    for (unsigned i = 0; i < sizeof(timing); ++i)
        if (d[i] != timing[i]) return false;
    return !d[15] && !d[16] && d[17] == 0x1a;
}

inline bool ColdLinkCapable(const uint8_t (&caps)[4])
{
    return caps[0] >= 0x12 && (caps[1] == 0x14 || caps[1] == 0x1e) &&
           (caps[2] & 0xdf) == 0xc4; // HBR2 x4, TPS3, enhanced framing
}

// The cold worker polls at 500 ms while the computer remains usable.
// An absent, slow or changing sink never spends the modeset attempt.
// Never replay a partially executed plan automatically.
struct ColdAdmission {
    uint64_t previous = 0;
    bool attempted = false;
    bool Ready(bool present, uint64_t hash)
    {
        if (attempted) return false;
        if (!present || !hash) { previous = 0; return false; }
        if (previous != hash) { previous = hash; return false; }
        attempted = true;
        return true;
    }
};

} // namespace brook::nvdisp
