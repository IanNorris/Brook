#include "shell_service.h"
#include "generic_startup.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "mount_namespace.h"
#include "process_fs.h"
#endif
#include "system_notification.h"
#include "session_lock.h"
#include "window.h"
#include "apic.h"

#include "chrome_shell_model.h"
#include "chrome_shell_wire.h"
#include "compositor.h"
#include "desktop_shell_surfaces.h"
#include "input.h"
#include "desktop_identity.h"
#include "memory/heap.h"
#include "process.h"
#include "scheduler.h"
#include "serial.h"
#include "string.h"
#include "sync/kmutex.h"
#include "syscall_internal.h"
#include "user_copy.h"
#include "strong_random.h"

inline void* operator new(size_t, void* storage) noexcept { return storage; }

namespace brook {
namespace {

constexpr unsigned KindCount = unsigned(WmShellSurfaceKind::Count);

struct Geometry {
    WmShellSurface surface;
    uint32_t width, height;
    uint64_t style;
};

struct Submission {
    Geometry geometry;
    uint64_t key, sequence;
    uint32_t count, textBytes;
    ChromeCmd* cmds;
    char* text;
    uint32_t scale;
    char robotShown[RobotActionBytes];
    uint32_t mediaGeneration;
    uint64_t mediaIncarnation;
    ChromeMediaPanelLayout mediaLayout;
};

struct Slot {
    ChromeShellModel model;
    ChromeShellConfig style;
    Geometry requestedGeometry, offeredGeometry;
    uint64_t requested, offered, lastSample, lastInput;
    uint64_t visibleFrom;
    bool visible;
    int32_t lastMouseX, lastMouseY;
    uint32_t offeredScale;
    char offeredRobotShown[RobotActionBytes];
    uint64_t requestedMediaIncarnation;
    uint32_t offeredMediaGeneration;
    uint64_t offeredMediaIncarnation;
    ChromeMediaPanelLayout offeredMediaLayout;
    uint64_t robotRasterized, robotFirstShown, robotNextAck;
    Submission* staged;
    // Compositor thread only. Swap staged lists in before drawing a frame.
    Submission* active;
};

KMutex g_lock{};
struct ShellStorage {
    Slot slots[KindCount];
    ChromeShellModel capture;
    ShellSnapshot receive;
};
// Model defaults are populated when the service first starts. Keeping these
// screen-sized buffers in BSS leaves the guarded boot kernel size unchanged.
alignas(ShellStorage) unsigned char g_storage[sizeof(ShellStorage)];
ShellStorage* g_shell = nullptr;
Process* g_waiter = nullptr;
uint16_t g_pid = 0;
uint64_t g_incarnation = 0;
uint64_t g_sequence = 0;
uint64_t g_ownerCheck = 0;
bool g_registered = false;
bool g_adoptionPending = false;
ChromeTrayState g_tray{}, g_trayStaged{};
MediaPanelSnapshot g_media{}, g_mediaStaged{};
MediaPanelRate g_mediaRate{};
MediaPanelAdoption g_mediaAdoption{};
bool g_mediaPending = false, g_mediaCompatible = false, g_mediaVisible = false;
uint64_t g_mediaLockEpoch = 0, g_mediaActiveEpoch = 0, g_mediaRevision = 0, g_mediaActiveIncarnation = 0;
uint32_t g_mediaLastGeneration = 0;
struct MediaFrameTarget {
    uint32_t generation, width, height;
    uint64_t incarnation;
    ChromeMediaPanelLayout layout;
};
MediaFrameTarget g_mediaFrame[ShellServiceDetachedLimit]{};
MediaTaskbarTransition g_mediaTransition[ShellServiceDetachedLimit]{};
TrayInput g_trayInput[32]{};
uint32_t g_trayHead = 0, g_trayCount = 0;
bool g_trayPending = false;
uint16_t g_trayPid = 0;
uint32_t g_trayMediaPlayers = 0;  // under g_lock; MPRIS players the tray child reported
uint64_t g_trayIncarnation = 0;
RobotWorkerView g_robot{}, g_robotStaged{};
RobotRequest g_robotRequest{};
uint16_t g_robotPid = 0;
uint64_t g_robotIncarnation = 0, g_robotAttempt = 0, g_robotAction = 0;
bool g_robotPending = false;



struct Lock {
    Lock() { KMutexLock(&g_lock); }
    ~Lock() { KMutexUnlock(&g_lock); }
};

bool SameGeometry(const Geometry& a, const Geometry& b)
{
    return a.width == b.width && a.height == b.height && a.style == b.style &&
           a.surface.kind == b.surface.kind && a.surface.material == b.surface.material &&
           a.surface.x == b.surface.x && a.surface.y == b.surface.y &&
           a.surface.w == b.surface.w && a.surface.h == b.surface.h &&
           a.surface.popupShiftX == b.surface.popupShiftX;
}

const ChromeFontSet& Fonts(uint32_t scale)
{
    return ChromeFontsForScale(scale);
}

void WakeReader()
{
    if (!g_waiter) return;
    __atomic_store_n(&g_waiter->pendingWakeup, 1, __ATOMIC_RELEASE);
    SchedulerUnblock(g_waiter);
}

bool SameOwner(const Process& proc)
{
    return g_pid == proc.pid && g_incarnation == proc.incarnation;
}

#if defined(BROOK_GENERIC_INSTALL)
bool IsCheckedDesktopExecutable(const Process& proc, const char* path)
{
    if (!GenericDesktopReady() || strcmp(proc.exePath, path) || proc.userNamespace ||
        __atomic_load_n(&proc.mountNamespaceMember, __ATOMIC_ACQUIRE) != VfsMountNamespaceInitial())
        return false;
    auto* fs = ProcessFsAcquire(const_cast<Process*>(&proc));
    const bool globalRoot = fs && FsContextHasNamespaceRoot(fs);
    if (fs) FsContextRelease(fs);
    return globalRoot;
}
#endif

bool IsShellExecutable(const Process& proc)
{
#if defined(BROOK_GENERIC_INSTALL)
    // The installed shell, or the slot-local capsule shell (generic_startup.h).
    return GenericShellExecutablePath(proc.exePath) && IsCheckedDesktopExecutable(proc, proc.exePath);
#else
    // QEMU's boot volume and the guarded initrd use different FAT spellings.
    return !strcmp(proc.exePath, "/boot/CWSHELL.ELF") ||
           !strcmp(proc.exePath, "/BOOT/CWSHELL.ELF");
#endif
}

int64_t Register(Process& proc, bool mediaCompatible)
{
    {
        Lock lock;
        if (SameOwner(proc)) return 0;
        if (g_pid) return -16; // Previous owner has not yet been retired by the compositor.
        if (!g_shell) g_shell = new (g_storage) ShellStorage{};
        g_pid = proc.pid;
        g_incarnation = proc.incarnation;
        g_mediaCompatible = mediaCompatible;
        __atomic_store_n(&g_registered, true, __ATOMIC_RELEASE);
    }
    SerialPrintf("CLEARWATER_SHELL_REGISTERED %s\n", ShellSchemaMarker.text);
    CompositorWake();
    return 0;
}

int64_t Receive(Process& proc, uint64_t exchange, uint64_t modelAddress)
{
    ShellExchange offer{};
    for (;;) {
        {
            Lock lock;
            if (!SameOwner(proc)) return -1;
            Slot* slot = nullptr;
            for (auto& candidate : g_shell->slots)
                if (candidate.requested > candidate.offered &&
                    (!slot || candidate.requested < slot->requested)) slot = &candidate;
            if (slot) {
                g_shell->receive.config = slot->style;
                g_shell->receive.model = slot->model;
                offer = {slot->requested, unsigned(slot - g_shell->slots), ShellServiceVersion};
                slot->offered = offer.sequence;
                slot->offeredGeometry = slot->requestedGeometry;
                slot->offeredScale = slot->style.metrics.percent;
                slot->offeredRobotShown[0] = 0;
                slot->offeredMediaGeneration = slot->model.media.snapshot.generation;
                slot->offeredMediaIncarnation = slot->requestedMediaIncarnation;
                slot->offeredMediaLayout = slot->model.media.layout;
                if (slot->model.robotPopup && slot->model.robotWorker.unread) {
                    const auto& config = slot->style;
                    const ChromeStyle style{config.palette, &config.metrics, &Fonts(slot->offeredScale),
                                            config.glass != 0, config.materialOpacity, nullptr};
                    ChromeRobotReadBatch(style, slot->model.rect, slot->model.robotWorker,
                                         slot->model.robotComposer, slot->offeredRobotShown, slot->model.robotPairing);
                }
                break;
            }
            if (HasPendingSignals()) return -4;
            g_waiter = &proc;
            __atomic_store_n(&proc.pendingWakeup, 0, __ATOMIC_RELEASE);
        }
        SchedulerBlockInterruptible(&proc);
        {
            Lock lock;
            g_waiter = nullptr;
        }
    }
    // Wire 33: header, section table, then this kernel's ShellSnapshot bytes.
    if (CopyToUser(modelAddress, &ShellLocalSnapshotHeader, sizeof(ShellLocalSnapshotHeader)) &&
        CopyToUser(modelAddress + sizeof(ShellLocalSnapshotHeader), &ShellLocalSections, sizeof(ShellLocalSections)) &&
        CopyToUser(modelAddress + ShellLocalSnapshotHeader.headerBytes, &g_shell->receive, sizeof(g_shell->receive)) &&
        CopyToUser(exchange, &offer, sizeof(offer))) return 0;
    // Let a retry receive the same work if the destination faulted.
    Lock lock;
    auto& slot = g_shell->slots[offer.kind];
    if (slot.offered == offer.sequence) slot.offered = 0;
    return -14;
}

int64_t Present(Process& proc, uint64_t exchange, uint64_t address)
{
    ShellExchange offer{};
    uint32_t sizes[3];
    if (!CopyFromUser(&offer, exchange, sizeof(offer)) ||
        !CopyFromUser(sizes, address, sizeof(sizes))) return -14;
    const auto count = sizes[0], textBytes = sizes[1], assetWords = sizes[2];
    if (offer.version != ShellServiceVersion || offer.kind >= KindCount || !offer.sequence ||
        !count || count > ShellCommandLimit || textBytes > ShellTextLimit ||
        assetWords > ShellAssetLimit) return -22;
    Geometry geometry{};
    uint32_t scale = 0;
    {
        Lock lock;
        if (!SameOwner(proc)) return -1;
        auto& slot = g_shell->slots[offer.kind];
        if (slot.offered != offer.sequence) return -116;
        geometry = slot.offeredGeometry;
        scale = slot.offeredScale;
    }

    const uint64_t commandBytes = uint64_t(count) * sizeof(ChromeCmd);
    const uint64_t dataBytes = uint64_t(assetWords) * sizeof(uint32_t);
    auto* result = static_cast<Submission*>(kmalloc(sizeof(Submission) + commandBytes + dataBytes + textBytes));
    auto* wire = static_cast<ShellWireCommand*>(kmalloc(uint64_t(count) * sizeof(ShellWireCommand)));
    if (!result || !wire) {
        kfree(result);
        kfree(wire);
        return -12;
    }
    auto* commands = reinterpret_cast<ChromeCmd*>(result + 1);
    auto* assets = reinterpret_cast<uint32_t*>(commands + count);
    auto* text = reinterpret_cast<char*>(assets + assetWords);
    int64_t error = 0;
    if (!CopyFromUser(wire, address + offsetof(ShellWireList, commands), uint64_t(count) * sizeof(*wire)) ||
        (textBytes && !CopyFromUser(text, address + offsetof(ShellWireList, text), textBytes)) ||
        (assetWords && !CopyFromUser(assets, address + offsetof(ShellWireList, assets), dataBytes))) error = -14;
    for (uint32_t i = 0; !error && i < count; ++i)
        if (!DecodeShellCommand(wire[i], text, textBytes, assets, assetWords, commands[i])) error = -22;
    kfree(wire);
    if (!error) {
        ChromeDisplayList list(commands, count, text, textBytes, count, textBytes);
        const uint64_t key = ChromeListKey(list, geometry.style ^ (uint64_t(offer.kind) << 32));
        *result = {geometry, key, offer.sequence, count, textBytes, commands, text, scale, {}, 0, 0, {}};
        Lock lock;
        auto& slot = g_shell->slots[offer.kind];
        if (!SameOwner(proc) || slot.offered != offer.sequence ||
            !SameGeometry(geometry, slot.requestedGeometry)) error = -116;
        else {
            memcpy(result->robotShown, slot.offeredRobotShown, sizeof(result->robotShown));
            result->mediaGeneration = slot.offeredMediaGeneration;
            result->mediaIncarnation = slot.offeredMediaIncarnation;
            result->mediaLayout = slot.offeredMediaLayout;
            for (const char* id = result->robotShown; *id; ++id)
                result->key = (result->key ^ static_cast<unsigned char>(*id)) * 0x100000001b3ull;
            if (!result->key) result->key = 1;
            auto* previous = slot.staged;
            slot.staged = result;
            result = previous;
            __atomic_store_n(&g_adoptionPending, true, __ATOMIC_RELEASE);
        }
    }
    kfree(result);
    if (!error) CompositorWake();
    return error;
}

bool TrayChild(const Process& proc)
{
    return proc.euid == DesktopUid && g_pid && proc.parentPid == g_pid &&
           (!g_trayPid || (proc.pid == g_trayPid && proc.incarnation == g_trayIncarnation));
}

void ClaimTray(const Process& proc)
{
    g_trayPid = proc.pid;
    g_trayIncarnation = proc.incarnation;
}

bool OwnerAlive(uint16_t pid, uint64_t incarnation)
{
    ProcessSnapshot owner{};
    return SchedulerSnapshotProcess(pid, &owner) && owner.incarnation == incarnation &&
           owner.state != ProcessState::Terminated;
}

// Remove just panel actions while preserving the other tray input ordering.
void ForgetPanelActions()
{
    ChromeForgetMediaPanelInput(g_trayInput, g_trayHead, g_trayCount);
}
bool ClearMediaStaged()
{
    ++g_mediaRevision;
    const bool visible = __atomic_exchange_n(&g_mediaVisible, false, __ATOMIC_ACQ_REL);
    const bool changed = visible || g_mediaStaged.generation;
    g_mediaStaged = {};
    ForgetPanelActions();
    if (changed) {
        g_mediaAdoption.Changed(ApicTickCount());
        g_mediaPending = true;
        __atomic_store_n(&g_adoptionPending, true, __ATOMIC_RELEASE);
    }
    return changed;
}
// Called only by the compositor while holding g_lock. The active state is
// compositor-owned, and the input and staged state are shared with the child.
void ClearTray()
{
    WmTaskbarPopupForgetMenu();
    memset(&g_tray, 0, sizeof(g_tray));
    memset(&g_trayStaged, 0, sizeof(g_trayStaged));
    g_trayPending = false;
    ClearMediaStaged();
    g_media = {};
    g_mediaRate = {};
    g_mediaLastGeneration = 0;
    g_mediaActiveIncarnation = 0;
    g_trayHead = g_trayCount = 0;
    g_trayPid = 0;
    g_trayIncarnation = 0;
    g_trayMediaPlayers = 0;
}

template<size_t N> bool TrayString(const char (&text)[N])
{
    return text[N - 1] == 0;
}

bool ValidTray(const ChromeTrayState& tray)
{
    if (tray.itemCount > TrayItemLimit || tray.menuCount > TrayMenuLimit ||
        tray.notice.actionCount > NoticeActionLimit || SystemNoticeId(tray.notice.id) ||
        (tray.notice.id && !tray.noticeRevision) ||
        tray.noticeCount > NoticeStackLimit || tray.historyCount > NoticeHistoryLimit) return false;
    for (uint32_t i = 0; i < tray.noticeCount; ++i) {
        const auto& card = tray.notices[i];
        const auto& notice = card.content;
        if (!notice.id || SystemNoticeId(notice.id) || !card.revision ||
            card.severity > SystemNoticeSeverity::Critical || notice.actionCount > NoticeActionLimit ||
            !TrayString(notice.app) || !TrayString(notice.title) || !TrayString(notice.body)) return false;
        for (uint32_t j = 0; j < notice.actionCount; ++j) if (!TrayString(notice.actions[j])) return false;
    }
    for (uint32_t i = 0; i < tray.historyCount; ++i) {
        const auto& item = tray.history[i];
        if (item.state > NoticeHistoryState::Acted || !TrayString(item.app) || !TrayString(item.title)) return false;
    }
    bool owner = tray.menuCount == 0 && tray.menuOwner == 0;
    for (uint32_t i = 0; i < tray.itemCount; ++i) {
        const auto& item = tray.items[i];
        if (!item.id || !TrayString(item.title) || !TrayString(item.tooltip)) return false;
        owner |= tray.menuCount && item.id == tray.menuOwner;
        for (uint32_t j = 0; j < i; ++j) if (tray.items[j].id == item.id) return false;
    }
    if (!owner || !TrayString(tray.notice.app) || !TrayString(tray.notice.title) ||
        !TrayString(tray.notice.body)) return false;
    for (uint32_t i = 0; i < tray.menuCount; ++i)
        if (!TrayString(tray.menu[i].label)) return false;
    for (uint32_t i = 0; i < tray.notice.actionCount; ++i)
        if (!TrayString(tray.notice.actions[i])) return false;
    return true;
}

int64_t TrayPublish(const Process& proc, uint64_t address)
{
    auto* tray = static_cast<ChromeTrayState*>(kmalloc(sizeof(ChromeTrayState)));
    if (!tray) return -12;
    int64_t result = 0;
    if (!CopyFromUser(tray, address, sizeof(ChromeTrayState))) result = -14;
    else if (!ValidTray(*tray)) result = -22;
    else {
        Lock lock;
        if (!TrayChild(proc)) result = -1;
        else {
            ClaimTray(proc);
            if (memcmp(tray, &g_trayStaged, sizeof(ChromeTrayState))) {
                g_trayStaged = *tray;
                g_trayPending = true;
                __atomic_store_n(&g_adoptionPending, true, __ATOMIC_RELEASE);
            }
        }
    }
    kfree(tray);
    if (!result) CompositorWake();
    return result;
}

int64_t PublishMedia(const Process& proc, uint64_t address)
{
    uint64_t revision, epoch;
    bool changed = false;
    {
        Lock lock;
        if (!TrayChild(proc) || !g_mediaCompatible) return -1;
        if (!WmGetTaskbarMedia() || SessionLocked()) return -11;
        if (!g_mediaRate.Take(ApicTickCount())) return -11;
        revision = g_mediaRevision;
        epoch = SessionLockCaptureEpoch();
    }
    // Fixed-size copy with authority and rate checked before the user read.
    MediaPanelSnapshot panel{};
    if (!CopyFromUser(&panel, address, sizeof(panel))) return -14;
    if (!ValidMediaPanel(panel)) return -22;
    {
        Lock lock;
        if (!TrayChild(proc) || !g_mediaCompatible) return -1;
        if (!WmGetTaskbarMedia() || SessionLocked() || epoch != SessionLockCaptureEpoch() ||
            revision != g_mediaRevision) return -11;
        if (panel.generation < g_mediaLastGeneration ||
            (panel.generation == g_mediaLastGeneration && (g_mediaLockEpoch != epoch ||
                memcmp(&panel, &g_mediaStaged, sizeof(panel))))) return -11;
        ClaimTray(proc);
        g_mediaLastGeneration = panel.generation;
        if (g_mediaLockEpoch != epoch || panel.generation != g_mediaStaged.generation)
            ForgetPanelActions();
        g_mediaLockEpoch = epoch;
        if (memcmp(&g_mediaStaged, &panel, sizeof(panel))) {
            g_mediaStaged = panel;
            g_mediaPending = true;
            changed = true;
            __atomic_store_n(&g_adoptionPending, true, __ATOMIC_RELEASE);
        }
    }
    if (changed) CompositorWake();
    return 0;
}

int64_t TrayNextInput(const Process& proc, uint64_t address)
{
    TrayInput input{};
    {
        Lock lock;
        if (!TrayChild(proc)) return -1;
        ClaimTray(proc);
        if (SessionLocked() || !WmGetTaskbarMedia() || g_mediaLockEpoch != SessionLockCaptureEpoch())
            ForgetPanelActions();
        if (!g_trayCount) return -11;
        input = g_trayInput[g_trayHead];
        g_trayHead = (g_trayHead + 1) % 32;
        --g_trayCount;
    }
    return CopyToUser(address, &input, sizeof(input)) ? 0 : -14;
}

bool RobotChild(const Process& proc)
{
    return !proc.userNamespace && proc.euid == DesktopUid && g_pid &&
           proc.parentPid == g_pid && proc.pid != g_trayPid &&
           (!g_robotPid || (proc.pid == g_robotPid && proc.incarnation == g_robotIncarnation));
}

bool ValidRobotActivity(const RobotActivity& row)
{
    return TrayString(row.agent) && TrayString(row.session) && TrayString(row.step) && TrayString(row.status);
}

bool ValidRobot(const RobotWorkerView& view)
{
    if (view.paired > 1 || view.observed > 1 || view.listener > RobotListener::Online ||
        view.receipt > RobotReceipt::Read || view.queueCount > RobotActivityRows ||
        view.recentCount > RobotActivityRows || view.messageCount > RobotMessages ||
        view.blockerCount > RobotBlockers || view.queueCount > view.queueTotal ||
        view.threadAvailable > 1 || view.state > RobotMachine::Decision ||
        view.activeCount > RobotActivityRows || view.activeCount > view.activeTotal ||
        view.readyCount > RobotReadyRows || view.readyCount > view.readyTotal ||
        !TrayString(view.machine))
        return false;
    for (const auto reserved : view.reserved) if (reserved) return false;
    for (const auto& row : view.holders) if (!ValidRobotActivity(row)) return false;
    for (const auto& row : view.queue) if (!ValidRobotActivity(row)) return false;
    for (const auto& row : view.recent) if (!ValidRobotActivity(row)) return false;
    for (const auto& row : view.active) if (!ValidRobotActivity(row)) return false;
    for (const auto& row : view.ready) if (!ValidRobotActivity(row)) return false;
    for (const auto& row : view.messages) {
        if (row.incoming > 1 || row.read > 1 || row.clipped > 1 ||
            !TrayString(row.text) || !TrayString(row.clock) || !TrayString(row.id)) return false;
        for (const auto reserved : row.reserved) if (reserved) return false;
    }
    for (const auto& row : view.blockers)
        if (row.kind > RobotBlockerKind::Decision || row.reserved ||
            !TrayString(row.reason) || !TrayString(row.decision)) return false;
    return true;
}

int64_t RobotExchange(const Process& proc, ShellServiceOp op, uint64_t payload, uint64_t bytes)
{
    {
        Lock lock;
        if (!RobotChild(proc)) return -1;
    }
    if (op == ShellServiceOp::RobotPublish) {
        if (bytes != sizeof(RobotWorkerView)) return -22;
        auto* view = static_cast<RobotWorkerView*>(kmalloc(sizeof(RobotWorkerView)));
        if (!view) return -12;
        int64_t result = 0;
        bool changed = false;
        if (!CopyFromUser(view, payload, sizeof(*view))) result = -14;
        else if (!ValidRobot(*view)) result = -22;
        else {
            Lock lock;
            if (!RobotChild(proc)) result = -1;
            else {
                g_robotPid = proc.pid;
                g_robotIncarnation = proc.incarnation;
                if (view->action == g_robotRequest.action) {
                    g_robotRequest.kind = RobotAction::None;
                    g_robotRequest.argument[0] = 0;
                }
                changed = memcmp(&g_robotStaged, view, sizeof(*view));
                if (changed) {
                    memcpy(&g_robotStaged, view, sizeof(*view));
                    g_robotPending = true;
                    __atomic_store_n(&g_adoptionPending, true, __ATOMIC_RELEASE);
                }
            }
        }
        kfree(view);
        if (changed) CompositorWake();
        return result;
    }
    if (bytes != sizeof(RobotRequest)) return -22;
    RobotRequest request{};
    {
        Lock lock;
        if (!RobotChild(proc)) return -1;
        g_robotPid = proc.pid;
        g_robotIncarnation = proc.incarnation;
        request = g_robotRequest;
    }
    return CopyToUser(payload, &request, sizeof(request)) ? 0 : -14;
}

} // namespace

const RobotWorkerView& ShellServiceRobot() { return g_robot; }

bool ShellServiceSendRobot(RobotRequest& request)
{
    if (!request.id[0]) {
        uint8_t random[16];
        if (!StrongRandomBytes(random, sizeof(random))) return false;
        constexpr char hex[] = "0123456789abcdef";
        for (unsigned i = 0; i < sizeof(random); ++i) {
            request.id[2*i] = hex[random[i] >> 4];
            request.id[2*i+1] = hex[random[i] & 15];
        }
    }
    Lock lock;
    if (!g_robotPid || !g_robot.paired) return false;
    request.attempt = ++g_robotAttempt;
    g_robotRequest.attempt = request.attempt;
    memcpy(g_robotRequest.id, request.id, sizeof(request.id));
    memcpy(g_robotRequest.draft, request.draft, sizeof(request.draft));
    return true;
}

bool ShellServiceRobotAction(RobotAction kind, const char* argument)
{
    if (!argument || !*argument || kind == RobotAction::None) return false;
    size_t length = 0;
    while (length < sizeof(g_robotRequest.argument) && argument[length]) ++length;
    if (length == sizeof(g_robotRequest.argument)) return false;
    Lock lock;
    if (!g_robotPid || !g_robot.paired || g_robotRequest.kind != RobotAction::None) return false;
    g_robotRequest.kind = kind;
    g_robotRequest.action = ++g_robotAction;
    memcpy(g_robotRequest.argument, argument, length + 1);
    return true;
}

bool ShellServiceHasSession()
{
    return __atomic_load_n(&g_registered,__ATOMIC_ACQUIRE);
}

bool ShellServiceTaskbarReady()
{
    if (!ShellServiceHasSession()) return false;
    Lock lock;
    return g_pid && g_shell->slots[unsigned(WmShellSurfaceKind::Taskbar)].active &&
        OwnerAlive(g_pid, g_incarnation);
}

bool ShellServiceAllowsWindowCapture(const Process& proc)
{
    if (proc.isThread || proc.euid || proc.userNamespace || !IsShellExecutable(proc)) return false;
    Lock lock;
    return g_pid && SameOwner(proc);
}

const ChromeTrayState& ShellServiceTrayState() { return g_tray; }
const MediaPanelSnapshot& ShellServiceMediaPanel()
{
    static const MediaPanelSnapshot empty{};
    // Active panel is compositor-owned. Settings/lock changes hide it even
    // before the next adoption frame.
    return WmGetTaskbarMedia() && !SessionLocked() && __atomic_load_n(&g_mediaVisible, __ATOMIC_ACQUIRE) &&
        g_mediaActiveEpoch == SessionLockCaptureEpoch() ? g_media : empty;
}
void ShellServiceInvalidateMedia()
{
    if (!ShellServiceHasSession()) return;
    Lock lock;
    ClearMediaStaged();
}
static void QueuePanelAction(uint32_t generation, MediaPanelAction action)
{
    Lock lock;
    if (!g_trayPid || !g_mediaCompatible || !MediaPanelQueueRoom(g_trayCount) ||
        !WmGetTaskbarMedia() || SessionLocked() || g_mediaLockEpoch != SessionLockCaptureEpoch() ||
        generation != g_media.generation || generation != g_mediaStaged.generation ||
        !MediaActionAllowed(g_media, action) || !MediaActionAllowed(g_mediaStaged, action)) return;
    g_trayInput[(g_trayHead + g_trayCount) % 32] = {TrayInputKind::MediaPanelAction, generation, int32_t(action), 0, 0};
    ++g_trayCount;
}

bool ShellServiceQueueMediaKey(uint8_t code)
{
    Lock lock;
    if (!g_trayPid || !g_trayMediaPlayers || g_trayCount == 32) return false;
    g_trayInput[(g_trayHead + g_trayCount) % 32] = {TrayInputKind::MediaKey, 0, int32_t(code), 0, 0};
    ++g_trayCount;
    return true;
}

void ShellServiceQueueTrayInput(const TrayInput& input)
{
    Lock lock;
    if (!g_trayPid || g_trayCount == 32) return;
    g_trayInput[(g_trayHead + g_trayCount) % 32] = input;
    ++g_trayCount;
}

void ShellServiceBeginFrame(uint64_t now)
{
    if (!__atomic_load_n(&g_registered, __ATOMIC_ACQUIRE)) return;
    const bool checkOwner = now >= g_ownerCheck;
    if (!checkOwner && !__atomic_load_n(&g_adoptionPending, __ATOMIC_ACQUIRE)) return;

    Submission* retired[KindCount * 2]{};
    unsigned count = 0;
    {
        Lock lock;
        if (SessionLocked() || !WmGetTaskbarMedia() || g_mediaLockEpoch != SessionLockCaptureEpoch()) {
            if (g_mediaStaged.generation || g_media.generation) ClearMediaStaged();
            g_media = {};
        }
        if (checkOwner) {
            g_ownerCheck = now + 50;
            if (g_pid && !OwnerAlive(g_pid, g_incarnation)) {
                ClearTray();
                g_pid = 0;
                g_incarnation = 0;
                __atomic_store_n(&g_registered, false, __ATOMIC_RELEASE);
                for (auto& slot : g_shell->slots) {
                    retired[count++] = slot.active;
                    retired[count++] = slot.staged;
                    slot.active = slot.staged = nullptr;
                    slot.requested = slot.offered = 0;
                    slot.visible = false;
                }
            } else if (g_trayPid && !OwnerAlive(g_trayPid, g_trayIncarnation)) {
                ClearTray();
            }
            if (!g_pid || (g_robotPid && !OwnerAlive(g_robotPid, g_robotIncarnation))) {
                memset(&g_robot, 0, sizeof(g_robot));
                memset(&g_robotStaged, 0, sizeof(g_robotStaged));
                g_robotPending = false;
                g_robotPid = 0;
                g_robotIncarnation = 0;
            }
        }
        if (__atomic_exchange_n(&g_adoptionPending, false, __ATOMIC_ACQ_REL)) {
            if (g_robotPending) {
                g_robot = g_robotStaged;
                g_robotPending = false;
            }
            if (g_trayPending) {
                g_tray = g_trayStaged;
                g_trayPending = false;
            }
            for (auto& slot : g_shell->slots) if (slot.staged) {
                retired[count++] = slot.active;
                slot.active = slot.staged;
                slot.staged = nullptr;
            }
        }
        // The owner check runs every 50 ms even when no new submissions arrive.
        // Revisit a deferred generation there, coalescing intervening updates.
        if (g_mediaPending && g_mediaAdoption.Ready(now, g_mediaStaged.generation)) {
            g_media = g_mediaStaged;
            g_mediaActiveEpoch = g_mediaLockEpoch;
            g_mediaActiveIncarnation = g_trayIncarnation;
            __atomic_store_n(&g_mediaVisible, g_media.generation != 0, __ATOMIC_RELEASE);
            if (g_media.generation) g_mediaAdoption.Changed(now);
            g_mediaPending = false;
        }
    }
    for (unsigned i = 0; i < count; ++i) kfree(retired[i]);
}

static uint64_t CaptureModel(const WmShellSurface& surface, uint32_t width, uint32_t height,
                             uint64_t now, int32_t mx, int32_t my, bool visible)
{
    if (!__atomic_load_n(&g_registered, __ATOMIC_ACQUIRE)) return 0;
    auto& slot = g_shell->slots[unsigned(surface.kind)];
    const auto config = WmCaptureShellConfig();
    uint64_t style = (WmBackdropStyleVersion() * 0x100000001b3ull) ^
                           (uint64_t(config.metrics.percent) << 32) ^
                           (uint64_t(config.glass) << 16) ^ config.materialOpacity;
    // Theme settings include custom RGB and can change without a geometry
    // change. Reject lists built with a different palette.
    const auto* palette = reinterpret_cast<const unsigned char*>(&config.palette);
    for (size_t i = 0; i < sizeof(config.palette); ++i) style = (style ^ palette[i]) * 0x100000001b3ull;
    // Never pair new hit targets with a previously submitted toast.
    if (surface.kind == WmShellSurfaceKind::Notification || surface.kind == WmShellSurfaceKind::NotificationHistory)
        style = (style ^ WmNotificationKey()) * 0x100000001b3ull;
    if (surface.kind == WmShellSurfaceKind::Taskbar && ShellServiceMediaPanel().generation)
        style = ((style ^ ShellServiceMediaPanel().generation) * 0x100000001b3ull ^
                 g_mediaActiveIncarnation) * 0x100000001b3ull;
    const Geometry geometry{surface, width, height, style};
    const bool changedGeometry = !slot.requested || !SameGeometry(slot.requestedGeometry, geometry);
    const auto input = InputLatestSequence();
    // Keep input-driven changes immediate. Sample clock and telemetry at the
    // existing overlay recheck cadence while the pointer and input are idle.
    if (changedGeometry || slot.visible != visible || input != slot.lastInput || mx != slot.lastMouseX || my != slot.lastMouseY ||
        now < slot.lastSample || now - slot.lastSample >= 100) {
        if (WmCaptureShellModel(surface, width, height, now, mx, my, g_shell->capture) &&
            (changedGeometry || memcmp(&slot.model, &g_shell->capture, sizeof(g_shell->capture)))) {
            Lock lock;
            slot.model = g_shell->capture;
            slot.requestedMediaIncarnation = slot.model.media.snapshot.generation ? g_mediaActiveIncarnation : 0;
            slot.style = config;
            slot.requestedGeometry = geometry;
            slot.requested = ++g_sequence;
            WakeReader();
        }
        slot.lastSample = now;
        slot.lastInput = input;
        slot.lastMouseX = mx;
        slot.lastMouseY = my;
    }
    // Use the hidden launcher list immediately when opening captured the
    // same model. If opening changed its model, wait for that publication
    // so a previous session's scroll, hover or confirmation cannot flash.
    if (visible && !slot.visible) slot.visibleFrom = slot.requested;
    slot.visible = visible;
    const auto* ready = slot.active;
    if (!visible || !ready || !SameGeometry(ready->geometry, geometry) ||
        ready->sequence < slot.visibleFrom || ready->scale != config.metrics.percent) return 0;
    if (surface.kind == WmShellSurfaceKind::RobotFlyout && ready->robotShown[0] &&
        slot.robotRasterized == ready->sequence && now - slot.robotFirstShown >= 800 &&
        now >= slot.robotNextAck && ShellServiceRobotAction(RobotAction::Read, ready->robotShown))
        slot.robotNextAck = now + 4000;
    return ready->key;
}

namespace {
struct DetachedShell {
    ChromeShellModel model;
    ChromeShellConfig config;
    ChromeShellStorage storage;
    ChromeMaterialCache material;
    ChromeDisplayList list;
    Geometry geometry;
    uint64_t key;
    uint64_t styleKey;
    bool built;
    DetachedShell() : model{}, config{}, storage{}, material{},
        list(storage.cmds, sizeof(storage.cmds) / sizeof(*storage.cmds), storage.text, sizeof(storage.text)),
        geometry{}, key(0), styleKey(0), built(false) {}
};
// Allocated when an output first needs a kernel-built taskbar.
DetachedShell* g_detached[ShellServiceDetachedLimit] = {};

uint64_t ShellStyleKey(const ChromeShellConfig& config)
{
    uint64_t style = (WmBackdropStyleVersion() * 0x100000001b3ull) ^
                     (uint64_t(config.metrics.percent) << 32) ^
                     (uint64_t(config.glass) << 16) ^ config.materialOpacity;
    const auto* palette = reinterpret_cast<const unsigned char*>(&config.palette);
    for (size_t i = 0; i < sizeof(config.palette); ++i) style = (style ^ palette[i]) * 0x100000001b3ull;
    return style;
}
}

uint64_t ShellServiceCaptureDetached(uint32_t slot, const WmShellSurface& surface, uint32_t width, uint32_t height,
                                     uint64_t now, int32_t mx, int32_t my)
{
    if (slot >= ShellServiceDetachedLimit) return 0;
    // The compositor can build a taskbar before the shell has registered.
    // Share its compositor-thread scratch once the storage has been constructed.
    {
        Lock lock;
        if (!g_shell) g_shell = new (g_storage) ShellStorage{};
    }
    DetachedShell*& d = g_detached[slot];
    if (!d) {
        void* storage = kmalloc(sizeof(DetachedShell));
        if (!storage) return 0;
        d = new (storage) DetachedShell();
    }
    if (!WmCaptureShellModel(surface, width, height, now, mx, my, g_shell->capture)) return 0;
    const auto config = WmCaptureShellConfig();
    const uint64_t styleKey = ShellStyleKey(config);
    const Geometry geometry{surface, width, height, styleKey};
    if (d->built && d->styleKey == styleKey && SameGeometry(d->geometry, geometry) &&
        !memcmp(&d->model, &g_shell->capture, sizeof(d->model))) return d->key;
    d->model = g_shell->capture;
    d->config = config;
    d->geometry = geometry;
    d->styleKey = styleKey;
    d->list.Clear();
    // Taskbars only: BuildShellModel would link every shell builder (and
    // their assets) into the kernel image.
    if (d->model.kind != ChromeShellKind::Taskbar) { d->built = false; return 0; }
    {
        const ChromeShellModel& model = d->model;
        const ChromeStyle style = d->config.Style(Fonts(config.metrics.percent), d->material);
        ChromeTaskbarButton buttons[ChromeTaskbarButtonLimit];
        for (int i = 0; i < model.taskbar.count; ++i) {
            const auto& entry = model.entries[i];
            buttons[i] = {model.icons[i].View(), entry.label, entry.active, entry.minimized, entry.launch, entry.busy,
                          entry.initial, entry.color, entry.hasWindow};
        }
        ChromeBuildTaskbar({&model.taskbar, buttons, model.launcherOpen, model.icons[ChromeShellModel::AppsIcon].View(),
                           model.networkConnected, model.volumeControl, model.volumeAvailable, model.agentShown,
                           model.agentStale, model.telemetry.View(), model.uptimeMs, model.mouseX, model.mouseY,
                           &model.tray, model.agentBusy, model.robotUnread, model.pairingCode, &model.media}, style, d->list);
        if (model.taskbar.hud.w > 0)
            ChromeBuildCompactHud({model.taskbar.hud, model.compactTelemetry.View(), model.hudTick}, style, d->list);
    }
    d->built = !d->list.Overflowed();
    d->key = d->built ? ChromeListKey(d->list, styleKey ^ (uint64_t(width) << 32 | height)) : 0;
    return d->key;
}

void ShellServiceResetMediaFrame()
{
    for (auto& target : g_mediaFrame) target = {};
}
void ShellServiceRememberMediaFrame(uint32_t output, uint32_t width, uint32_t height, uint8_t detached)
{
    if (output >= ShellServiceDetachedLimit) return;
    auto& target = g_mediaFrame[output];
    if (detached) {
        const auto index = unsigned(detached - 1);
        const auto* view = index < ShellServiceDetachedLimit ? g_detached[index] : nullptr;
        if (view && view->built) target = {view->model.media.snapshot.generation, width, height, g_mediaActiveIncarnation, view->model.media.layout};
    } else if (g_shell) {
        const auto* list = g_shell->slots[unsigned(WmShellSurfaceKind::Taskbar)].active;
        if (list) target = {list->mediaGeneration, width, height, list->mediaIncarnation, list->mediaLayout};
    }
    if (target.width && target.height)
        g_mediaTransition[output].Presented(detached != 0, target.generation);
}
bool ShellServiceMediaTaskbarNeedsSubstitute(uint32_t output, bool multi)
{
    const uint32_t generation = ShellServiceMediaPanel().generation;
    return output < ShellServiceDetachedLimit
        ? g_mediaTransition[output].NeedsSubstitute(multi, generation)
        : multi || generation;
}
bool ShellServiceMediaPointer(uint32_t output, uint32_t width, uint32_t height,
                              const ChromeMediaPanelLayout& layout, int x, int y, bool pressed, int button)
{
    if (output >= ShellServiceDetachedLimit) return false;
    const auto& target = g_mediaFrame[output];
    const bool current = layout.bounds.contains(x, y);
    const bool selected = target.width == width && target.height == height && target.layout.bounds.contains(x, y);
    if (current && selected && pressed && button == 0 && target.generation &&
        target.generation == ShellServiceMediaPanel().generation && target.incarnation == g_mediaActiveIncarnation &&
        !memcmp(&target.layout, &layout, sizeof(layout)))
        QueuePanelAction(target.generation, MediaPanelActionAt(target.layout, x, y));
    return current || selected;
}

void ShellServiceDrawDetached(uint32_t slot, const WmShellSurface& surface, uint32_t* pixels, uint32_t stride,
                              uint32_t width, uint32_t height)
{
    if (slot >= ShellServiceDetachedLimit) return;
    const DetachedShell* d = g_detached[slot];
    if (!d || !d->built || !SameGeometry(d->geometry, {surface, width, height, d->styleKey})) return;
    if (surface.x < 0 || surface.y < 0 || uint64_t(surface.x) + surface.w > width ||
        uint64_t(surface.y) + surface.h > height) return;
    ChromeExecute(d->list, {pixels + uint64_t(surface.y) * stride + surface.x, stride, surface.w, surface.h,
                            surface.x - surface.popupShiftX, surface.y}, Fonts(d->config.metrics.percent));
}


uint64_t ShellServiceCapture(const WmShellSurface& surface, uint32_t width, uint32_t height,
                             uint64_t now, int32_t mx, int32_t my)
{
    return CaptureModel(surface, width, height, now, mx, my, true);
}

bool ShellServiceWarmLauncher(uint32_t width, uint32_t height, uint64_t now)
{
    if (!__atomic_load_n(&g_registered, __ATOMIC_ACQUIRE)) return false;
    const auto& launcher = g_shell->slots[unsigned(WmShellSurfaceKind::Launcher)];
    if (launcher.requested && !launcher.visible && now >= launcher.lastSample &&
        now - launcher.lastSample < 100 && launcher.requestedGeometry.width == width &&
        launcher.requestedGeometry.height == height) return true;
    WmShellSurface surface{WmShellSurfaceKind::Launcher, 0, 0, 0, 0, true};
    WmLauncherGetRect(width, height, &surface.x, &surface.y, &surface.w, &surface.h);
    (void)CaptureModel(surface, width, height, now, -1, -1, false);
    return true;
}

void ShellServiceEndCapture(uint32_t kindMask)
{
    if (!__atomic_load_n(&g_registered, __ATOMIC_ACQUIRE)) return;
    for (unsigned kind = 0; kind < KindCount; ++kind) {
        auto& slot = g_shell->slots[kind];
        if ((kindMask & (1u << kind)) || !slot.requested) continue;
        Submission* active;
        Submission* staged;
        {
            Lock lock;
            active = slot.active;
            staged = slot.staged;
            slot.active = slot.staged = nullptr;
            slot.requested = slot.offered = 0;
            slot.visible = false;
        }
        kfree(active);
        kfree(staged);
    }
}

void ShellServiceDraw(const WmShellSurface& surface, uint32_t* pixels, uint32_t stride,
                      uint32_t width, uint32_t height)
{
    auto& slot = g_shell->slots[unsigned(surface.kind)];
    const auto* list = slot.active;
    if (!list || !SameGeometry(list->geometry, {surface, width, height, list->geometry.style})) return;
    if (surface.x < 0 || surface.y < 0 || uint64_t(surface.x) + surface.w > width ||
        uint64_t(surface.y) + surface.h > height) return;
    ChromeDisplayList view(list->cmds, list->count, list->text, list->textBytes, list->count, list->textBytes);
    ChromeExecute(view, {pixels + uint64_t(surface.y) * stride + surface.x, stride, surface.w, surface.h,
                         surface.x - surface.popupShiftX, surface.y}, Fonts(list->scale));
    // Match the rendered list to its offered model, never the worker's newer
    // inbox state. CaptureModel will acknowledge only if this list is still
    // visible after the dwell. Hidden or superseded lists cannot queue reads.
    if (surface.kind == WmShellSurfaceKind::RobotFlyout && slot.visible &&
        list->robotShown[0] && slot.robotRasterized != list->sequence) {
        slot.robotRasterized = list->sequence;
        slot.robotFirstShown = ApicTickCount();
        slot.robotNextAck = 0;
        CompositorWake();
    }
}

int64_t ShellServiceSyscallInvoke(uint64_t op, uint64_t exchange, uint64_t payload,
                                 uint64_t bytes, uint64_t reserved1, uint64_t reserved2)
{
    auto* proc = ProcessCurrent();
    if (!proc || proc->isThread) return -1;
    if (op == BROOK_SHELL_NOTICE_EVENT) {
        if (!SystemNotificationsEnabled()) return -95;
        if (payload || bytes || reserved1 || reserved2) return -22;
        if (proc->userNamespace) return -1;
        if (exchange == BROOK_NOTICE_GLASS_FALLBACK) {
            const bool bootSupervisor = proc->lifecycleRole == ProcessLifecycleRole::Service &&
#if defined(BROOK_GENERIC_INSTALL)
                IsCheckedDesktopExecutable(*proc, GenericInstalledSupervisorPath);
#else
                (!strcmp(proc->exePath, "/boot/VKSUP.ELF") || !strcmp(proc->exePath, "/BOOT/VKSUP.ELF"));
#endif
            if (!bootSupervisor) return -1;
            SystemNoticePublish({0x474c5353u,SystemNoticeSeverity::Warning,
                {0,0,"Brook","Software composition active","Glass could not start on this configuration",{}},
                nullptr,9000});
            return 0;
        }
        if (exchange != BROOK_NOTICE_PROFILE_APPLIED && exchange != BROOK_NOTICE_PROFILE_ROLLED_BACK)
            return -22;
        if (proc->euid) return -1;
        SystemNotice notice{0x50524f46u,SystemNoticeSeverity::Info,
            {0,0,"Brook","Software profile updated","The desktop is using the new profile",{}},nullptr,7000};
        if (exchange == BROOK_NOTICE_PROFILE_ROLLED_BACK) {
            strcpy(notice.content.title,"Software profile rolled back");
            strcpy(notice.content.body,"The previous profile is active");
        }
        SystemNoticePublish(notice);
        return 0;
    }
    if (op == uint64_t(ShellServiceOp::SystemNoticePost) ||
        op == uint64_t(ShellServiceOp::SystemNoticeQuery)) {
        if (proc->euid || proc->userNamespace) return -1;
        if (!SystemNotificationsEnabled()) return -95;
        if (!payload || reserved1 || reserved2) return -22;
        KernelOperationGuard guard(proc);
        if (op == uint64_t(ShellServiceOp::SystemNoticeQuery)) {
            if (!exchange || (exchange >> 32) || bytes != sizeof(ShellSystemNoticeResult)) return -22;
            ShellSystemNoticeResult state{};
            if (!SystemNoticeResult(uint32_t(exchange), state.result)) return -2;
            return CopyToUser(payload, &state, sizeof(state)) ? 0 : -14;
        }
        if (exchange || bytes != sizeof(ShellSystemNotice)) return -22;
        ShellSystemNotice request{};
        if (!CopyFromUser(&request, payload, sizeof(request))) return -14;
        const auto& view = request.notice;
        if (!request.key || SystemNoticeId(request.key) || view.id ||
            request.severity > unsigned(SystemNoticeSeverity::Critical) ||
            view.actionCount > NoticeActionLimit || !view.title[0] ||
            !TrayString(view.app) || !TrayString(view.title) || !TrayString(view.body)) return -22;
        for (uint32_t i = 0; i < view.actionCount; ++i)
            if (!view.actions[i][0] || !TrayString(view.actions[i])) return -22;
        const auto id = SystemNoticePublish({request.key | 0x80000000u,
                                             SystemNoticeSeverity(request.severity), view, nullptr});
        return id ? int64_t(id) : -28;
    }
    if (op == uint64_t(ShellServiceOp::RobotPublish) || op == uint64_t(ShellServiceOp::RobotRequest)) {
        if (exchange || !payload || reserved1 || reserved2) return -22;
        KernelOperationGuard guard(proc);
        return RobotExchange(*proc, ShellServiceOp(op), payload, bytes);
    }
    const bool tray = op == uint64_t(ShellServiceOp::TrayPublish) ||
                      op == uint64_t(ShellServiceOp::TrayNextInput) ||
                      op == uint64_t(ShellServiceOp::TrayMediaPlayers) ||
                      op == uint64_t(ShellServiceOp::TrayMediaPanel) ||
                      op == uint64_t(ShellServiceOp::TrayMediaClear) ||
                      op == uint64_t(ShellServiceOp::TrayMediaAvailable);
    if (tray ? proc->euid != DesktopUid : proc->euid != 0) return -1;
    if (!IsShellExecutable(*proc)) {
        if (op == uint64_t(ShellServiceOp::Register))
            SerialPrintf("CLEARWATER_SHELL_REJECT pid=%u executable=%s\n", proc->pid, proc->exePath);
        return -1;
    }
    if (op != uint64_t(ShellServiceOp::Register) && (reserved1 || reserved2)) return -22;
    if (op == uint64_t(ShellServiceOp::TrayMediaPlayers)) {
        if (exchange || payload || bytes > 64) return -22;
        Lock lock;
        if (!TrayChild(*proc)) return -1;
        ClaimTray(*proc);
        g_trayMediaPlayers = uint32_t(bytes);
        return 0;
    }
    if (op == uint64_t(ShellServiceOp::TrayMediaAvailable) || op == uint64_t(ShellServiceOp::TrayMediaClear)) {
        if (exchange || payload || bytes) return -22;
        bool changed;
        {
            Lock lock;
            if (!TrayChild(*proc) || !g_mediaCompatible) return -1;
            if (op == uint64_t(ShellServiceOp::TrayMediaAvailable)) return WmGetTaskbarMedia() && !SessionLocked();
            ClaimTray(*proc);
            changed = ClearMediaStaged();
        }
        if (changed) CompositorWake();
        return 0;
    }
    if (tray) {
        if (exchange || !payload) return -22;
        {
            Lock lock;
            if (!TrayChild(*proc)) return -1;
        }
        KernelOperationGuard guard(proc);
        if (op == uint64_t(ShellServiceOp::TrayMediaPanel))
            return bytes == sizeof(MediaPanelSnapshot) ? PublishMedia(*proc, payload) : -22;
        if (op == uint64_t(ShellServiceOp::TrayPublish))
            return bytes == sizeof(ChromeTrayState) ? TrayPublish(*proc, payload) : -22;
        return bytes == sizeof(TrayInput) ? TrayNextInput(*proc, payload) : -22;
    }
    if (op != uint64_t(ShellServiceOp::Register) && (!exchange ||
        payload > (~uint64_t{0}) - sizeof(ShellWireList) || !payload)) return -22;
    KernelOperationGuard guard(proc);
    switch (ShellServiceOp(op)) {
    case ShellServiceOp::Register: {
        // bytes = wire version, reserved1 = the shell's schema hash,
        // reserved2 = its section count, payload = its section table.
        if (exchange) return -22;
        if (bytes != ShellServiceVersion) {
            static uint64_t loggedWire = ~uint64_t{0};
            if (__atomic_exchange_n(&loggedWire, bytes, __ATOMIC_RELAXED) != bytes)
                SerialPrintf("CLEARWATER_SHELL_WIRE_MISMATCH offered_wire=%lu required_wire=%u (%s)\n",
                             static_cast<unsigned long>(bytes), ShellServiceVersion, ShellSchemaMarker.text);
            return -71; // EPROTO
        }
        bool mediaCompatible = reserved1 == ShellSchemaHash;
        if (reserved1 != ShellSchemaHash) {
            if (!payload || !reserved2 || reserved2 > ShellSectionLimit) return -22;
            const uint32_t count = uint32_t(reserved2);
            auto* offered = static_cast<ShellSectionEntry*>(kmalloc(count * sizeof(ShellSectionEntry)));
            if (!offered) return -12;
            if (!CopyFromUser(offered, payload, count * sizeof(ShellSectionEntry))) {
                kfree(offered);
                return -14;
            }
            SanitizeShellSections(offered, count);
            // Log the differing section names once per offered schema.
            static uint64_t loggedSchema = 0;
            const bool log = __atomic_exchange_n(&loggedSchema, reserved1, __ATOMIC_RELAXED) != reserved1;
            const auto report = CompareShellSchema(offered, count, ShellLocalSections.entries,
                ShellSnapshotSectionCount, [&](ShellSectionDiff diff, const char* name, bool required,
                                               uint32_t shellSize, uint32_t kernelSize) {
                    if (log)
                        SerialPrintf("CLEARWATER_SHELL_SCHEMA %s section=%s%s shell_bytes=%u kernel_bytes=%u\n",
                                     ShellSectionDiffName(diff), name, required ? " required" : "",
                                     shellSize, kernelSize);
                });
            const auto& localMedia = ShellLocalSections.entries[ShellSnapshotSectionCount - 1];
            const auto* media = FindShellSection(localMedia, offered, count);
            mediaCompatible = media && media->size == localMedia.size && media->align == localMedia.align;
            kfree(offered);
            if (log)
                SerialPrintf("CLEARWATER_SHELL_SCHEMA_%s shell_hash=%016lx kernel_hash=%016lx missing=%u changed=%u"
                             " extra=%u required_broken=%u\n",
                             report.Compatible() ? "COMPATIBLE" : "INCOMPATIBLE",
                             static_cast<unsigned long>(reserved1), static_cast<unsigned long>(ShellSchemaHash),
                             report.missing, report.changed, report.extra, report.requiredBroken);
            if (!report.Compatible()) return -71; // EPROTO
        }
        return Register(*proc, mediaCompatible);
    }
    case ShellServiceOp::Receive:
        if (bytes < ShellSnapshotWireBytes) return -105; // ENOBUFS: the shell's buffer is too small
        return Receive(*proc, exchange, payload);
    case ShellServiceOp::Present:
        if (bytes != sizeof(ShellWireList)) return -22;
        return Present(*proc, exchange, payload);
    case ShellServiceOp::TrayPublish:
    case ShellServiceOp::TrayNextInput:
    case ShellServiceOp::TrayMediaPlayers:
    case ShellServiceOp::TrayMediaPanel:
    case ShellServiceOp::TrayMediaClear:
    case ShellServiceOp::TrayMediaAvailable:
    case ShellServiceOp::RobotPublish:
    case ShellServiceOp::RobotRequest:
    case ShellServiceOp::SystemNoticePost:
    case ShellServiceOp::NoticeEvent:
    case ShellServiceOp::SystemNoticeQuery:
        return -22;
    }
    return -22;
}

} // namespace brook
