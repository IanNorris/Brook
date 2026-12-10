#pragma once

#include "rtx_pairing_capture_fence.h"
#include "rtx_pairing_native.h"
#include "rtx_pairing_raster.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
// Inert: the display-only fixture. Consent and Code are the two stages of a
// runtime pairing session, attached one after the other on the same seat.
enum class RtxPairingStage : uint8_t { Inert, Consent, Code };

struct RtxPairingDesktopLayout {
    uint64_t owner=0, scene=0, route[2]{};
    NvCeRect layers[2]{};
    uint32_t heads=0, primary=0;
    NvCeRect confirm{}, decline{};
    RtxPairingStage stage=RtxPairingStage::Inert;
    // Runtime stages: the capture generation that will show the code. The
    // worker proof and the candidate guard carry it for the whole session.
    uint64_t privacy=0;
};

struct RtxPairingDesktopOps {
    // Caller serializes under the compositor frame lifetime lock. read
    // samples only non-blocking published state, including while AUX is held.
    // It cannot re-enter the frame lock, private worker IPC or output locks.
    RtxPairingControllerOps worker{};
    void* video=nullptr;
    RtxPairingVisiblePrompt (*visible)(void*,const RtxPairingNvLease&)=nullptr;
    // Private staging pixels for one head, before that head is sealed.
    // Consent runs at prepare time with static text only. Code runs after
    // the capture generation guard opens and reads only the fenced worker
    // view. Null keeps the fixture's inert fill.
    bool (*paint)(void*,RtxPairingStage,RtxPairingRaster&,uint64_t guard)=nullptr;
    // Code stage only, while the sealed panel is shown: repaint the
    // countdown rectangle of a presenting raster through the checked view.
    bool (*refresh)(void*,RtxPairingRaster&,uint64_t guard)=nullptr;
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
    friend class RtxPairingRuntime;
    bool PrepareInert(const RtxPairingDesktopLayout& layout,const RtxPairingStartupProof& proof);
    // Code stage only, outside the presentation lock: opens the planned
    // capture generation and paints the worker view before any seal. A
    // failure here unwinds the unsealed generation and ends the session.
    bool OpenCode(uint64_t captureEpoch);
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
    RtxPairingStage Stage() const { return stage_; }
    bool Shown() const { return shown_; }
    bool CountdownPresentPending() const { return OverlayAttached() && !hiding_ && countdownHeads_; }
    void CountdownPresented(uint32_t heads) { countdownHeads_ &= ~heads; }
    // Diagnostics: protected-panel keys that did nothing because the prompt
    // was not yet proven shown, or was not readable on the front then.
    uint32_t KeysUnshown() const { return keysUnshown_; }
    uint32_t KeysOffPrompt() const { return keysOffPrompt_; }
    // Consent was confirmed and its panel retired. The worker is running
    // and the code stage may attach through a fresh neutral ticket.
    bool AwaitingCode() const {
        return awaitingCode_ && !Protected() && controller_.State()==RtxPairingController::Phase::Active;
    }
    // The runtime saw the worker's code become ready. Retire the consent
    // panel through the proven neutral cleanup path.
    bool BeginSwap(uint64_t now);
    // Trusted local failure (no code in time, display change). Fences the
    // worker; capture stays closed until clean retirement.
    void AbortSession() { controller_.Abort(); }
    RtxPairingController::Phase ControllerPhase() const { return controller_.State(); }
    bool MatchesDisplay(uint64_t owner,uint64_t display,uint32_t heads) const {
        return owner==owner_ && display==display_ && heads==layoutHeads_;
    }
    RtxPairingNvLease* Present(uint32_t head);
    bool CleanupScope(RtxPairingCleanup& scope);

private:
    RtxPairingControllerOps ControllerOps();
    bool Hide(uint64_t generation);
    bool Retire(uint64_t generation);
    bool HideGuard(uint64_t guard);
    bool RetireGuard(uint64_t guard);
    uint64_t Guard() const { return privacy_?privacy_:generation_; }
    RtxPairingStartupProof AttachProof() const;
    void UnwindOpened();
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
    bool eatSuperRelease_[2]{};
    uint32_t keysUnshown_=0, keysOffPrompt_=0;
    RtxPairingStage stage_=RtxPairingStage::Inert;
    uint64_t privacy_=0, nextRefresh_=0;
    uint32_t countdownHeads_=0;
    bool awaitingCode_=false, swapping_=false, opened_=false, sealed_=false;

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
