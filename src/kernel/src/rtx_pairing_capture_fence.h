#pragma once

#include <stdint.h>

namespace brook {

// A scene lease may use the visible generation only with a verified
// scanout source. It never authorizes raw, overlay, or fallback pixels.
struct RtxPairingSceneCapture {
    uint64_t generation=0;
    bool exact=false;
};

class RtxPairingCaptureFence {
    // A candidate must start with a complete, stable output mask. If an
    // output disappears before clean retirement, exports remain denied.
    static constexpr uint64_t HeadMask = 3;
    static constexpr uint64_t Visible = 4;
    static constexpr uint64_t PhaseMask = HeadMask | Visible;
    static constexpr unsigned Shift = 3;
    uint64_t state_ = 0;

    uint64_t State() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }

public:
    uint64_t BeginAt(uint32_t heads,uint64_t epoch)
    {
        if(!heads || (heads & ~HeadMask) || epoch>=(~uint64_t{0} >> Shift))return 0;
        uint64_t before=epoch << Shift;
        const uint64_t next=((epoch+1) << Shift) | Visible | heads;
        return __atomic_compare_exchange_n(&state_, &before, next, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? epoch+1 : 0;
    }

    uint64_t Begin(uint32_t heads)
    {
        return BeginAt(heads,State() >> Shift);
    }

    bool Dismiss(uint64_t epoch)
    {
        uint64_t before = State();
        if (!epoch || (before >> Shift) != epoch || !(before & Visible)) return false;
        return __atomic_compare_exchange_n(&state_, &before, before & ~Visible, false,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    // Only a completed clean present plus retirement of any other copy of the
    // protected frame can acknowledge a head. A pending submit is insufficient.
    bool RetireHead(uint64_t epoch, unsigned head)
    {
        if (!epoch || head >= 2) return false;
        const uint64_t bit = uint64_t{1} << head;
        uint64_t before = State();
        while ((before >> Shift) == epoch && !(before & Visible) && (before & bit)) {
            if (__atomic_compare_exchange_n(&state_, &before, before & ~bit, false,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return true;
        }
        return false;
    }

    bool Holds(uint64_t epoch,bool visible) const
    {
        const uint64_t snapshot=State();
        return epoch && (snapshot >> Shift)==epoch && (snapshot & HeadMask) &&
               bool(snapshot & Visible)==visible;
    }

    uint64_t Epoch() const { return State() >> Shift; }

    bool TryStamp(uint64_t& epoch) const
    {
        const uint64_t snapshot = State();
        if (snapshot & PhaseMask) return false;
        epoch = snapshot >> Shift;
        return true;
    }

    bool TryScene(RtxPairingSceneCapture& capture,bool exactAllowed) const
    {
        const uint64_t snapshot=State();
        const bool exact=(snapshot & Visible)!=0;
        if ((snapshot & PhaseMask) && (!exact || !exactAllowed)) return false;
        capture={snapshot >> Shift,exact};
        return true;
    }

    bool SceneCurrent(const RtxPairingSceneCapture& capture) const
    {
        return capture.exact ? Holds(capture.generation,true) : CanExport(capture.generation);
    }

    bool CanExport(uint64_t epoch) const
    {
        const uint64_t snapshot = State();
        return !(snapshot & PhaseMask) && (snapshot >> Shift) == epoch;
    }
};

#if defined(BROOK_RTX_PAIRING_RUNTIME)
inline RtxPairingCaptureFence g_rtxPairingCaptureFence;
#endif

inline bool RtxPairingCaptureTryStamp(uint64_t& epoch)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    return g_rtxPairingCaptureFence.TryStamp(epoch);
#else
    epoch = 0;
    return true;
#endif
}

inline bool RtxPairingCaptureCanExport(uint64_t epoch)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    return g_rtxPairingCaptureFence.CanExport(epoch);
#else
    (void)epoch;
    return true;
#endif
}

inline bool RtxPairingCaptureTryScene(RtxPairingSceneCapture& capture,bool exactAllowed)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    return g_rtxPairingCaptureFence.TryScene(capture,exactAllowed);
#else
    (void)exactAllowed;
    capture={};
    return true;
#endif
}

inline bool RtxPairingCaptureSceneCurrent(const RtxPairingSceneCapture& capture)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    return g_rtxPairingCaptureFence.SceneCurrent(capture);
#else
    return !capture.exact;
#endif
}

} // namespace brook
