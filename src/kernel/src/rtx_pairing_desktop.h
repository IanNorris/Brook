#pragma once

#include "rtx_pairing_capture_fence.h"
#include "rtx_pairing_native.h"
#include "rtx_pairing_raster.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
struct RtxPairingDesktopLayout {
    uint64_t owner=0, scene=0, route[2]{};
    NvCeRect layers[2]{};
    uint32_t heads=0, primary=0;
    NvCeRect confirm{}, decline{};
};

struct RtxPairingDesktopOps {
    // Caller serializes under the compositor frame lifetime lock. read
    // samples the proof without re-entering that lock or private worker IPC.
    RtxPairingControllerOps worker{};
    void* video=nullptr;
    RtxPairingVisiblePrompt (*visible)(void*,const RtxPairingNvLease&)=nullptr;
    bool (*retire)(void*,RtxPairingNvLease&)=nullptr;
};

class RtxPairingDesktop {
public:
    explicit RtxPairingDesktop(RtxPairingCaptureFence& capture,RtxPairingDesktopOps ops={},
                               bool optedIn=false);
    RtxPairingDesktop(const RtxPairingDesktop&)=delete;
    RtxPairingDesktop& operator=(const RtxPairingDesktop&)=delete;

    // The source fixture paints only an opaque colour. A real protected
    // consent painter and installation remain separate and disabled.
    bool BeginInert(const RtxPairingDesktopLayout& layout,uint64_t now);
    bool SeatKey(const InputEvent& event,bool localSeat,uint64_t now);
    void Service(uint64_t now,bool obstructed);
    bool ApproveFromFencedWorker(RtxPairingCandidateToken token,uint64_t now);
    bool Protected() const { return generation_!=0; }
    bool Drained() const { return !Protected() && controller_.State()==RtxPairingController::Phase::Idle &&
                                  !eatEnterRelease_ && !eatEscapeRelease_; }
    bool MatchesDisplay(uint64_t owner,uint64_t display,uint32_t heads) const {
        return owner==owner_ && display==display_ && heads==layoutHeads_;
    }
    RtxPairingNvLease* Present(uint32_t head);

private:
    RtxPairingControllerOps ControllerOps();
    bool Hide(uint64_t generation);
    bool Retire(uint64_t generation);
    RtxPairingVisiblePrompt Visible() const;

    RtxPairingCaptureFence& capture_;
    RtxPairingDesktopOps ops_;
    bool optedIn_;
    RtxPairingController controller_;
    RtxPairingNativeAction native_{};
    RtxPairingRaster rasters_[2]{};
    uint64_t generation_=0, scene_=0, display_=0, owner_=0, deadline_=0;
    uint32_t layoutHeads_=0, heads_=0, primary_=0;
    bool shown_=false, hiding_=false;
    bool eatEnterRelease_=false, eatEscapeRelease_=false;
};
#endif
} // namespace brook
