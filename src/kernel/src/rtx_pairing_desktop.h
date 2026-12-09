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

    // ---- Renderer-loss recovery (WP2). Appended block; see rtx_pairing_desktop.cpp. ----
public:
    enum class AdoptResult : uint8_t {
        Adopted, NotOrphaned, StaleOwner, NotCurrent, Unauthorized,
        DisplayChanged, CaptureOpen, WorkerLive, LeaseBusy, RoutesChanged,
    };
    // Facts the compositor samples under the frame and geometry locks.
    struct SuccessorProof {
        uint64_t current=0;        // DesktopNvRendererCurrentOwner()
        uint64_t display=0;        // g_displayGeneration
        bool bootRenderer=false;   // DesktopBootRendererAuthorized, via neutral op 74
        RtxNeutralRoutes routes{}; // NvGlassNeutralRoutes(policy heads)
    };
    // The renderer that owns the protected panel is gone. Fail closed: the
    // controller is aborted (a live worker is fenced, so the code is dead),
    // the panel is hidden, capture stays closed and the rasters stay pinned.
    bool MarkOrphaned(uint64_t departed);
    // A successor may take over cleanup only: it can supply the neutral full
    // frame, never attach or show anything. Capture reopens only through the
    // normal both-head LOADV retirement.
    AdoptResult AdoptCleanupOwner(uint64_t departed,uint64_t successor,const SuccessorProof& proof);
    bool Orphaned() const { return orphaned_!=0; }
    uint64_t Owner() const { return owner_; }
private:
    uint64_t orphaned_=0;
};
#endif
} // namespace brook
