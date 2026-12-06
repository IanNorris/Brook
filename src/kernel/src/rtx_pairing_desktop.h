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
    // samples only non-blocking published state, including while AUX is held.
    // It cannot re-enter the frame lock, private worker IPC or output locks.
    RtxPairingControllerOps worker{};
    void* video=nullptr;
    RtxPairingVisiblePrompt (*visible)(void*,const RtxPairingNvLease&)=nullptr;
};

struct RtxPairingCleanup {
    uint64_t owner=0, display=0;
    RtxNeutralAuthority authority{};
    RtxNeutralRoutes routes{};
    RtxPairingNvLease* leases[2]{};
};
class RtxPairingDesktop {
public:
    explicit RtxPairingDesktop(RtxPairingCaptureFence& capture,RtxPairingDesktopOps ops={},
                               bool optedIn=false);
    RtxPairingDesktop(const RtxPairingDesktop&)=delete;
    RtxPairingDesktop& operator=(const RtxPairingDesktop&)=delete;

    // Inert pixels only. Prepare/cleanup are outside AUX. Commit is allowed
    // only from the matched neutral-front callback while frame lock is held.
    RtxPairingStartupProof PreAttachProof() const;
#if !defined(BROOK_HOST_TEST)
private:
#endif
    friend bool CompositorAttachNvPairingInertLocked(uint64_t display,uint64_t ticket,const RtxPairingDesktopLayout& layout);
    bool PrepareInert(const RtxPairingDesktopLayout& layout,const RtxPairingStartupProof& proof);
    using CheckAttach=bool(*)(void*);
    bool CommitInert(const RtxPairingStartupProof& proof,uint64_t captureEpoch,uint64_t now,
                     CheckAttach recheck,void* context);
    void AbortPrepared();
public:
    bool SeatKey(const InputEvent& event,bool localSeat,uint64_t now);
    void Service(uint64_t now,bool obstructed);
    bool ApproveFromFencedWorker(RtxPairingCandidateToken token,uint64_t now);
    bool Protected() const { return generation_!=0; }
    bool OverlayAttached() const { return Protected() && !attachFailed_; }
    bool Cleaning() const { return OverlayAttached() && hiding_; }
    bool Drained() const { return !Protected() && controller_.State()==RtxPairingController::Phase::Idle &&
                                  !eatEnterRelease_ && !eatEscapeRelease_; }
    bool MatchesDisplay(uint64_t owner,uint64_t display,uint32_t heads) const {
        return owner==owner_ && display==display_ && heads==layoutHeads_;
    }
    RtxPairingNvLease* Present(uint32_t head);
    bool CleanupScope(RtxPairingCleanup& scope);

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
    RtxPairingDesktopLayout staged_{};
    uint64_t generation_=0, scene_=0, display_=0, owner_=0, service_=0, deadline_=0;
    uint32_t layoutHeads_=0, heads_=0, primary_=0;
    bool shown_=false, hiding_=false, attachFailed_=false;
    bool eatEnterRelease_=false, eatEscapeRelease_=false;
};
#endif
} // namespace brook
