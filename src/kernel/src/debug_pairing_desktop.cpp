#include "debug_pairing_desktop.h"
#include "debug_pairing.h"
#include "../../shared/brook_debug_pairing_worker.h"
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
#include "debug_pairing_worker.h"
#endif
#include "apic.h"
#include "chrome_style.h"
#include "compositor.h"
#include "input.h"
#include "sync/kmutex.h"
#include "session_lock.h"
#include "window.h"

namespace brook {

namespace debug_pairing {
LocalStatus ReadStatus() __attribute__((weak));
bool ReadLocalView(LocalView&) __attribute__((weak));
int ApplyLocalAction(const ActionTarget&) __attribute__((weak));
}
using namespace debug_pairing;

namespace {

enum class Sheet : uint8_t { Closed, Confirm, Code, Waiting, Paired, Error };
KMutex requestLock{};
BrookDebugPairingUiRequest pending{};
uint64_t pendingAt;
Sheet sheet = Sheet::Closed;
ActionTarget target{};
LocalView privateView{};
PairingQr qr{};
PairingSheetLayout hitLayout{};
uint64_t revision = 1, readySequence = 0, showUntil = 0;
uint32_t seconds = 0;
unsigned openingOperatorCount = 0;
int32_t originX = 0, originY = 0;
bool hasProtectedMask = false, primaryFocused = false, swallowClick = false, enterHeld = false;
bool canFitCode = false;
const char* failure = "";
char removeLabel[52] = "";

bool Enabled(LocalState state)
{
    return state != LocalState::Off && state != LocalState::Unavailable;
}

LocalStatus BackendStatus()
{
    return &ReadStatus && &ReadLocalView && &ApplyLocalAction ? ReadStatus() : LocalStatus{};
}

void Protect(DesktopRect rect)
{
    rect.x+=originX;rect.y+=originY;
    WmSetPairingCaptureMask(rect);
    hasProtectedMask=true;
}

void WipeView(LocalView& view)
{
    volatile uint8_t* bytes = reinterpret_cast<volatile uint8_t*>(&view);
    for (size_t i = 0; i < sizeof(view); ++i) bytes[i] = 0;
}

void Repaint()
{
    ++revision;
    CompositorMarkDirty();
    CompositorWake();
}

void ClearPrivate()
{
    qr.Clear();
    WipeView(privateView);
    if (hasProtectedMask) {
        WmSetPairingCaptureMask({});
        hasProtectedMask=false;
    }
}

void ChangeSheet(Sheet next)
{
    if (next != Sheet::Code) ClearPrivate();
    sheet = next;
    primaryFocused = false;
    readySequence = InputLatestSequence();
    hitLayout = {};
    Repaint();
}

void Reject(const char* label)
{
    failure = label;
    ChangeSheet(Sheet::Error);
}

uint32_t UiState(LocalState state)
{
    switch (state) {
    case LocalState::Unavailable: return BROOK_DEBUG_PAIRING_UNAVAILABLE;
    case LocalState::Off: return BROOK_DEBUG_PAIRING_OFF;
    case LocalState::Ready: return BROOK_DEBUG_PAIRING_READY;
    case LocalState::CodeVisible: return BROOK_DEBUG_PAIRING_CODE;
    case LocalState::Enrolling: return BROOK_DEBUG_PAIRING_ENROLLING;
    case LocalState::Paired: return BROOK_DEBUG_PAIRING_PAIRED;
    }
    return BROOK_DEBUG_PAIRING_UNAVAILABLE;
}

bool ValidRequest(const LocalStatus& status, const BrookDebugPairingUiRequest& request)
{
    if (status.state == LocalState::Unavailable || request.version != BROOK_DEBUG_PAIRING_UI_VERSION ||
        request.reserved || request.generation != status.stateGeneration)
        return false;
    switch (request.action) {
    case BROOK_DEBUG_PAIRING_ENABLE_OR_PAIR: return !request.operator_index;
    case BROOK_DEBUG_PAIRING_DISABLE: return !request.operator_index && Enabled(status.state);
    case BROOK_DEBUG_PAIRING_REMOVE: return request.operator_index < status.operatorCount;
    }
    return false;
}

bool TakePending(uint64_t now, BrookDebugPairingUiRequest& request)
{
    KMutexLock(&requestLock);
    request=pending;
    pending={};
    const bool fresh=request.action && now >= pendingAt && now-pendingAt <= 10000;
    KMutexUnlock(&requestLock);
    return fresh;
}

void ProcessRequest(uint64_t now)
{
    BrookDebugPairingUiRequest request{};
    if (!TakePending(now,request) || sheet!=Sheet::Closed) return;
    const auto status=BackendStatus();
    if (!ValidRequest(status,request)) return;
    target={request.action==BROOK_DEBUG_PAIRING_DISABLE ? LocalAction::Disable :
            request.action==BROOK_DEBUG_PAIRING_REMOVE ? LocalAction::Remove : LocalAction::EnableOrPair,
            uint8_t(request.operator_index),request.generation};
    if (target.action==LocalAction::Remove) {
        constexpr char prefix[]="Remove operator ";
        const auto& fingerprint=status.operators[target.operatorIndex].fingerprint;
        __builtin_memcpy(removeLabel,prefix,sizeof(prefix));
        unsigned at=sizeof(prefix)-1;
        for (unsigned i=0;i<8;++i) {
            if (i==4) removeLabel[at++]='-';
            removeLabel[at++]=fingerprint[i];
        }
        removeLabel[at++]='?';
        removeLabel[at]=0;
    }
    ChangeSheet(Sheet::Confirm);
}

void LoadCode(uint64_t now, const LocalStatus& status)
{
    if (status.error) {
        if (status.error == BROOK_PAIR_PORT_BUSY) Reject("Pairing port 1238 is already in use.");
        else if (status.error == BROOK_PAIR_NO_ADDRESS) Reject("No network address is available for pairing.");
        else Reject("Remote debugging could not start. Check the connection and try again.");
        return;
    }
    if (status.state==LocalState::Paired && status.operatorCount > openingOperatorCount) {
        showUntil=now+1600;
        ChangeSheet(Sheet::Paired);
        return;
    }
    if (status.state==LocalState::Enrolling) {
        ChangeSheet(Sheet::Waiting);
        return;
    }
    LocalView view{};
    if (!&ReadLocalView || !ReadLocalView(view) || view.expiryMs<=now || !view.codeGeneration ||
        view.stateGeneration!=status.stateGeneration || view.words[sizeof(view.words)-1] ||
        view.address[sizeof(view.address)-1] || view.fingerprint[sizeof(view.fingerprint)-1]) {
        WipeView(view);
        Reject("The code expired. Request another from Settings.");
        return;
    }
    if (view.codeGeneration!=privateView.codeGeneration || !qr.Modules()) {
        size_t len=0;
        while (len < sizeof(view.qr) && view.qr[len]) ++len;
        if (len == sizeof(view.qr) || !qr.Encode(reinterpret_cast<const uint8_t*>(view.qr),len)) {
            WipeView(view);
            Reject("Could not display a pairing code.");
            return;
        }
        privateView=view;
        Repaint();
    }
    WipeView(view);
    const uint32_t remaining=PairingCountdownSeconds(privateView.expiryMs, now);
    if (remaining != seconds) { seconds=remaining; Repaint(); }
}

void Act(bool primary)
{
    if (sheet==Sheet::Confirm) {
        if (!primary) { ChangeSheet(Sheet::Closed); return; }
        if (target.action==LocalAction::EnableOrPair && !canFitCode) {
            Reject("This display is too small to show the pairing code.");
            return;
        }
        if (target.action==LocalAction::EnableOrPair) openingOperatorCount=BackendStatus().operatorCount;
        if (!&ApplyLocalAction || ApplyLocalAction(target)) { Reject("The request changed. Open it again in Settings."); return; }
        if (target.action==LocalAction::EnableOrPair) {
            // Protect the scene before asking the backend for any private bytes.
            Protect(hitLayout.panel);
            ChangeSheet(Sheet::Code);
            LoadCode(ApicTickCount(),BackendStatus());
        }
        else ChangeSheet(Sheet::Closed);
    } else if (sheet==Sheet::Code) {
        const auto status=BackendStatus();
        if (status.state != LocalState::CodeVisible || status.stateGeneration != privateView.stateGeneration) {
            LoadCode(ApicTickCount(),status);
            return;
        }
        const auto action=primary ? LocalAction::NewCode : LocalAction::Dismiss;
        if (ApplyLocalAction({action,0,privateView.stateGeneration})) {
            Reject("The request changed. Open it again in Settings.");
            return;
        }
        if (primary) LoadCode(ApicTickCount(),BackendStatus());
        else ChangeSheet(Sheet::Closed);
    } else ChangeSheet(Sheet::Closed);
}

} // namespace

PairingTrayState DebugPairingTray()
{
    const auto status=BackendStatus();
    return {Enabled(status.state),status.state==LocalState::CodeVisible,status.operatorCount};
}

int DebugPairingOpen(const BrookDebugPairingUiRequest& request)
{
    if (SessionLocked() || !WmIsActive()) return -13;
    if (!ValidRequest(BackendStatus(),request)) return -116;
    KMutexLock(&requestLock);
    pending=request;
    pendingAt=ApicTickCount();
    KMutexUnlock(&requestLock);
    CompositorMarkDirty();
    CompositorWake();
    return 0;
}

BrookDebugPairingUiStatus DebugPairingUiStatus()
{
    const auto status=BackendStatus();
    BrookDebugPairingUiStatus out{};
    out.version=BROOK_DEBUG_PAIRING_UI_VERSION;
    out.state=UiState(status.state);
    out.generation=status.stateGeneration;
    const unsigned count=status.operatorCount<=BROOK_DEBUG_PAIRING_OPERATORS ? status.operatorCount : 0;
    out.operator_count=count;
    for (unsigned i=0;i<count;++i)
        __builtin_memcpy(out.fingerprint[i], status.operators[i].fingerprint, sizeof(out.fingerprint[i]));
    return out;
}

PairingSheetLayout DebugPairingFrame(uint32_t width, uint32_t height, int32_t x, int32_t y,
                                     const DesktopMetrics& metrics, uint64_t now)
{
    ProcessRequest(now);
    if (sheet==Sheet::Code || sheet==Sheet::Waiting) {
        const auto status=BackendStatus();
        if (sheet==Sheet::Code || status.state!=LocalState::Enrolling) {
            if (sheet==Sheet::Waiting && status.state==LocalState::CodeVisible) {
                Protect(hitLayout.panel);
                ChangeSheet(Sheet::Code);
            }
            LoadCode(now,status);
        }
    }
    if (sheet==Sheet::Paired && now>=showUntil) ChangeSheet(Sheet::Closed);
    if (sheet==Sheet::Closed) return {};
    auto layout=LayoutPairingSheet(width,height,metrics,sheet==Sheet::Code ? qr.Modules() : 0);
    if (!layout.panel.w && sheet==Sheet::Code) {
        Reject("This display is too small to show the pairing code.");
        layout=LayoutPairingSheet(width,height,metrics,0);
    }
    if (!layout.panel.w) { ChangeSheet(Sheet::Closed); return {}; }
    originX=x;originY=y;
    canFitCode=LayoutPairingSheet(width,height,metrics,PairingQrMaxModules).panel.w>0;
    if (!hitLayout.panel.w) readySequence=InputLatestSequence();
    hitLayout=layout;
    if (sheet==Sheet::Code) Protect(layout.panel);
    return layout;
}

bool DebugPairingHandleInput(const InputEvent& event, bool localSeat, int32_t x, int32_t y)
{
    if (event.type==InputEventType::MouseButtonUp && event.scanCode==0 && swallowClick) {
        if (localSeat) swallowClick=false;
        return true;
    }
    if (event.type==InputEventType::KeyRelease && event.scanCode==0x1c && enterHeld) {
        if (localSeat) enterHeld=false;
        return true;
    }
    if (sheet==Sheet::Closed) return false;
    if (!localSeat || event.origin!=InputOrigin::LocalDevice || !event.sequence ||
        event.sequence<=readySequence || !hitLayout.panel.w) return true;
    if (event.type==InputEventType::MouseButtonDown && event.scanCode==0) {
        swallowClick=true;
        x-=originX;y-=originY;
        if (hitLayout.primary.contains(x,y)) Act(true);
        else if (hitLayout.secondary.contains(x,y)) Act(false);
    }
    if (event.type==InputEventType::KeyPress) {
        if (event.scanCode==0x01) Act(false);
        if (event.scanCode==0x0f && (sheet==Sheet::Confirm || sheet==Sheet::Code)) {
            primaryFocused=!primaryFocused;
            Repaint();
        }
        if (event.scanCode==0x1c && !enterHeld) {
            enterHeld=true;
            Act(primaryFocused);
        }
    }
    return true;
}

void DebugPairingDesktopLocked()
{
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    DebugPairingCancelWorkerCode();
#endif
    BrookDebugPairingUiRequest discard{};
    (void)TakePending(ApicTickCount(),discard);
    if (sheet!=Sheet::Closed) ChangeSheet(Sheet::Closed);
    swallowClick=enterHeld=false;
}

uint64_t DebugPairingPaintKey() { return revision; }

void DebugPairingPaint(const PairingSheetLayout& layout, const ChromeStyle& style, const ChromeTarget& targetPixels)
{
    const char* title="Pair with Mission Control";
    const char* label="", *primary="", *secondary="";
    if (sheet==Sheet::Confirm) {
        switch (target.action) {
        case LocalAction::EnableOrPair: label="Confirm locally to show a one-time pairing code."; primary="Show code"; break;
        case LocalAction::Disable: title="Turn off remote debugging"; label="All paired operators will be removed."; primary="Turn off"; break;
        case LocalAction::Remove: title="Remove paired operator"; label=removeLabel; primary="Remove"; break;
        default: return;
        }
        secondary="Cancel";
    } else if (sheet==Sheet::Code) {
        primary="New code";secondary="Cancel";
    } else if (sheet==Sheet::Waiting) label="Pairing with Mission Control…";
    else if (sheet==Sheet::Paired) label="Paired with Mission Control";
    else if (sheet==Sheet::Error) { label=failure;primary="Close"; }
    else return;
    DrawPairingSheet(layout,{title,label,privateView.words,privateView.address,privateView.fingerprint,
                             primary,secondary,seconds,primaryFocused},sheet==Sheet::Code?&qr:nullptr,style,targetPixels);
}

} // namespace brook
