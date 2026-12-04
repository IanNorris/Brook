#pragma once

#include <stdint.h>

namespace brook {
enum class NvGlassRefusal : uint8_t {
    None, Geometry, SourceLinear, SourceModifier, HeadFailed, HeadOff,
    PresenterOff, HeadUnmapped, CeUnavailable, CeStopping, CeVerification,
    CeQuarantined, Owner, Generation, OutputUnrouted, NoOutput,
    FullscreenMultiple, FullscreenHead, FullscreenDimensions, FullscreenWindow,
    FullscreenPrivacy, FullscreenOverlap, FullscreenSibling, SlotBusy, Count
};
enum class NvGlassStage : uint8_t { Present, Tick, AfterCe, Attach, Scene, Count };

// Reason precedence matters: quarantine and failed-head details survive the
// secondary effects of disabling a presenter or removing its CE pointer.
constexpr NvGlassRefusal NvGlassHeadRefusal(bool failed, bool live, bool active, bool mapped,
                                          bool ce, bool stopping, bool verifyOff, bool quarantined)
{
    if (failed) return NvGlassRefusal::HeadFailed;
    if (!live) return NvGlassRefusal::HeadOff;
    if (!active) return NvGlassRefusal::PresenterOff;
    if (!mapped) return NvGlassRefusal::HeadUnmapped;
    if (quarantined) return NvGlassRefusal::CeQuarantined;
    if (verifyOff) return NvGlassRefusal::CeVerification;
    if (stopping) return NvGlassRefusal::CeStopping;
    if (!ce) return NvGlassRefusal::CeUnavailable;
    return NvGlassRefusal::None;
}

constexpr uint32_t NvGlassRequiredHeads(uint32_t enabled, uint32_t blanked)
{
    return enabled & ~blanked;
}

constexpr bool NvGlassHeadsCovered(uint32_t required, uint32_t ready)
{
    return required && (required & ready) == required;
}

constexpr bool NvGlassCanLog(uint64_t last, uint64_t now, uint64_t interval)
{
    return !last || (now >= last && now - last >= interval);
}
}
