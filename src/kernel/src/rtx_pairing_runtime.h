#pragma once

#include "rtx_neutral_refresh.h"
#include "rtx_pairing_desktop.h"
#include "rtx_pairing_panel.h"

namespace brook {
#if defined(BROOK_RTX_PAIRING_RUNTIME)

// The protected panel accepts only a Pair request. Boot restore and Disable
// are separate worker purposes with no display or listener authority.
enum class RtxPairingRequest : uint8_t { None = 0, Pair = 1, Restore = 2, Disable = 3 };

// The physical Ctrl+Alt+F9 chord, latched on release. Only a fresh
// LocalDevice event from the local seat counts; synthetic, remote and
// replayed events never do.
class RtxPairingChord {
public:
    static constexpr uint8_t ScanCode = 0x43; // F9
    void Initialize(uint64_t cutoff) { cutoff_ = cutoff; held_ = false; }
    bool Receipt(const InputEvent& event, bool localSeat)
    {
        constexpr uint8_t modifiers = INPUT_MOD_CTRL | INPUT_MOD_ALT;
        constexpr uint8_t extra = INPUT_MOD_SUPER | INPUT_MOD_LSHIFT | INPUT_MOD_RSHIFT | INPUT_MOD_ALTGR;
        if (!localSeat || event.origin != InputOrigin::LocalDevice || !event.sequence ||
            event.sequence <= cutoff_ || event.scanCode != ScanCode) return false;
        cutoff_ = event.sequence;
        const bool chord = (event.modifiers & modifiers) == modifiers && !(event.modifiers & extra);
        if (event.type == InputEventType::KeyPress) {
            held_ |= chord;
        } else if (event.type == InputEventType::KeyRelease) {
            const bool request = held_ && chord;
            held_ = false;
            return request;
        }
        return false;
    }

private:
    uint64_t cutoff_ = 0;
    bool held_ = false;
};

struct RtxPairingRuntimeOutputs {
    uint64_t owner = 0, display = 0;  // current renderer owner and display generation
    uint32_t heads = 0;               // the glass policy heads
    bool checked = false;             // routes were read under the presentation lock
    RtxNeutralRoutes routes{};
    uint32_t width[2]{}, height[2]{}; // per NV head output size
    uint32_t primary = 0;             // head of the first enabled output
    uint32_t scale = 100;             // desktop metrics percent
};

// Compositor services. Everything except current() runs under the
// compositor frame and geometry locks.
struct RtxPairingRuntimePort {
    void* context = nullptr;
    // False when the protected path is unavailable now: kernel screen, CPU
    // or GOP scanout, no renderer owner, or a session lock.
    bool (*sample)(void*, RtxPairingRuntimeOutputs&) = nullptr;
    // Lock-free, also called from worker syscalls: this owner and display
    // generation are still current.
    bool (*current)(void*, uint64_t owner, uint64_t display) = nullptr;
    // Runs commit synchronously while every head scans the ticket's neutral
    // frame, under the presentation lock. Never retires a protected slot.
    bool (*fronts)(void*, const RtxNeutralFrame (&)[2], uint32_t heads, bool (*commit)(void*), void*) = nullptr;
    RtxPairingVisiblePrompt (*visible)(void*, const RtxPairingNvLease&) = nullptr;
    // Static consent pixels into an unsealed private raster.
    bool (*consent)(void*, RtxPairingRaster&) = nullptr;
    uint64_t (*clock)() = nullptr;
    // Optional diagnostics: per-head neutral front state (NvGlassNeutralFrontState
    // packing, head 0 in bits 0-3, head 1 in bits 4-7, bit 8 AUX busy).
    uint32_t (*frontState)(void*, const RtxNeutralFrame (&)[2], uint32_t heads) = nullptr;
    // Optional local diagnostics. Never carries a code.
    void (*note)(void*, const char* event, uint64_t a, uint64_t b) = nullptr;
};

// The worker seam (WP3 owns the service behind it). Every callback is
// serial under the compositor frame lock and never sees code bytes except
// paint, which writes only into the private raster.
struct RtxPairingRuntimeWorker {
    void* context = nullptr;
    bool (*start)(void*, const RtxPairingStartupProof&, uint64_t guard, RtxPairingRequest, bool persistent) = nullptr;
    bool (*open)(void*, RtxPairingCandidateToken, uint64_t deadline) = nullptr;
    void (*fence)(void*, uint64_t guard) = nullptr;
    // Public metadata only: the worker reported a current code for guard.
    bool (*ready)(void*, uint64_t guard, uint64_t now) = nullptr;
    bool (*listenerClosed)(void*, uint64_t guard) = nullptr;
    bool (*paint)(void*, uint64_t guard, RtxPairingRaster&) = nullptr;
    // Optional: repaint the countdown of the sealed, presenting code raster.
    bool (*refresh)(void*, uint64_t guard, RtxPairingRaster&) = nullptr;
    bool (*withdraw)(void*, uint64_t guard) = nullptr;
    // An existing pairing has to be explicitly disabled before enrolling again.
    bool (*dormant)(void*, uint64_t guard) = nullptr;
    bool (*stop)(void*, uint64_t guard) = nullptr;
};

// One local pairing session on the protected seat:
//   chord or Settings request -> neutral ticket -> consent panel (stage 1)
//   -> physical Enter -> worker start -> code ready -> consent retires through
//   neutral frames and both-head LOADV -> fresh neutral ticket -> code panel
//   (stage 2, QR + words, painted between capture-close and seal)
//   -> enrollment, Esc or expiry -> hide -> neutral cleanup -> retire.
// Capture is denied whenever a stage is attached and reopens only after
// both heads retire. The proof below stays constant for the whole session,
// so the worker attachment survives the stage swap.
class RtxPairingRuntime {
public:
    enum class Step : uint8_t { Idle, ConsentRequested, Consent, CodeRequested, Code };
    static constexpr uint32_t RequiredHeads = 3;      // the proven dual-DP configuration
    static constexpr uint64_t TicketLimitMs = 3000;   // neutral frame to attach
    static constexpr uint64_t RequestLimitMs = 5000;  // queued Settings request
    static constexpr uint64_t CodeReadyLimitMs = 15000; // Enter to code ready

    // Why the last Attach() did not protect the panel. Logged as
    // attach_<name> notes before refused_attach / refused_code_attach.
    enum class AttachFailure : uint8_t {
        None, Geometry, Protected, CaptureBusy, CaptureEpoch, NotCurrent, ProofMismatch, ServiceMismatch,
        NeutralNotReady, FrontsNotLatched, Prepare, OpenCode, FrontsRefused, TicketSpent, CaptureMoved,
        CommitRefused
    };

    RtxPairingRuntime(RtxPairingCaptureFence& capture, RtxNeutralRefresh& neutral,
                      RtxPairingRuntimePort port, RtxPairingRuntimeWorker worker);
    RtxPairingRuntime(const RtxPairingRuntime&) = delete;
    RtxPairingRuntime& operator=(const RtxPairingRuntime&) = delete;

    RtxPairingDesktop& Desktop() { return desktop_; }
    const RtxPairingDesktop& Desktop() const { return desktop_; }
    void Initialize(uint64_t inputCutoff) { chord_.Initialize(inputCutoff); }

    // Seat input under the frame lock. available: the WM is active, no
    // session lock and not in safe mode. Returns true when it consumed the
    // chord. The chord only queues a consent request.
    bool Seat(const InputEvent& event, bool localSeat, bool available, uint64_t now);
    // Settings (B43 OPEN). Any thread. Queues only; never starts a worker.
    int Queue(RtxPairingRequest request, uint64_t now);
    // Frame pass under the frame lock, before Desktop().Service. Returns
    // whether the protected display path was obstructed.
    bool Service(uint64_t now);
    // Lock-free current proof for the controller and the worker IPC.
    RtxPairingStartupProof Proof() const;

    Step State() const { return step_; }
    bool Busy() const { return step_ != Step::Idle || !desktop_.Drained(); }
    void AbortForDisable() { retry_ = 0; desktop_.AbortSession(); }
    const char* LastRefusal() const { return refusal_; }
    uint8_t LastLayoutFailure() const { return lastLayoutFailure_; }
    AttachFailure LastAttachFailure() const { return lastAttach_; }
    uint32_t Retickets() const { return retickets_; }

private:
    struct Session {
        uint64_t owner = 0, display = 0, service = 0, privacy = 0;
        RtxNeutralRoutes routes{};
        RtxPairingRequest request = RtxPairingRequest::None;
    };

    RtxPairingDesktopOps DesktopOps();
    bool Begin(const RtxPairingRuntimeOutputs& outputs, uint64_t now);
    bool CodeListenerClosed() const;
    bool RequestTicket(uint64_t now, bool keepDeadline = false);
    void DropTicket();
    // FrontsNotLatched (and FrontsRefused on the consent stage) leave the
    // ticket unspent and nothing staged: the caller may retry next pass.
    AttachFailure Attach(const RtxPairingRuntimeOutputs& outputs, uint64_t now);
    AttachFailure NoteAttach(AttachFailure failure, const char* what, uint64_t a = 0, uint64_t b = 0);
    uint32_t FrontState() const;
    void NoteWait(bool sampled, const RtxPairingRuntimeOutputs& outputs, uint64_t now) const;
    // Why a layout was refused, logged with the sampled values.
    enum class LayoutFailure : uint8_t { None, Primary, Head0, Head1, Panel };
    LayoutFailure Layout(const RtxPairingRuntimeOutputs& outputs, RtxPairingDesktopLayout& layout) const;
    void NoteGeometry(const RtxPairingRuntimeOutputs& outputs, LayoutFailure failure);
    template<class Commit> bool Fronts(const RtxNeutralFrame (&marks)[2], uint32_t heads, Commit& commit);
    void Publish(const Session& session);
    void Unpublish();
    void Refuse(const char* reason, uint64_t value = 0);
    void Note(const char* event, uint64_t a = 0, uint64_t b = 0) const;

    RtxPairingCaptureFence& capture_;
    RtxNeutralRefresh& neutral_;
    RtxPairingRuntimePort port_;
    RtxPairingRuntimeWorker worker_;
    RtxPairingDesktop desktop_;
    RtxPairingChord chord_{};
    Session session_{};
    Step step_ = Step::Idle;
    uint64_t ticket_ = 0, until_ = 0, confirmedAt_ = 0, nextService_ = 0;
    RtxNeutralAuthority authority_{};
    bool attached_ = false;
    const char* refusal_ = nullptr;
    uint8_t lastLayoutFailure_ = 0;
    AttachFailure lastAttach_ = AttachFailure::None;
    uint32_t retickets_ = 0, lastFronts_ = 0, frontWaits_ = 0;
    uint32_t keysUnshownSeen_ = 0, keysOffSeen_ = 0;
    bool shownSeen_ = false;
    // Published for lock-free readers.
    uint64_t pubService_ = 0, pubDisplay_ = 0, pubPrivacy_ = 0, pubOwner_ = 0;
    uint32_t pubHeads_ = 0;
    // Pair is the only queued action. Encode its time and presence in one word.
    uint64_t pending_ = 0;
    // Frame-lock state. Only a physical chord can request a retry of closed code.
    uint64_t retry_ = 0;
    bool closingStaleCode_ = false;
};

#endif
} // namespace brook
