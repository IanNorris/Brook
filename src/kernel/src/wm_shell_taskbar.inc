// Taskbar, tray indicators, volume popup and tray tooltips: state caches,
// model snapshots and hit tests. The layout and display list builders are
// freestanding (chrome_shell.cpp). Part of window.cpp's translation unit (it
// shares the WM's window list and launch state). Include only from
// window.cpp.

// ---------------------------------------------------------------------------
// Taskbar
// ---------------------------------------------------------------------------

#include "desktop_telemetry_runtime.inc"

using TaskbarLayout = ChromeTaskbarLayout;

enum class WmHudMode : uint8_t { Off, Compact, Panel };
static WmHudMode g_hudMode;
static TaskbarPopupPin g_taskbarPopupPin;
static TaskbarPopup g_preferredPinnedPopup;
static WmShellSurface WmPlacedTaskbarPopup(TaskbarPopup popup, uint32_t sw, uint32_t sh);
static TaskbarPopup WmTaskbarPopupAt(int32_t x, int32_t y, uint32_t sw, uint32_t sh);
static void WmPreferPopup(TaskbarPopup popup)
{
    if (g_preferredPinnedPopup == popup) return;
    g_preferredPinnedPopup = popup;
    CompositorMarkDirty();
    CompositorWake();
}
static void WmTogglePopupPin(TaskbarPopup popup, uint32_t owner = 0)
{
    g_taskbarPopupPin.Toggle(popup, owner);
    if (g_taskbarPopupPin.Is(popup, owner)) WmPreferPopup(popup);
    CompositorMarkDirty();
    CompositorWake();
}

static uint32_t WmVisibleTrayMenuOwner()
{
    const auto& tray = ShellServiceTrayState();
    if (!tray.menuOwner || !tray.menuCount) return 0;
    for (uint32_t i = 0; i < tray.itemCount; ++i)
        if (tray.items[i].id == tray.menuOwner) return tray.menuOwner;
    return 0;
}

static bool WmAppMenuPinned() { return g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, WmVisibleTrayMenuOwner()); }

void WmTaskbarPopupForgetMenu() { g_taskbarPopupPin.RetainAppMenu(0); }

bool WmTaskbarPopupPinned()
{
    g_taskbarPopupPin.RetainAppMenu(WmVisibleTrayMenuOwner());
    return g_taskbarPopupPin.Any();
}

// Debug-bridge agent indicator cache (see WmAgentIndicatorRefresh).
static bool g_agentIndicatorBusy = false;
static uint8_t g_agentIndicatorState = 0; // BridgePresenceState
static uint32_t g_agentIndicatorPeer = 0;
static uint64_t g_agentIndicatorSilentMs = 0;

// Window indexes are nonnegative and launch feedback is in -10..-17.
// Pin targets and their page-only counterparts use disjoint ranges.
static constexpr int TaskbarPinBase = -1000, TaskbarPinPageBase = -1100;

static int TaskbarPinIndex(int target, int base = TaskbarPinBase)
{
    if (target > base || target <= base - int(TaskbarPins::Capacity)) return -1;
    return base - target;
}

static int TaskbarPrimaryWindow(const LauncherSnapshot& catalog, const LauncherItem& item)
{
    int result = -1;
    for (unsigned i = 0; i < WM_MAX_WINDOWS; ++i) {
        const auto& w = g_windows[i];
        if (!w.proc || !w.visible || !w.focusable) continue;
        if (!w.taskbarCatalogId[0] && !LauncherWindowIdentityRank(item, w.appId)) continue;
        if (FindLauncherWindowItem(catalog.items, catalog.count, w.taskbarCatalogId, w.appId) != &item) continue;
        if (w.focused) return int(i);
        if (result < 0 || w.zOrder > g_windows[result].zOrder) result = int(i);
    }
    return result;
}

static const LauncherItem* TaskbarPinItem(const LauncherSnapshot& catalog, unsigned pin)
{
    return TaskbarCatalogItem(catalog, g_launcherModel.DesktopPins().Key(pin));
}

static bool WmTaskbarHandlePin(int target)
{
    const int page = TaskbarPinIndex(target, TaskbarPinPageBase);
    if (page >= 0) {
        g_taskbarPageTarget = TaskbarPinBase - page;
        CompositorMarkDirty();
        return true;
    }
    const int pin = TaskbarPinIndex(target);
    if (pin < 0) return false;
    LauncherReadGuard reader;
    const auto& catalog = reader.get();
    const auto* item = TaskbarPinItem(catalog, unsigned(pin));
    if (!item) return true;
    {
        VfbGuard guard;
        const int window = TaskbarPrimaryWindow(catalog, *item);
        if (window >= 0) {
            Window& w = g_windows[window];
            if (w.docked) {
                if (DockActivateWindowLocked(window)) PointerActivateLocked(window);
            } else if (w.focused && !w.minimized) MinimizeWindowLocked(window);
            else {
                if (w.minimized) RestoreWindowLocked(window);
                else FocusWindowLocked(window);
                PointerActivateLocked(window);
            }
            return true;
        }
    }
    uint64_t token = 0;
    bool coalesced = false;
    if (!AdmitLauncherItem(catalog, int(item - catalog.items), false, &token, &coalesced))
        g_taskbarPageTarget = target;
    g_launcherOpen = false;
    return true;
}

static TaskbarLayout GetTaskbarLayout(uint32_t screenW, uint32_t screenH)
{
    const auto clock = RtcReadTaskbarClock();
    // Build label: the payload name (e.g. "dell-int51-20261119") when the
    // boot has one, else the short commit. The tooltip has the detail.
    char buildText[48]{};
    if (g_buildChip) {
        if (g_buildPayloadId[0]) WmStrCopy(buildText, g_buildPayloadId, sizeof(buildText));
        else {
            WmStrCopy(buildText, BuildGitHash(), sizeof(buildText));
            for (char* p = buildText; *p; ++p) if (*p == '+') { *p = 0; break; }
        }
    }
    int ids[ChromeTaskbarButtonLimit], total = 0, focused = 0;
    const char* labels[ChromeTaskbarButtonLimit];
    bool primary[WM_MAX_WINDOWS]{};
    const LauncherItem* shownPins[TaskbarPins::Capacity]{};
    LauncherReadGuard reader;
    const auto& catalog = reader.get();
    for (unsigned pin = 0; pin < g_launcherModel.DesktopPins().Count(); ++pin) {
        const auto* item = shownPins[pin] = TaskbarPinItem(catalog, pin);
        if (!item) continue;
        const int target = TaskbarPinBase - int(pin);
        const int window = TaskbarPrimaryWindow(catalog, *item);
        if (window >= 0) {
            primary[window] = true;
            if (g_windows[window].focused) focused = total;
        }
        ids[total] = target;
        labels[total++] = nullptr;
    }
    for (uint32_t i = 0; i < WM_MAX_WINDOWS; ++i)
    {
        const Window& w = g_windows[i];
        if (!w.proc || !w.visible || !w.focusable || w.docked || primary[i]) continue;
        if (w.focused) focused = total;
        labels[total] = CaptureShellLabel(w.captureExcluded, WindowDisplayTitle(w));
        ids[total++] = static_cast<int>(i);
    }
    SpinLockAcquire(&g_launchLock);
    for (unsigned i = 0; i < LaunchFeedbackTable::Capacity; ++i) {
        const auto& launch = g_launches.entries[i];
        if (!launch.present()) continue;
        bool represented = false;
        for (const auto* pin : shownPins)
            represented |= pin && !strcmp(pin->catalogId, launch.identity);
        if (represented) continue;
        labels[total] = nullptr; // launch feedback: icon only
        ids[total++] = -10 - static_cast<int>(i);
    }
    SpinLockRelease(&g_launchLock);
    for (int i = 0; i < total; ++i)
        if (ids[i] == g_taskbarPageTarget) focused = i;
    return ChromeTaskbarLayoutFor(WmChromeStyle(), screenW, screenH, clock,
                                  true,
                                  WmGetTaskbarMetrics(), ids, total, focused, buildText, g_hudMode == WmHudMode::Compact,
                                  labels, ShellServiceTrayState().itemCount, ShutdownRestartPromptStatus().pending,
                                  SystemNotificationsEnabled() &&
                                      (SystemNoticeHasHistory() || ShellServiceTrayState().historyCount));
}

// Network indicator. The compositor thread refreshes this cache at most once
// per second from already-maintained stack state (primary interface address,
// plus the driver's software failure flag); taskbar rendering only reads it.
// No NIC register is touched here. Address 0 means disconnected.
static uint32_t g_netIndicatorAddress = 0;
static uint64_t g_netIndicatorTick = 0;
static bool g_netIndicatorSampled = false;

bool WmNetworkIndicatorRefresh(uint64_t now)
{
    if (g_netIndicatorSampled && now - g_netIndicatorTick < 1000) return false;
    g_netIndicatorSampled = true;
    g_netIndicatorTick = now;
    uint32_t address = 0;
    if (NetIf* nif = NetGetIf()) {
        address = __atomic_load_n(&nif->ipAddr, __ATOMIC_RELAXED);
        NetDriverSnapshot driver{};
        if (address && nif->snapshot && nif->snapshot(nif, &driver) && driver.failed) address = 0;
    }
    const uint32_t previous = __atomic_exchange_n(&g_netIndicatorAddress, address, __ATOMIC_ACQ_REL);
    if (previous == address) return false;
    const uint8_t* octet = reinterpret_cast<const uint8_t*>(&address);
    if (address) SerialPrintf("WM: network indicator connected %u.%u.%u.%u\n", octet[0], octet[1], octet[2], octet[3]);
    else SerialPuts("WM: network indicator disconnected\n");
    return true;
}

// Debug-bridge agent indicator. The guest sees only its own debug listener:
// heartbeats ("bridge presence beat") from a long-lived MCP bridge attach,
// other framed requests from that peer refresh, and an explicit detach
// clears. Silence beyond the stale threshold shows a warning variant; ten
// minutes of silence clears it. The compositor thread samples once per
// second (one short spinlock); taskbar rendering reads only this cache.
bool WmAgentIndicatorRefresh(uint64_t now)
{
    static uint64_t lastTick = 0;
    static bool sampled = false;
    if (sampled && now - lastTick < 1000) return false;
    sampled = true;
    lastTick = now;
    const BridgePresenceView view = DebugPresenceSnapshot(now);
    const uint8_t state = static_cast<uint8_t>(view.state);
    __atomic_store_n(&g_agentIndicatorPeer, view.peer, __ATOMIC_RELAXED);
    __atomic_store_n(&g_agentIndicatorSilentMs, view.silentMs, __ATOMIC_RELAXED);
    NamedPresenceSnapshot named{};
    DebugNamedPresenceSnapshot(now, named);
    const auto& observed = ShellServiceRobot();
    const bool busy = view.busy || named.busy || observed.holders[0].agent[0] || observed.holders[1].agent[0];
    const bool busyChanged = __atomic_exchange_n(&g_agentIndicatorBusy, busy, __ATOMIC_ACQ_REL) != busy;
    const uint8_t previous = __atomic_exchange_n(&g_agentIndicatorState, state, __ATOMIC_ACQ_REL);
    if (previous == state) return busyChanged;
    const uint8_t* o = reinterpret_cast<const uint8_t*>(&view.peer);
    SerialPrintf("WM: agent indicator %s peer=%u.%u.%u.%u silent_ms=%u\n", BridgePresenceStateName(view.state),
                 o[0], o[1], o[2], o[3], static_cast<uint32_t>(view.silentMs));
    return true;
}

static void AgentIndicatorTooltip(char (&text)[48])
{
    const uint8_t state = __atomic_load_n(&g_agentIndicatorState, __ATOMIC_ACQUIRE);
    const uint32_t peer = __atomic_load_n(&g_agentIndicatorPeer, __ATOMIC_RELAXED);
    auto append = [&](const char* part) {
        const size_t n = strlen(text);
        WmStrCopy(text + n, part, sizeof(text) - n);
    };
    auto number = [&](uint64_t value) {
        char digits[12];
        DesktopNumber(digits, static_cast<unsigned>(value));
        append(digits);
    };
    text[0] = 0;
    if (state == static_cast<uint8_t>(BridgePresenceState::Hidden)) {
        append("Agents");
        return;
    }
    if (state == static_cast<uint8_t>(BridgePresenceState::Connected)) {
        append("Agent connected from ");
        const uint8_t* o = reinterpret_cast<const uint8_t*>(&peer);
        for (int i = 0; i < 4; ++i) { number(o[i]); if (i < 3) append("."); }
        return;
    }
    // The guest can tell only that the host went quiet, not why; its own
    // link state is the one cause it can rule in.
    if (!__atomic_load_n(&g_netIndicatorAddress, __ATOMIC_ACQUIRE)) {
        WmStrCopy(text, "Agent unreachable: network down", sizeof(text));
        return;
    }
    const uint64_t seconds = __atomic_load_n(&g_agentIndicatorSilentMs, __ATOMIC_RELAXED) / 1000;
    append("Agent stopped responding ");
    if (seconds < 120) { number(seconds); append(" s ago"); }
    else { number(seconds / 60); append(" min ago"); }
}

// Taskbar volume. The control is the same atomic master gain the Settings app
// reads and writes through BROOK_SYS_AUDIO_CONTROL (AudioOutputControl and
// AudioSetUserOutputControl). The compositor thread copies it into this cache
// once per loop (two relaxed loads, no device access); rendering reads only
// the cache, so a change from either side appears on the next overlay check.
// Popup and drag state are owned by the compositor thread.
static uint32_t g_volumeControl = BROOK_AUDIO_DEFAULT;
static bool g_volumeAvailable = false;
static bool g_volumeSampled = false;
static bool g_volumePopupOpen = false;
static bool g_volumeDragging = false;

bool WmVolumeIndicatorRefresh()
{
    const uint32_t control = AudioOutputControl();
    const bool available = AudioAvailable();
    if (g_volumeSampled && control == g_volumeControl && available == g_volumeAvailable) return false;
    g_volumeSampled = true;
    g_volumeControl = control;
    g_volumeAvailable = available;
    return true;
}

// Volume-change feedback ("pop", src/kernel/assets/README.md). Played once at
// the new level through a short kernel-owned mixer stream, so it follows the
// master volume and mute; policy in volume_feedback.h. Compositor thread only.
extern "C" const uint8_t g_volumePopPcm[], g_volumePopPcmEnd[];
static VolumeFeedback g_volumeFeedback;
static uint32_t g_volumeFeedbackSerial = 0, g_volumeFeedbackControl = 0;
static bool g_volumeFeedbackPrimed = false;
static AudioStreamId g_volumePopStream = 0;
static uint64_t g_volumePopStartMs = 0;

static void WmVolumePopPlay(uint64_t nowMs)
{
    if (!AudioAvailable()) return;
    const auto* pcm = reinterpret_cast<const int16_t*>(g_volumePopPcm);
    const uint32_t frames = static_cast<uint32_t>((g_volumePopPcmEnd - g_volumePopPcm) / MIXER_FRAME_BYTES);
    if (!frames) return;
    if (g_volumePopStream && !AudioMixerReset(g_volumePopStream)) { AudioMixerClose(g_volumePopStream); g_volumePopStream = 0; }
    if (!g_volumePopStream) g_volumePopStream = AudioMixerOpenCue();
    if (!g_volumePopStream) return; // all mixer slots in use: skip the cue
    AudioMixerSubmit(pcm, frames, g_volumePopStream);
    g_volumePopStartMs = nowMs;
}

static void WmVolumeKeyPopupTick(uint64_t nowMs);
static void WmVolumeShowBriefPopup(uint64_t nowMs);
void WmVolumeFeedbackTick(uint64_t nowMs)
{
    static uint32_t hardwareSerial = 0;
    const uint32_t nextHardwareSerial = AudioHardwareOutputControlSerial();
    const uint32_t serial = AudioUserOutputControlSerial();
    const uint32_t control = AudioOutputControl();
    if (!g_volumeFeedbackPrimed) {
        g_volumeFeedbackPrimed = true; g_volumeFeedbackSerial = serial; g_volumeFeedbackControl = control;
        hardwareSerial = nextHardwareSerial;
        return;
    }
    if (serial != g_volumeFeedbackSerial) {
        g_volumeFeedback.Change(g_volumeFeedbackControl, control);
        g_volumeFeedbackSerial = serial;
    }
    g_volumeFeedbackControl = control;
    if (hardwareSerial != nextHardwareSerial) {
        hardwareSerial = nextHardwareSerial;
        g_volumeControl = control;
        WmVolumeShowBriefPopup(nowMs);
        CompositorMarkDirty();
    }
    if (g_volumeFeedback.Tick(nowMs)) WmVolumePopPlay(nowMs);
    WmVolumeKeyPopupTick(nowMs);
    // Release the slot once the 80 ms clip has certainly drained.
    if (g_volumePopStream && nowMs - g_volumePopStartMs > 1000) { AudioMixerClose(g_volumePopStream); g_volumePopStream = 0; }
}

static void WmVolumeApply(uint32_t control)
{
    control &= 0x17fu;
    if (control == g_volumeControl || !AudioSetUserOutputControl(control)) return;
    g_volumeControl = AudioOutputControl();
    SerialPrintf("WM: volume %u%s\n", brook_audio_volume(g_volumeControl),
                 (g_volumeControl & BROOK_AUDIO_MUTED) ? " muted" : "");
}

static TaskbarVolumePopupLayout WmVolumePopupLayout(uint32_t screenW, uint32_t screenH)
{
    const TaskbarLayout t = GetTaskbarLayout(screenW, screenH);
    return TaskbarVolumePopup(WmDesktopMetrics(), t.volume, t.y, static_cast<int>(screenW), ChromeVolumeValueWidth(WmChromeStyle()));
}

static bool WmVolumeIconContains(int32_t mx, int32_t my, uint32_t screenW, uint32_t screenH)
{
    return GetTaskbarLayout(screenW, screenH).volume.contains(mx, my);
}

bool WmVolumePopupVisible() { return g_volumePopupOpen; }

// Volume keys show the popup as an OSD for a moment. Only an OSD opened by a
// key closes itself; touching it with the pointer makes it an ordinary popup.
static bool g_volumeKeyPopup = false;
static uint64_t g_volumeKeyPopupUntilMs = 0;
static constexpr uint64_t VolumeKeyPopupMs = 1500;

void WmVolumePopupClose()
{
    if (g_taskbarPopupPin.Is(TaskbarPopup::Volume)) return;
    g_volumePopupOpen = false;
    g_volumeDragging = false;
    g_volumeKeyPopup = false;
}

static void WmVolumeShowBriefPopup(uint64_t now)
{
    if (g_volumePopupOpen) {
        if (g_volumeKeyPopup) g_volumeKeyPopupUntilMs = now + VolumeKeyPopupMs;
        return;
    }
    // Not over a fullscreen or pointer-captured game, nor the launcher.
    if (WmTaskbarHidden() || WmPointerCaptureActive() || WmLauncherVisible()) return;
    WmTrayFlyoutClose();
    g_volumePopupOpen = true;
    g_volumeKeyPopup = true;
    g_volumeKeyPopupUntilMs = now + VolumeKeyPopupMs;
}

void WmVolumeKey(int direction)
{
    const uint32_t current = AudioOutputControl();
    g_volumeControl = current;  // step from the live value, not a stale cache
    WmVolumeApply(direction ? TaskbarVolumeWheel(current, direction) : TaskbarVolumeToggleMute(current));
    WmVolumeShowBriefPopup(ApicTickCount());
}

static void WmVolumeKeyPopupTick(uint64_t nowMs)
{
    if (!g_volumeKeyPopup) return;
    if (!g_volumePopupOpen) { g_volumeKeyPopup = false; return; }
    if (g_volumeDragging || g_taskbarPopupPin.Is(TaskbarPopup::Volume) || nowMs < g_volumeKeyPopupUntilMs) return;
    WmVolumePopupClose();
    CompositorMarkDirty();
}

void WmVolumePopupGetRect(uint32_t screenW, uint32_t screenH,
                          int32_t* outX, int32_t* outY, uint32_t* outW, uint32_t* outH)
{
    const auto p = WmPlacedTaskbarPopup(TaskbarPopup::Volume, screenW, screenH);
    *outX = p.x; *outY = p.y; *outW = p.w; *outH = p.h;
}

bool WmVolumeLeftPress(int32_t mx, int32_t my, uint32_t screenW, uint32_t screenH)
{
    if (WmTaskbarHidden() || (WmLauncherVisible() && WmTaskbarPopupPinned())) return false;
    g_volumeKeyPopup = false;  // the pointer took over a key-opened OSD
    if (!g_volumePopupOpen) {
        if (!WmVolumeIconContains(mx, my, screenW, screenH)) return false;
        WmLauncherClose();
        WmTrayFlyoutClose();
        g_volumePopupOpen = true;
        PointerActivationCancel();
        return true;
    }
    const bool icon = WmVolumeIconContains(mx, my, screenW, screenH);
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Volume, screenW, screenH);
    const TaskbarVolumePopupLayout l = WmVolumePopupLayout(screenW, screenH);
    const auto hit = place.w ? TaskbarVolumePopupHit(WmDesktopMetrics(), l, mx - place.popupShiftX, my)
                              : TaskbarVolumeHit::Outside;
    switch (hit) {
    case TaskbarVolumeHit::Mute: WmVolumeApply(TaskbarVolumeToggleMute(g_volumeControl)); break;
    case TaskbarVolumeHit::Slider:
        g_volumeDragging = true;
        WmVolumeApply(TaskbarVolumeSliderValue(l.track, mx - place.popupShiftX));
        break;
    case TaskbarVolumeHit::Pin:
        WmTogglePopupPin(TaskbarPopup::Volume);
        if (!g_taskbarPopupPin.Is(TaskbarPopup::Volume)) WmTrayFlyoutClose();
        break;
    case TaskbarVolumeHit::Panel: break;
    case TaskbarVolumeHit::Outside:
        if (g_taskbarPopupPin.Is(TaskbarPopup::Volume)) {
            if (icon) { WmPreferPopup(TaskbarPopup::Volume); WmTrayFlyoutClose(); }
            return icon;
        }
        if (WmTaskbarPopupAt(mx, my, screenW, screenH) != TaskbarPopup::None) return false;
        WmVolumePopupClose();
        return icon || my < int32_t(WmTaskbarTop(screenH));
    }
    return true;
}

bool WmVolumeDragActive() { return g_volumeDragging; }

void WmVolumeDrag(int32_t mx, bool held, uint32_t screenW, uint32_t screenH)
{
    if (!g_volumeDragging) return;
    if (!held || !g_volumePopupOpen) { g_volumeDragging = false; return; }
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Volume, screenW, screenH);
    if (!place.w) { g_volumeDragging = false; return; }
    WmVolumeApply(TaskbarVolumeSliderValue(WmVolumePopupLayout(screenW, screenH).track, mx - place.popupShiftX));
}

bool WmVolumeScroll(int32_t mx, int32_t my, int delta, uint32_t screenW, uint32_t screenH)
{
    if (!delta || WmTaskbarHidden()) return false;
    const auto popup = WmVolumePopupLayout(screenW, screenH);
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Volume, screenW, screenH);
    const int mxLogical = mx - place.popupShiftX;
    if (place.w && popup.pin.contains(mxLogical, my)) return false;
    const bool overPopup = place.w && popup.panel.contains(mxLogical, my);
    if (!overPopup && !WmVolumeIconContains(mx, my, screenW, screenH)) return false;
    WmVolumeApply(TaskbarVolumeWheel(g_volumeControl, delta));
    return true;
}

bool WmVolumeToggleMuteAt(int32_t mx, int32_t my, uint32_t screenW, uint32_t screenH)
{
    if (WmTaskbarHidden()) return false;
    const auto popup = WmVolumePopupLayout(screenW, screenH);
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Volume, screenW, screenH);
    const int mxLogical = mx - place.popupShiftX;
    if (place.w && popup.pin.contains(mxLogical, my)) return false;
    const bool overPopup = place.w && popup.panel.contains(mxLogical, my);
    if (!overPopup && !WmVolumeIconContains(mx, my, screenW, screenH)) return false;
    WmVolumeApply(TaskbarVolumeToggleMute(g_volumeControl));
    return true;
}

static void WmCaptureVolumePopup(uint32_t screenW, uint32_t screenH, int32_t mouseX, int32_t mouseY,
                                 ChromeShellModel& snapshot)
{
    if (!g_volumePopupOpen) return;
    snapshot.kind = ChromeShellKind::VolumePopup;
    snapshot.volume.layout = WmVolumePopupLayout(screenW, screenH);
    snapshot.volume.control = g_volumeControl;
    snapshot.volume.available = g_volumeAvailable;
    snapshot.volume.dragging = g_volumeDragging;
    snapshot.volume.pinned = g_taskbarPopupPin.Is(TaskbarPopup::Volume);
    const auto& layout = snapshot.volume.layout;
    const auto hover = layout.pin.contains(mouseX, mouseY) ? layout.pin :
                       layout.mute.contains(mouseX, mouseY) ? layout.mute : DesktopRect{};
    snapshot.volume.mouseX = hover.w ? hover.x : -1;
    snapshot.volume.mouseY = hover.h ? hover.y : -1;
}

using WmTrayFlyout = TaskbarPopup;
static WmTrayFlyout g_trayFlyout;
static RobotComposer g_robotChat;
static uint32_t g_diskPopupFirst;
static int32_t g_diskScrollRemainder;

bool WmDiskFlyoutSelected() { return g_trayFlyout == WmTrayFlyout::Disk; }

static ChromeDiskPopupLayout WmDiskPopupLayout(uint32_t sw, uint32_t sh)
{
    const auto bar = GetTaskbarLayout(sw, sh);
    DesktopRect anchor = bar.metrics[2];
    if (!anchor.w) {
        if (!g_taskbarPopupPin.Is(TaskbarPopup::Disk)) return {};
        // A resize or a hidden tray icon must not leave an inaccessible pin.
        anchor = {int(sw) - int(WmMetric(16)), bar.y, int(WmMetric(16)), 1};
    }
    return ChromeDiskPopupLayoutFor(WmChromeStyle(), anchor, int(sw), bar.y, DesktopDiskVolumeCount());
}

static void WmStepDiskPopup(const ChromeDiskPopupLayout& layout, int64_t step)
{
    g_diskPopupFirst = DesktopDiskPageStep(g_diskPopupFirst, DesktopDiskVolumeCount(), layout.pageRows, step);
}

bool WmDiskFlyoutScroll(int32_t x, int32_t y, int delta120, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarPopupAt(x, y, sw, sh) != TaskbarPopup::Disk) return false;
    const auto layout = WmDiskPopupLayout(sw, sh);
    const int64_t movement = g_diskScrollRemainder + int64_t(delta120);
    g_diskScrollRemainder = int32_t(movement % 120);
    WmStepDiskPopup(layout, -(movement / 120));
    return true;
}

static DesktopStatsPanel WmStatsPanel(TaskbarPopup popup)
{
    switch (popup) {
    case WmTrayFlyout::CpuMemory: return DesktopStatsPanel::CpuMemory;
    case WmTrayFlyout::Compositor: return DesktopStatsPanel::Compositor;
    case WmTrayFlyout::App: return DesktopStatsPanel::App;
    default: return DesktopStatsPanel::None;
    }
}

DesktopStatsPanel WmDetailedStatsSelected() { return WmStatsPanel(g_trayFlyout); }

static constexpr WmTrayFlyout TrayFlyouts[] = {
    WmTrayFlyout::Network, WmTrayFlyout::Temperature, WmTrayFlyout::Disk, WmTrayFlyout::CpuMemory,
    WmTrayFlyout::Compositor, WmTrayFlyout::App, WmTrayFlyout::Calendar, WmTrayFlyout::Build, WmTrayFlyout::Robot,
};
bool WmTrayFlyoutVisible()
{
    if (g_trayFlyout != WmTrayFlyout::None) return true;
    for (const auto popup : TrayFlyouts)
        if (g_taskbarPopupPin.Is(popup)) return true;
    return false;
}

static void WmBuildFeatureCancel();
void WmTrayFlyoutClose()
{
    g_robotChat.focused = false;
    WmBuildFeatureCancel();
    if (!g_taskbarPopupPin.Is(g_trayFlyout)) g_trayFlyout = WmTrayFlyout::None;
}

bool WmTaskbarSystemPopupModal()
{
    return (g_volumePopupOpen && !g_taskbarPopupPin.Is(TaskbarPopup::Volume)) ||
           (g_trayFlyout != WmTrayFlyout::None && !g_taskbarPopupPin.Is(g_trayFlyout));
}

bool WmTaskbarPopupDismissible()
{
    if (WmLauncherVisible() || WmWindowMenuOpen()) return false;
    const uint32_t owner = WmVisibleTrayMenuOwner();
    return WmTaskbarSystemPopupModal() ||
           (owner && !g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, owner) && !WmTaskbarHidden());
}

void WmTaskbarPopupDismiss()
{
    WmVolumePopupClose();
    WmTrayFlyoutClose();
    const uint32_t owner = WmVisibleTrayMenuOwner();
    if (owner && !g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, owner))
        ShellServiceQueueTrayInput({TrayInputKind::DismissMenu, owner, 0, 0, 0});
}

void WmCyclePerformanceHud()
{
    if (g_taskbarPopupPin.Is(TaskbarPopup::Performance)) return;
    g_hudMode = g_hudMode == WmHudMode::Off ? WmHudMode::Compact :
                g_hudMode == WmHudMode::Compact ? WmHudMode::Panel : WmHudMode::Off;
}

static uint32_t g_cpuFirstRow;
static int32_t g_cpuScrollRemainder, g_statsContentOffset;
static bool g_statsExpanded;

static ChromeStatsPopupLayout WmStatsPopupLayout(uint32_t sw, uint32_t sh, DesktopStatsPanel panel)
{
    const auto bar = GetTaskbarLayout(sw, sh);
    unsigned metric;
    switch (panel) {
    case DesktopStatsPanel::CpuMemory: metric = bar.metrics[0].w ? 0 : 1; break;
    case DesktopStatsPanel::Compositor: metric = 4; break;
    case DesktopStatsPanel::App: metric = 5; break;
    default: return {};
    }
    auto anchor = bar.metrics[metric];
    const bool pinned = g_taskbarPopupPin.Is(panel == DesktopStatsPanel::CpuMemory ? TaskbarPopup::CpuMemory :
                                              panel == DesktopStatsPanel::Compositor ? TaskbarPopup::Compositor : TaskbarPopup::App);
    if (!anchor.w && pinned) anchor = {int(sw) - int(WmMetric(16)), bar.y, int(WmMetric(16)), 1};
    DesktopDetailedStats stats{};
    if (panel == DesktopStatsPanel::CpuMemory) DesktopStatsRead(panel, stats);
    return ChromeStatsPopupLayoutFor(WmChromeStyle(), anchor, int(sw), bar.y, panel, DesktopStatsCoreCount(),
                                     pinned, g_statsContentOffset, DesktopStatsTaskRows(stats), g_statsExpanded);
}

static void WmStepCpuPopup(const ChromeStatsPopupLayout& layout, int64_t step)
{
    g_cpuFirstRow = DesktopDiskPageStep(g_cpuFirstRow, (DesktopStatsCoreCount() + 1) / 2, layout.coreRows, step);
}

static void WmStepStatsContent(const ChromeStatsPopupLayout& layout, int64_t rows)
{
    if (!layout.scrollCount) return;
    const auto index = DesktopStatsScrollOffset(int64_t(layout.scrollIndex) + rows, int(layout.scrollCount) - 1);
    g_statsContentOffset = layout.scrollStops[index];
}

bool WmStatsFlyoutScroll(int32_t x, int32_t y, int delta120, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarPopupAt(x, y, sw, sh) != TaskbarPopup::CpuMemory) return false;
    const auto layout = WmStatsPopupLayout(sw, sh, DesktopStatsPanel::CpuMemory);
    const int64_t movement = g_cpuScrollRemainder + int64_t(delta120);
    g_cpuScrollRemainder = int32_t(movement % 120);
    const int64_t step = -(movement / 120);
    if (layout.scrollLimit) WmStepStatsContent(layout, step * 2);
    else if (layout.coreRows) WmStepCpuPopup(layout, step);
    return true;
}

// An empty month follows the wall clock, including a local midnight rollover.
static CalendarMonth g_calendarMonth;

static ChromeCalendarLayout WmCalendarPopupLayout(uint32_t sw, uint32_t sh, CalendarDate today)
{
    const auto bar = GetTaskbarLayout(sw, sh);
    auto anchor = bar.clock;
    const bool pinned = g_taskbarPopupPin.Is(TaskbarPopup::Calendar);
    if (!anchor.w && pinned) anchor = {int(sw) - int(WmMetric(16)), bar.y, int(WmMetric(16)), 1};
    return ChromeCalendarLayoutFor(WmChromeStyle(), anchor, int(sw), bar.y, CalendarDateValid(today), pinned);
}

static void WmCalendarNavigate(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    const auto today = RtcReadTaskbarClock().date;
    const auto layout = WmCalendarPopupLayout(sw, sh, today);
    const int direction = layout.previous.contains(x, y) ? -1 : layout.next.contains(x, y) ? 1 : 0;
    if (!direction) return;
    const auto selected = CalendarMonthValid(g_calendarMonth) ? g_calendarMonth : today.month;
    const auto target = CalendarStepMonth(selected, direction);
    g_calendarMonth = target == today.month ? CalendarMonth{} : target;
}

static uint32_t g_buildPopupFirst;
static int32_t g_buildScrollRemainder;

struct BuildCatalogPopup {
    DesktopBuildCatalog::Page page;
    BootCatalogDesktopRequest request;
    uint64_t visibleAfter, displayedRevision;
    char target[48];
    bool confirmVisible;
};

static BuildCatalogPopup g_catalogPopup{};
static SpinLock g_catalogPopupLock;
static BootCatalogDesktopSnapshot g_catalogSnapshot{};
static BootCatalogDesktopRequest g_catalogWrite{};
static bool g_catalogBusy, g_catalogSaving;
static const char* g_catalogMessage;

static void WmCatalogPopupWorker(void* change)
{
    bool restart = false;
    const int result = change ? BootStickChangeCatalogDesktop(g_catalogWrite, restart) : 0;
    BootCatalogDesktopSnapshot snapshot{};
    BootStickReadCatalogDesktop(snapshot);

    const char* message = nullptr;
    if (change) {
        if (result == -116) message = "Boot catalog changed. Choose again.";
        else if (result == -11) message = "Wait for the desktop health check, then accept again.";
        else if (result == -16) message = "An update is in progress. Try again when it finishes.";
        else if (result) message = "Could not save the boot selection.";
        else if (g_catalogWrite.action == BootCatalogDesktopAction::Accept) message = "Build accepted.";
        else if (g_catalogWrite.action == BootCatalogDesktopAction::Approve) message = "Build approved.";
        else message = restart ? "Boot selection saved." : "This build is already running.";
    }
    SpinLockAcquire(&g_catalogPopupLock);
    g_catalogSnapshot = snapshot;
    g_catalogMessage = message;
    g_catalogBusy = g_catalogSaving = false;
    SpinLockRelease(&g_catalogPopupLock);

    if (!result && restart) ShutdownDesktopRequest(true, ShutdownOrigin::BuildPopup);
    CompositorMarkDirty();
    CompositorWake();
}

static void WmQueueCatalogPopup(const BootCatalogDesktopRequest* request = nullptr)
{
    if (!BootStickCatalogDesktopAvailable()) return;
    SpinLockAcquire(&g_catalogPopupLock);
    if (g_catalogBusy) {
        SpinLockRelease(&g_catalogPopupLock);
        return;
    }
    if (request) g_catalogWrite = *request;
    g_catalogBusy = true;
    g_catalogSaving = request != nullptr;
    g_catalogMessage = nullptr;
    SpinLockRelease(&g_catalogPopupLock);

    if (auto* worker = KernelThreadCreate("boot_catalog", WmCatalogPopupWorker,
                                         request ? &g_catalogWrite : nullptr, 3)) {
        SchedulerAddProcess(worker);
    } else {
        SpinLockAcquire(&g_catalogPopupLock);
        g_catalogBusy = g_catalogSaving = false;
        g_catalogMessage = "Could not start the boot catalog worker.";
        SpinLockRelease(&g_catalogPopupLock);
    }
}

static void WmOpenBootGenerations()
{
    WmLauncherClose();
    WmTrayFlyoutClose();
    WmVolumePopupClose();
    WmPreferPopup(TaskbarPopup::Build);
    g_trayFlyout = WmTrayFlyout::Build;
    g_catalogPopup = {};
    g_catalogPopup.page = DesktopBuildCatalog::Page::List;
    g_buildPopupFirst = g_buildScrollRemainder = 0;
    WmQueueCatalogPopup();
    CompositorMarkDirty();
    CompositorWake();
}

static void WmCaptureBuildCatalog(DesktopBuildCatalog& out)
{
    using Catalog = DesktopBuildCatalog;
    out.supported = BootStickCatalogDesktopAvailable();
    if (!out.supported) return;
    out.page = g_catalogPopup.page;
    out.canSwitch = BootStickCatalogCanSwitch();
    out.accepting = g_catalogPopup.request.action == BootCatalogDesktopAction::Accept;
    out.approving = g_catalogPopup.request.action == BootCatalogDesktopAction::Approve;
    WmStrCopy(out.target, g_catalogPopup.target, sizeof(out.target));
    SpinLockAcquire(&g_catalogPopupLock);
    const auto& snap = g_catalogSnapshot;
    out.revision = g_catalogBusy ? 0 : snap.revision;
    out.count = g_catalogBusy ? 0 : snap.count;
    out.canAccept = !g_catalogBusy && snap.running && snap.running == snap.active && snap.trial;
    out.canApprove = !g_catalogBusy && snap.runningVerified && !snap.approvedDate;
    const auto approvedDate = snap.approvedDate;
    const auto pending = BootStickBootedTrial() ? Catalog::State::Trial :
                         g_catalogBusy ? Catalog::State::Loading : Catalog::State::Unavailable;
    out.state = g_catalogSaving ? Catalog::State::Saving : g_catalogBusy || !snap.running ? pending :
                snap.running != snap.active ? Catalog::State::Previous :
                snap.trial ? Catalog::State::Trial : Catalog::State::Confirmed;
    const char* message = g_catalogMessage;
    if (!message && out.page == Catalog::Page::List && !out.count)
        message = g_catalogSaving ? "Saving boot selection..." :
                  g_catalogBusy ? "Reading boot catalog..." : "Boot catalog unavailable";
    if (message) WmStrCopy(out.message, message, sizeof(out.message));
    for (unsigned i = 0; i < out.count; ++i) {
        const auto& row = snap.rows[i];
        WmStrCopy(out.rows[i].name, row.name, sizeof(out.rows[i].name));
        out.rows[i].running = row.id == snap.running;
        out.rows[i].selected = row.id == snap.active;
        out.rows[i].verified = row.verifiedOrder != 0;
        out.rows[i].approved = snap.approvedRows[i] != 0;
    }
    SpinLockRelease(&g_catalogPopupLock);
    if (approvedDate >= 86400 && approvedDate <= 253402214399ull) RtcFormatDate(out.approvedDate, approvedDate);
}

static void WmPrepareCatalogConfirmation(BootCatalogDesktopAction action, unsigned row)
{
    SpinLockAcquire(&g_catalogPopupLock);
    const auto& snap = g_catalogSnapshot;
    const bool accept = action == BootCatalogDesktopAction::Accept;
    const bool approve = action == BootCatalogDesktopAction::Approve;
    const bool select = action == BootCatalogDesktopAction::Switch;
    if (g_catalogBusy || !snap.revision || snap.revision != g_catalogPopup.displayedRevision ||
        (accept && (snap.running != snap.active || !snap.trial)) ||
        (approve && (!snap.runningVerified || snap.approvedDate)) ||
        (select && row >= snap.count)) {
        SpinLockRelease(&g_catalogPopupLock);
        return;
    }
    const uint64_t target = select ? snap.rows[row].id : snap.running;
    if (select && target == snap.running && target == snap.active) {
        SpinLockRelease(&g_catalogPopupLock);
        return;
    }
    g_catalogPopup.request = {action, snap.revision, snap.running, target,
                              snap.running == snap.active ? snap.trial : 0};
    const char* targetName = select ? snap.rows[row].name : g_buildPayloadId;
    for (unsigned i = 0; !select && i < snap.count; ++i) {
        if (snap.rows[i].id == target) {
            targetName = snap.rows[i].name;
            break;
        }
    }
    WmStrCopy(g_catalogPopup.target, targetName[0] ? targetName : "Running build", sizeof(g_catalogPopup.target));
    SpinLockRelease(&g_catalogPopupLock);
    g_catalogPopup.page = DesktopBuildCatalog::Page::Confirm;
    g_catalogPopup.confirmVisible = false;
    g_buildPopupFirst = 0;
    CompositorMarkDirty();
    CompositorWake();
}

static bool WmCatalogPopupKey(const InputEvent& event)
{
    using Page = DesktopBuildCatalog::Page;
    if (g_catalogPopup.page != Page::Confirm) return false;
    if (event.origin != InputOrigin::LocalDevice || event.type != InputEventType::KeyPress ||
        !g_catalogPopup.confirmVisible || event.sequence <= g_catalogPopup.visibleAfter) return true;
    if (event.scanCode != 0x1c && event.scanCode != 0x01) return true;
    const auto request = g_catalogPopup.request;
    g_catalogPopup.page = request.action == BootCatalogDesktopAction::Switch ? Page::List : Page::Summary;
    if (event.scanCode == 0x1c) WmQueueCatalogPopup(&request);
    g_buildPopupFirst = 0;
    CompositorMarkDirty();
    CompositorWake();
    return true;
}

struct WmFeatureEdit {
    uint64_t revision;
    uint64_t visibleAfter;
    unsigned index;
    unsigned length;
    char value[DesktopBuildFeatures::ValueSize];
    char effective[NvRuntimeFeatureValueSize];
    bool active, visible, replace;
};
static WmFeatureEdit g_featureEdit{}, g_featureWrite{};
static bool g_featureWriting;
static int g_featureResult;
struct WmRuntimeFeatureUndo {
    char before[NvRuntimeFeatureValueSize];
    char after[NvRuntimeFeatureValueSize];
};
static WmRuntimeFeatureUndo g_runtimeFeatureUndo[features::kFlagCount]{};
static bool g_featureHistoryOpen;
static SpinLock g_featureHistoryLock;
static DesktopBuildFeatureArchive g_featureHistory{};

static void WmHistoryValue(BootText& text, features::Text value)
{
    if (!value.data) { text.Add("Image default"); return; }
    if (!value.size) { text.Add("(empty)"); return; }
    char item[DesktopBuildFeatures::ValueSize]{};
    const auto size = value.size < sizeof(item) ? value.size : sizeof(item) - 1;
    memcpy(item, value.data, size);
    text.Add(item);
}

static void WmFeatureHistoryWorker(void* arg)
{
    using namespace features;
    BootFeatureHistoryPage page;
    const int result = BootFeaturesReadHistory(reinterpret_cast<uintptr_t>(arg), page);
    DesktopBuildFeatureArchive view{};
    view.index = page.index;
    view.slots = page.count;
    BootText text(view.text, sizeof(view.text));
    if (result) {
        text.Add(result == -2 && !page.count ? "No earlier trials have been archived." :
                 result == -74 ? "This archive entry is corrupt." :
                 result == -16 ? "Boot stick busy. Reopen history to retry." :
                                 "Could not read feature history.");
    } else {
        const auto& trial = page.entry.outcome.trial;
        text.Add("Gen "); text.Number(trial.proposal.generation);
        text.Add(trial.attempt == kRuntimeCommit ? " saved live" :
                 trial.phase == TrialPhase::Kept ? " kept" : " reverted");
        if (page.proposedAvailable) {
            text.Add(page.proposed.origin == Origin::SignedRemote ? " / signed request" : " / local request");
            text.Add("\nBy ");
            WmHistoryValue(text, page.proposed.actor);
            const auto requested = page.proposed.requestedAt;
            text.Add(" / ");
            if (requested >= 86400 && requested <= 253402214399ull) {
                char date[11]{}, time[9]{};
                RtcFormatDate(date, requested);
                RtcFormatTime(time, requested, true);
                text.Add(date); text.Add(" "); text.Add(time);
            } else {
                text.Add("Unix time "); text.Number(requested);
            }
        } else text.Add("\nRequest details unavailable.");
        if (!page.beforeAvailable || !page.proposedAvailable) {
            text.Add("\nSettings comparison unavailable.");
        } else {
            bool changed = false;
            for (unsigned index = 0; index < kFlagCount; ++index) {
                const auto before = page.before.saved[index], proposed = page.proposed.saved[index];
                if ((before.data != nullptr) == (proposed.data != nullptr) && Matches(before, proposed)) continue;
                changed = true;
                text.Add("\n"); text.Add(kFlags[index].name);
                text.Add("\nFrom "); WmHistoryValue(text, before);
                text.Add("\n"); text.Add(trial.phase == TrialPhase::Kept ? "To " : "Tried ");
                WmHistoryValue(text, proposed);
            }
            if (!changed) text.Add("\nNo override values changed.");
        }
    }
    SpinLockAcquire(&g_featureHistoryLock);
    g_featureHistory = view;
    SpinLockRelease(&g_featureHistoryLock);
    CompositorMarkDirty();
    CompositorWake();
}

static void WmOpenFeatureHistory(uint64_t index)
{
    g_featureHistoryOpen = true;
    g_buildPopupFirst = 0;
    SpinLockAcquire(&g_featureHistoryLock);
    if (g_featureHistory.busy) {
        SpinLockRelease(&g_featureHistoryLock);
        return;
    }
    g_featureHistory = {};
    g_featureHistory.busy = true;
    WmStrCopy(g_featureHistory.text, "Reading feature history...", sizeof(g_featureHistory.text));
    SpinLockRelease(&g_featureHistoryLock);
    if (auto* thread = KernelThreadCreate("feature_history", WmFeatureHistoryWorker,
                                           reinterpret_cast<void*>(index), 3)) {
        SchedulerAddProcess(thread);
    } else {
        SpinLockAcquire(&g_featureHistoryLock);
        g_featureHistory.busy = false;
        WmStrCopy(g_featureHistory.text, "Could not read feature history.", sizeof(g_featureHistory.text));
        SpinLockRelease(&g_featureHistoryLock);
    }
    CompositorMarkDirty();
    CompositorWake();
}


static void WmBuildFeatureCancel()
{
    g_featureEdit = {};
    g_featureHistoryOpen = false;
    g_catalogPopup = {};
}

static void WmStageFeatureWorker(void*)
{
    const auto& edit = g_featureWrite;
    const bool runtime = features::kFlags[edit.index].phase == features::Phase::Runtime;
    int result = BootStickStageLocalFeature(edit.revision, edit.index, edit.value, edit.length,
                                           runtime ? edit.effective : nullptr);
    if (runtime && !result) {
        if (strcmp(edit.effective, edit.value)) {
            auto& undo = g_runtimeFeatureUndo[edit.index];
            WmStrCopy(undo.before, edit.effective, sizeof(undo.before));
            WmStrCopy(undo.after, edit.value, sizeof(undo.after));
        }
        result = 1;
    }
    __atomic_store_n(&g_featureResult, result, __ATOMIC_RELAXED);
    __atomic_store_n(&g_featureWriting, false, __ATOMIC_RELEASE);
    CompositorMarkDirty();
    CompositorWake();
}

bool WmBuildFeatureKey(const InputEvent& event)
{
    if (WmCatalogPopupKey(event)) return true;
    auto& edit = g_featureEdit;
    if (!edit.active) return false;
    if (event.origin != InputOrigin::LocalDevice || event.type != InputEventType::KeyPress ||
        event.sequence <= edit.visibleAfter) return true;

    if (event.scanCode == 0x01) WmBuildFeatureCancel();
    else if (event.scanCode == 0x1c) {
        if (!edit.visible) return true;
        if (!features::ValidateValue(features::kFlags[edit.index], {edit.value, edit.length})) {
            __atomic_store_n(&g_featureResult, -22, __ATOMIC_RELAXED);
        } else {
            g_featureWrite = edit;
            __atomic_store_n(&g_featureWriting, true, __ATOMIC_RELEASE);
            if (auto* thread = KernelThreadCreate("feature_stage", WmStageFeatureWorker, nullptr, 3)) {
                WmBuildFeatureCancel();
                SchedulerAddProcess(thread);
            } else {
                __atomic_store_n(&g_featureResult, -12, __ATOMIC_RELAXED);
                __atomic_store_n(&g_featureWriting, false, __ATOMIC_RELEASE);
            }
        }
    } else if (event.scanCode == 0x3c && edit.effective[0]) { // F2
        const auto& undo = g_runtimeFeatureUndo[edit.index];
        if (undo.before[0] && !strcmp(edit.effective, undo.after)) {
            WmStrCopy(edit.value, undo.before, sizeof(edit.value));
            edit.length = strlen(edit.value);
            edit.visible = false;
            edit.replace = true;
        }
    } else if (event.scanCode == 0x0e || (event.ascii >= 32 && event.ascii <= 126)) {
        if (edit.replace) { edit.length = 0; edit.replace = false; }
        if (event.scanCode == 0x0e) {
            if (edit.length) --edit.length;
        } else if (edit.length + 1 < sizeof(edit.value)) {
            edit.value[edit.length++] = event.ascii;
        }
        edit.value[edit.length] = 0;
        edit.visible = false;
        __atomic_store_n(&g_featureResult, 0, __ATOMIC_RELAXED);
    }
    CompositorMarkDirty();
    CompositorWake();
    return true;
}

static bool WmFeatureEditable(const features::Flag& flag, bool nvidia, bool intel)
{
    const char* name = flag.name;
    if (flag.platform == features::Platform::Intel) return intel && !strcmp(name, "dell-gpu-prompt-wake");
    if (flag.platform == features::Platform::Nvidia) return nvidia &&
        (!strncmp(name, "nv-drm-bar1-", 12) || !strcmp(name, "nv-drm-pages") ||
         !strcmp(name, "nv-drm-gart-l2cache") || !strcmp(name, "nv-drm-completion-irq") ||
         !strcmp(name, "nv-drm-compression") ||
         flag.phase == features::Phase::Runtime);
    return !strcmp(name, "ext2-writeback-mib") || !strcmp(name, "ext2-stream-io");
}

static void WmBuildFeatureInfo(DesktopBuildFeatures& view)
{
    using namespace features;
    const auto status = BootFeaturesStatus();
    if (!status.hasEsp) return;
    view.shown = true;
    if (g_featureHistoryOpen) {
        SpinLockAcquire(&g_featureHistoryLock);
        view.archive = g_featureHistory;
        SpinLockRelease(&g_featureHistoryLock);
        view.archive.open = true;
        return;
    }
    view.busy = __atomic_load_n(&g_featureWriting, __ATOMIC_ACQUIRE);
    view.revision = status.journal.revision;
    view.proposal = status.journal.trial.proposal.generation;
    const auto phase = status.journal.trial.phase;
    const bool pending = phase == TrialPhase::Pending || phase == TrialPhase::Booting;
    const int result = __atomic_load_n(&g_featureResult, __ATOMIC_RELAXED);
    const char* state = view.busy ? "Applying feature change..." :
                        result == 1 && !pending ? "Saved and applied" :
                        result == -22 ? "Enter a valid value." :
                        result == -116 ? "Setting changed. Reopen and try again." :
                        result == -16 ? "Busy. Reopen and try again." :
                        result < 0 ? "Could not apply change. Try again." :
                        status.safe ? "Safe mode - image defaults" :
                        phase == TrialPhase::Pending ? "Pending restart" :
                        phase == TrialPhase::Booting ? "Provisional boot" :
                        phase == TrialPhase::Kept && status.journal.trial.attempt == kRuntimeCommit ? "Saved live" :
                        phase == TrialPhase::Kept ? "Kept" :
                        phase == TrialPhase::Reverted ? "Reverted" : "Image defaults";
    WmStrCopy(view.state, state, sizeof(view.state));
    BootText history(view.history, sizeof(view.history));
    if (view.proposal) {
        history.Add("Gen "); history.Number(view.proposal);
        if (phase == TrialPhase::Pending) history.Add(" pending");
        if (phase == TrialPhase::Booting) history.Add(" booting");
        if (phase == TrialPhase::Kept) history.Add(" kept");
        if (phase == TrialPhase::Reverted) history.Add(" reverted");
        if (status.proposalActor[0]) { history.Add(" / "); history.Add(status.proposalActor); }
        if (status.proposalRequestedAt) {
            char date[11]{};
            RtcFormatDate(date, status.proposalRequestedAt);
            history.Add(" / "); history.Add(date);
        }
    } else history.Add(status.localChanges ? "Select a setting to edit." : "Feature changes unavailable on this boot.");
    const bool nvidia = NvDrmNodeEnabled(), intel = BdwGopObserveRead().inventory;
    for (unsigned i = 0; i < kFlagCount; ++i) {
        auto& display = view.values[i];
        if (!WmFeatureEditable(kFlags[i], nvidia, intel)) continue;
        view.available |= AdmissionMask{1} << i;
        char effective[NvRuntimeFeatureValueSize]{};
        const bool runtime = kFlags[i].phase == Phase::Runtime;
        const bool live = runtime && !NvGspRuntimeFeatureRead(i, effective);
        const auto saved = runtime ? (live ? Text{effective, Length(effective)} : Text{}) : status.selected.saved[i];
        display.present = saved.data != nullptr;
        display.truncated = saved.size >= sizeof(display.text);
        const auto count = display.truncated ? sizeof(display.text) - 1 : saved.size;
        if (count) memcpy(display.text, saved.data, count);
        if (status.localChanges && !view.busy && !pending && (!runtime || live))
            view.editable |= AdmissionMask{1} << i;
    }
    view.editing = g_featureEdit.active;
    if (view.editing) {
        view.editingIndex = g_featureEdit.index;
        WmStrCopy(view.proposed, g_featureEdit.value, sizeof(view.proposed));
        if (g_featureEdit.effective[0]) {
            const auto& undo = g_runtimeFeatureUndo[g_featureEdit.index];
            const bool canUndo = undo.before[0] && !strcmp(g_featureEdit.effective, undo.after);
            WmStrCopy(view.history, canUndo ? "F2 restores previous value for review." :
                       "Applies now and stays on restart.", sizeof(view.history));
        }
    }
}

static void WmBuildBeginFeatureEdit(const DesktopBuildFeatures& view, unsigned index)
{
    using namespace features;
    const auto status = BootFeaturesStatus();
    if (status.journal.revision != view.revision) return;
    const auto& flag = kFlags[index];
    WmFeatureEdit edit{};
    auto value = status.selected.saved[index];
    if (flag.phase == Phase::Runtime) {
        if (NvGspRuntimeFeatureRead(index, edit.effective)) return;
        value = {edit.effective, Length(edit.effective)};
    }
    edit.active = true;
    edit.replace = true;
    edit.index = index;
    edit.revision = view.revision;
    edit.visibleAfter = InputLatestSequence();
    if (!value.data) value = {flag.currentDefault, Length(flag.currentDefault)};
    // Offer the opposite of the current switch. The preview can also be
    // edited directly, including the numeric and program-list inputs.
    if (flag.kind == Kind::Switch) value = Matches(value, "on") ? Text{"off", 3} : Text{"on", 2};
    edit.length = unsigned(value.size);
    for (unsigned i = 0; i < edit.length; ++i) edit.value[i] = value.data[i];
    g_featureEdit = edit;
    g_buildPopupFirst = 0;
    __atomic_store_n(&g_featureResult, 0, __ATOMIC_RELAXED);
}

static DesktopBuildInfo WmBuildInformation(uint64_t uptimeMs)
{
    DesktopBuildInfo info{};
    info.initrd = g_buildProvenance;
    info.generation = BootTimingHandoffSlot().generation;
    info.uptimeSeconds = uptimeMs / 1000;
    const char* commit = BuildGitCommit();
    const char* id = BuildGitHash();
    const bool kernelKnown = DesktopBuildCommitValid(commit, strlen(commit));
    if (kernelKnown) WmStrCopy(info.kernelCommit, commit, sizeof(info.kernelCommit));
    if (g_buildPayloadId[0]) WmStrCopy(info.id, g_buildPayloadId, sizeof(info.id));
    else if (kernelKnown) WmStrCopy(info.id, id, sizeof(info.id));
    for (; *id; ++id) if (*id == '+') info.kernelDirty = true;
    WmBuildFeatureInfo(info.features);
    WmCaptureBuildCatalog(info.catalog);
    return info;
}

static ChromeBuildPopupLayout WmBuildPopupLayout(uint32_t sw, uint32_t sh, const DesktopBuildInfo& info)
{
    const auto bar = GetTaskbarLayout(sw, sh);
    auto anchor = bar.build;
    const bool pinned = g_taskbarPopupPin.Is(TaskbarPopup::Build);
    if (!anchor.w && pinned) anchor = {int(sw) - int(WmMetric(16)), bar.y, int(WmMetric(16)), 1};
    return ChromeBuildPopupLayoutFor(WmChromeStyle(), anchor, int(sw), bar.y, info, pinned, g_buildNotes.text);
}

static void WmBuildPopupNavigate(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    const auto info = WmBuildInformation(ApicTickCount());
    const auto layout = WmBuildPopupLayout(sw, sh, info);
    using Page = DesktopBuildCatalog::Page;
    if (info.features.editing || info.catalog.page == Page::Confirm) return;
    if (layout.body.contains(x, y)) {
        auto row = DesktopDiskPageFirst(g_buildPopupFirst, layout.totalRows, layout.pageRows) +
                   unsigned((y - layout.body.y) / layout.rowHeight);
        if (info.catalog.page == Page::List) {
            if (row == 1) {
                g_catalogPopup.page = Page::Summary;
                g_buildPopupFirst = 0;
                CompositorMarkDirty();
                CompositorWake();
            } else if (row >= 2 && row - 2 < info.catalog.count) {
                WmPrepareCatalogConfirmation(BootCatalogDesktopAction::Switch, row - 2);
            }
            return;
        }
        const unsigned catalogRows = info.catalog.SummaryRows();
        if (row < catalogRows) {
            if (row == 1) {
                if (info.catalog.canAccept) WmPrepareCatalogConfirmation(BootCatalogDesktopAction::Accept, 0);
                else if (info.catalog.canApprove) WmPrepareCatalogConfirmation(BootCatalogDesktopAction::Approve, 0);
                else if (info.catalog.canSwitch) WmOpenBootGenerations();
            }
            return;
        }
        if (!info.features.shown) return;
        row -= catalogRows;
        if (info.features.archive.open) {
            if (row == DesktopBuildFeatures::ArchiveBackRow) {
                g_featureHistoryOpen = false;
                g_buildPopupFirst = 0;
                CompositorMarkDirty();
                CompositorWake();
            } else if (row == DesktopBuildFeatures::ArchiveOlderRow && info.features.archive.Older()) {
                WmOpenFeatureHistory(info.features.archive.index - 1);
            } else if (row == DesktopBuildFeatures::ArchiveNewerRow && info.features.archive.Newer()) {
                WmOpenFeatureHistory(info.features.archive.index + 1);
            }
            return;
        }
        if (row == DesktopBuildFeatures::ArchiveButtonRow) {
            WmOpenFeatureHistory(~uint64_t{0});
            return;
        }
        if (row >= DesktopBuildFeatures::FirstSettingRow) {
            unsigned slot = (row - DesktopBuildFeatures::FirstSettingRow) / 2;
            for (unsigned index = 0; index < features::kFlagCount; ++index) {
                const auto bit = features::AdmissionMask{1} << index;
                if (!(info.features.available & bit)) continue;
                if (slot) { --slot; continue; }
                if (info.features.editable & bit) WmBuildBeginFeatureEdit(info.features, index);
                return;
            }
        }
    }
    const int64_t step = layout.previous.contains(x, y) ? -int64_t(layout.pageRows) :
                         layout.next.contains(x, y) ? int64_t(layout.pageRows) : 0;
    if (step)
        g_buildPopupFirst = DesktopDiskPageStep(g_buildPopupFirst, layout.totalRows, layout.pageRows, step);
}

bool WmBuildFlyoutScroll(int32_t x, int32_t y, int delta120, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarPopupAt(x, y, sw, sh) != TaskbarPopup::Build) return false;
    if (g_featureEdit.active || g_catalogPopup.page == DesktopBuildCatalog::Page::Confirm) return true;
    const auto layout = WmBuildPopupLayout(sw, sh, WmBuildInformation(ApicTickCount()));
    const int64_t movement = g_buildScrollRemainder + int64_t(delta120);
    g_buildScrollRemainder = int32_t(movement % 120);
    g_buildPopupFirst = DesktopDiskPageStep(g_buildPopupFirst, layout.totalRows, layout.pageRows, -(movement / 120));
    return true;
}

static DesktopRect WmTrayFlyoutLayout(uint32_t sw, uint32_t sh, TaskbarPopup popup);

static void WmRobotSend()
{
    g_robotChat.Reconcile(ShellServiceRobot());
    if (!g_robotChat.CanSend()) return;
    RobotRequest request{};
    memcpy(request.id, g_robotChat.id, sizeof(request.id));
    memcpy(request.draft, g_robotChat.draft, g_robotChat.length + 1);
    if (!ShellServiceSendRobot(request)) return;
    g_robotChat.attempt = request.attempt;
    g_robotChat.threadOffset = 0;
    g_robotChat.receipt = RobotReceipt::Pending;
    memcpy(g_robotChat.id, request.id, sizeof(request.id));
}

bool WmRobotPointerPress(int32_t x, int32_t y, uint32_t sw, uint32_t sh, bool local)
{
    if (WmTaskbarHidden() || WmLauncherVisible() || WmTaskbarPopupAt(x, y, sw, sh) != TaskbarPopup::Robot) {
        if (local) g_robotChat.focused = false;
        return false;
    }
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Robot, sw, sh);
    const auto& worker = ShellServiceRobot();
    const auto controls = ChromeRobotChat(WmChromeStyle(), {place.x, place.y, int(place.w), int(place.h)},
                                          worker, g_robotChat);
    const auto activate = [&](DesktopRect rect) { return rect.w > 0 && rect.contains(x, y); };
    if (activate(controls.queue) || activate(controls.activity) ||
        activate(controls.agents) || activate(controls.agentsMore)) {
        if (!local) return true;
        g_robotChat.focused = false;
        if (activate(controls.queue) && worker.queueCount) g_robotChat.queueOpen = !g_robotChat.queueOpen;
        if (activate(controls.activity) && worker.recentCount) g_robotChat.activityOpen = !g_robotChat.activityOpen;
        if (activate(controls.agents) && (worker.activeTotal || worker.readyTotal)) g_robotChat.agentsOpen = !g_robotChat.agentsOpen;
        if (activate(controls.agentsMore)) ShellServiceRobotAction(RobotAction::Board, "tasks");
        return true;
    }
    for (unsigned i = 0; i < worker.blockerCount && i < RobotBlockers; ++i) {
        const auto& blocker = worker.blockers[i];
        if (blocker.kind != RobotBlockerKind::Decision || !blocker.decision[0] || !activate(controls.blockers[i]))
            continue;
        if (local) {
            g_robotChat.focused = false;
            ShellServiceRobotAction(RobotAction::Decision, blocker.decision);
        }
        return true;
    }
    if (controls.edit.contains(x, y) || controls.send.contains(x, y)) {
        if (local) {
            if (controls.edit.contains(x, y)) g_robotChat.focused = true;
            else WmRobotSend();
        }
        return true;
    }
    if (local) g_robotChat.focused = false;
    return false;
}

bool WmRobotScroll(int32_t x, int32_t y, int delta120, uint32_t sw, uint32_t sh, bool local)
{
    if (WmTaskbarPopupAt(x, y, sw, sh) != TaskbarPopup::Robot) return false;
    const auto place = WmPlacedTaskbarPopup(TaskbarPopup::Robot, sw, sh);
    const auto& worker = ShellServiceRobot();
    const auto layout = ChromeRobotChat(WmChromeStyle(), {place.x, place.y, int(place.w), int(place.h)},
                                        worker, g_robotChat);
    if (local && layout.thread.contains(x, y) && worker.messageCount && delta120) {
        const int offset = int(g_robotChat.threadOffset) + (delta120 > 0 ? 1 : -1);
        g_robotChat.threadOffset = offset < 0 ? 0 : offset >= worker.messageCount ? worker.messageCount - 1 : offset;
        CompositorMarkDirty();
    }
    return true;
}

bool WmRobotKey(const InputEvent& event, bool local)
{
    if (!g_robotChat.focused) return false;
    if (WmTaskbarHidden() || WmLauncherVisible() ||
        (g_trayFlyout != TaskbarPopup::Robot && !g_taskbarPopupPin.Is(TaskbarPopup::Robot))) {
        g_robotChat.focused = false;
        return false;
    }
    if (!local || event.type != InputEventType::KeyPress) return true;
    g_robotChat.Reconcile(ShellServiceRobot());
    if (event.scanCode == 0x01) g_robotChat.focused = false;
    else if (!(event.modifiers & (INPUT_MOD_CTRL | INPUT_MOD_ALT | INPUT_MOD_SUPER))) {
        if (event.scanCode == 0x1c) WmRobotSend();
        else g_robotChat.Edit(event.ascii, event.scanCode == 0x0e);
    }
    return true;
}

bool WmTrayFlyoutPress(int32_t mx, int32_t my, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarHidden() || (WmLauncherVisible() && WmTaskbarPopupPinned())) return false;
    const auto popup = WmTaskbarPopupAt(mx, my, sw, sh);
    if (popup == TaskbarPopup::Volume || popup == TaskbarPopup::Performance || popup == TaskbarPopup::AppMenu)
        return false;
    if (popup != TaskbarPopup::None) {
        const auto place = WmPlacedTaskbarPopup(popup, sw, sh);
        mx -= place.popupShiftX;
        const DesktopRect panel{place.x - place.popupShiftX, place.y, int(place.w), int(place.h)};
        if (ChromeTrayFlyoutPinRect(WmChromeStyle(), panel).contains(mx, my)) {
            WmTogglePopupPin(popup);
            if (!g_taskbarPopupPin.Is(popup)) {
                g_trayFlyout = popup;
                WmVolumePopupClose();
            }
        } else if (popup == TaskbarPopup::Disk) {
            const auto layout = WmDiskPopupLayout(sw, sh);
            if (layout.previous.contains(mx, my)) WmStepDiskPopup(layout, -int64_t(layout.pageRows));
            if (layout.next.contains(mx, my)) WmStepDiskPopup(layout, layout.pageRows);
        } else if (popup == TaskbarPopup::CpuMemory) {
            const auto layout = WmStatsPopupLayout(sw, sh, DesktopStatsPanel::CpuMemory);
            if (layout.modeToggle.contains(mx, my)) {
                g_statsExpanded = !g_statsExpanded;
                g_cpuScrollRemainder = g_statsContentOffset = 0;
            } else if (layout.scrollUp.contains(mx, my)) WmStepStatsContent(layout, -3);
            else if (layout.scrollDown.contains(mx, my)) WmStepStatsContent(layout, 3);
            else if (layout.body.contains(mx, my)) {
                if (layout.previous.contains(mx, my)) WmStepCpuPopup(layout, -int64_t(layout.coreRows));
                if (layout.next.contains(mx, my)) WmStepCpuPopup(layout, layout.coreRows);
            }
        } else if (popup == TaskbarPopup::Calendar) {
            WmCalendarNavigate(mx, my, sw, sh);
        } else if (popup == TaskbarPopup::Build) {
            WmBuildPopupNavigate(mx, my, sw, sh);
        }
        return true;
    }
    const auto l = GetTaskbarLayout(sw, sh);
    if (l.hud.contains(mx, my)) {
        WmPreferPopup(TaskbarPopup::Performance);
        g_hudMode = WmHudMode::Panel;
        WmTrayFlyoutClose();
        return true;
    }
    const auto next = l.agent.contains(mx, my) ? WmTrayFlyout::Robot :
                      l.network.contains(mx, my) ? WmTrayFlyout::Network :
                      l.metrics[6].contains(mx, my) ? WmTrayFlyout::Temperature :
                      l.metrics[2].contains(mx, my) ? WmTrayFlyout::Disk :
                      l.metrics[0].contains(mx, my) || l.metrics[1].contains(mx, my) ? WmTrayFlyout::CpuMemory :
                      l.metrics[4].contains(mx, my) ? WmTrayFlyout::Compositor :
                      l.metrics[5].contains(mx, my) ? WmTrayFlyout::App :
                      l.clock.contains(mx, my) ? WmTrayFlyout::Calendar :
                      l.build.contains(mx, my) ? WmTrayFlyout::Build : WmTrayFlyout::None;
    if (next != WmTrayFlyout::None && g_taskbarPopupPin.Is(next)) {
        WmPreferPopup(next);
        WmTrayFlyoutClose();
        WmVolumePopupClose();
        return true;
    }
    if ((g_trayFlyout == WmTrayFlyout::None || g_taskbarPopupPin.Is(g_trayFlyout)) &&
        next == WmTrayFlyout::None) return false;
    WmBuildFeatureCancel();
    g_trayFlyout = next == g_trayFlyout ? WmTrayFlyout::None : next;
    if (g_trayFlyout != WmTrayFlyout::None) {
        if (g_trayFlyout == WmTrayFlyout::Calendar) g_calendarMonth = {};
        if (g_trayFlyout == WmTrayFlyout::Build) {
            g_buildPopupFirst = 0;
            g_buildScrollRemainder = 0;
            WmQueueCatalogPopup();
        }
        if (WmDiskFlyoutSelected()) g_diskPopupFirst = g_diskScrollRemainder = 0;
        if (WmDetailedStatsSelected() == DesktopStatsPanel::CpuMemory) {
            g_cpuFirstRow = g_cpuScrollRemainder = g_statsContentOffset = 0;
            g_statsExpanded = WmGetProMode();
        }
        if (WmTrayFlyoutLayout(sw, sh, g_trayFlyout).w <= 0) {
            WmTrayFlyoutClose();
            return true;
        }
        WmLauncherClose();
        WmVolumePopupClose();
        PointerActivationCancel();
    }
    return true;
}

// Whether the open flyout has live content: the network has an address, or a
// package temperature is available. It sizes the panel to its content.
static bool WmTrayFlyoutLive(TaskbarPopup popup)
{
    if (popup == TaskbarPopup::Network) return __atomic_load_n(&g_netIndicatorAddress, __ATOMIC_ACQUIRE) != 0;
    ThermalSnapshot snap{};
    return ThermalReadSnapshot(snap) && snap.latest.pkgC >= 0;
}

// Temperature flyout power rows; depends only on per-boot facts (RAPL
// reported, balance compiled in), so the flyout height stays fixed.
static unsigned WmTrayFlyoutPowerRows(TaskbarPopup popup)
{
    return popup == TaskbarPopup::Network ? 0 : ChromePowerRows(WmPowerModel());
}

static DesktopRect WmTrayFlyoutLayout(uint32_t sw, uint32_t sh, TaskbarPopup popup)
{
    if (popup == TaskbarPopup::None || WmTaskbarHidden()) return {};
    if (popup == TaskbarPopup::Disk) return WmDiskPopupLayout(sw, sh).panel;
    if (popup == TaskbarPopup::Calendar) return WmCalendarPopupLayout(sw, sh, RtcReadTaskbarClock().date).panel;
    if (popup == TaskbarPopup::Robot) {
        const auto layout = GetTaskbarLayout(sw, sh);
        return ChromeRobotPopupRect(WmChromeStyle(), layout.agent, int(sw), layout.y);
    }
    if (popup == TaskbarPopup::Build) return WmBuildPopupLayout(sw, sh, WmBuildInformation(ApicTickCount())).panel;
    const auto stats = WmStatsPanel(popup);
    if (stats != DesktopStatsPanel::None) return WmStatsPopupLayout(sw, sh, stats).panel;
    const auto l = GetTaskbarLayout(sw, sh);
    auto anchor = popup == TaskbarPopup::Network ? l.network : l.metrics[6];
    if (!anchor.w && g_taskbarPopupPin.Is(popup))
        anchor = {int(sw) - int(WmMetric(16)), l.y, int(WmMetric(16)), 1};
    const int gap = WmMetric(ChromeShellMetrics::PanelMargin);
    nvtelem::Sample gpu;
    const bool gpuRows = popup == TaskbarPopup::Temperature && NvGpuTelemetryRead(&gpu);
    const int h = ChromeTrayFlyoutHeight(WmChromeStyle(), popup == TaskbarPopup::Network, WmTrayFlyoutLive(popup),
                                         WmTrayFlyoutPowerRows(popup), gpuRows);
    if (!anchor.w || l.y < h + 2 * gap || sw < WmMetric(180)) return {};
    // 304 wide, centred on its tray target and kept 8 px from the screen
    // edge and the taskbar (as the prototype's fly()).
    const int available = int(sw) - 2 * gap;
    const int preferred = WmMetric(304);
    return TaskbarTooltipBox(anchor, preferred < available ? preferred : available, h, l.y, gap, sw, gap);
}

static bool WmHudThermal()
{
    ThermalSnapshot snap{};
    return ThermalReadSnapshot(snap) && snap.latest.pkgC >= 0;
}

static DesktopRect WmPerformanceHudLayout(uint32_t sw, uint32_t sh)
{
    if (WmTaskbarHidden() || g_hudMode != WmHudMode::Panel) return {};
    const int margin = WmMetric(ChromeShellMetrics::PanelMargin);
    const int deskH = WmDesktopHeight(sh);
    const int h = ChromePerformanceHudHeight(WmChromeStyle(), WmHudThermal());
    const int w = WmMetric(348);
    if (int(sw) < w + 2 * margin || deskH < h + 2 * margin) return {};
    DesktopRect panel{int(sw) - w - margin, deskH - h - margin, w, h};
    int32_t dx = 0, dy = 0;
    uint32_t dw = 0, dh = 0;
    bool material = false;
    if (WmDockSurfaceRect(sw, sh, &dx, &dy, &dw, &dh, &material) &&
        panel.x < dx + int(dw) && dx < panel.x + panel.w &&
        panel.y < dy + int(dh) && dy < panel.y + panel.h) {
        if (dx > int(sw / 2)) panel.x = dx - margin - w;
        else panel.x = dx + int(dw) + margin;
        if (panel.x < margin || panel.x + w > int(sw) - margin) return {};
    }
    return panel;
}

static bool WmPanelRect(DesktopRect r, int32_t* x, int32_t* y, uint32_t* w, uint32_t* h)
{
    if (r.w <= 0 || r.h <= 0) return false;
    *x = r.x; *y = r.y; *w = r.w; *h = r.h;
    return true;
}

bool WmTrayFlyoutRect(uint32_t sw, uint32_t sh, int32_t* x, int32_t* y, uint32_t* w, uint32_t* h)
{
    const auto panel = WmPlacedTaskbarPopup(g_trayFlyout, sw, sh);
    return WmPanelRect({panel.x, panel.y, int(panel.w), int(panel.h)}, x, y, w, h);
}

static DesktopRect WmAppMenuNaturalRect(uint32_t sw, uint32_t sh, uint32_t owner)
{
    if (!owner) return {};
    const auto& tray = ShellServiceTrayState();
    const auto bar = GetTaskbarLayout(sw, sh);
    for (uint32_t i = 0; i < bar.trayAppCount; ++i)
        if (tray.items[i].id == owner)
            return ChromeTrayMenuRect(WmChromeStyle(), bar.trayApps[i], tray.menuCount, sw);
    return {};
}

uint32_t WmCollectTaskbarPopupSurfaces(uint32_t sw, uint32_t sh, WmShellSurface* out)
{
    if (WmTaskbarHidden() || WmLauncherVisible() || WmWindowMenuOpen()) return 0;
    constexpr unsigned limit = unsigned(TaskbarPopup::Robot);
    TaskbarPopup kinds[limit]{};
    DesktopRect original[limit]{}, placed[limit]{};
    uint32_t count = 0, seen = 0;
    const uint32_t owner = WmVisibleTrayMenuOwner();
    g_taskbarPopupPin.RetainAppMenu(owner);
    auto pinned = [&](TaskbarPopup type) { return g_taskbarPopupPin.Is(type, owner); };
    auto add = [&](TaskbarPopup type) {
        if (type == TaskbarPopup::None || (seen & (1u << unsigned(type)))) return;
        seen |= 1u << unsigned(type);
        DesktopRect natural{};
        switch (type) {
        case TaskbarPopup::Volume:
            if (g_volumePopupOpen) natural = WmVolumePopupLayout(sw, sh).panel;
            break;
        case TaskbarPopup::Performance:
            natural = WmPerformanceHudLayout(sw, sh);
            break;
        case TaskbarPopup::AppMenu: natural = WmAppMenuNaturalRect(sw, sh, owner); break;
        default: natural = WmTrayFlyoutLayout(sw, sh, type); break;
        }
        if (natural.w <= 0 || natural.h <= 0) return;
        kinds[count] = type;
        placed[count] = original[count] = natural;
        ++count;
    };

    // Reserve room for a transient. Among pins the last explicitly selected
    // gets first use of the remaining space on small outputs.
    if (g_volumePopupOpen && !pinned(TaskbarPopup::Volume)) add(TaskbarPopup::Volume);
    if (!pinned(g_trayFlyout)) add(g_trayFlyout);
    if (owner && !pinned(TaskbarPopup::AppMenu)) add(TaskbarPopup::AppMenu);
    const bool modal = count != 0;
    if (pinned(g_preferredPinnedPopup)) add(g_preferredPinnedPopup);
    if (pinned(TaskbarPopup::Volume)) add(TaskbarPopup::Volume);
    for (const auto popup : TrayFlyouts) if (pinned(popup)) add(popup);
    if (pinned(TaskbarPopup::AppMenu)) add(TaskbarPopup::AppMenu);
    if (pinned(TaskbarPopup::Performance) || !modal) add(TaskbarPopup::Performance);

    const int gap = WmMetric(ChromeShellMetrics::PanelMargin);
    int left = gap, right = int(sw) - gap;
    int32_t dx = 0, dy = 0; uint32_t dw = 0, dh = 0; bool material = false;
    if (count && WmDockSurfaceRect(sw, sh, &dx, &dy, &dw, &dh, &material)) {
        for (unsigned i = 0; i < count; ++i) {
            if (dy >= placed[i].y + placed[i].h || placed[i].y >= dy + int(dh)) continue;
            if (dx > int(sw / 2)) right = dx - gap;
            else left = dx + int(dw) + gap;
            break;
        }
    }
    TaskbarPlacePopups(placed, count, left, right, gap);
    uint32_t emitted = 0;
    for (unsigned i = 0; i < count && emitted < WM_TASKBAR_POPUP_SURFACE_LIMIT; ++i) {
        const auto p = placed[i];
        if (p.w <= 0) continue;
        out[emitted++] = {TaskbarPopupSurfaceKinds[unsigned(kinds[i])], p.x, p.y,
                          uint32_t(p.w), uint32_t(p.h), true, p.x - original[i].x};
    }
    return emitted;
}

static WmShellSurface WmPlacedTaskbarPopup(TaskbarPopup popup, uint32_t sw, uint32_t sh)
{
    WmShellSurface surfaces[unsigned(TaskbarPopup::Robot)]{};
    const uint32_t count = WmCollectTaskbarPopupSurfaces(sw, sh, surfaces);
    for (uint32_t i = 0; i < count; ++i)
        if (TaskbarPopupSurfaceKinds[unsigned(popup)] == surfaces[i].kind) return surfaces[i];
    return {};
}

static TaskbarPopup WmTaskbarPopupAt(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    WmShellSurface surfaces[unsigned(TaskbarPopup::Robot)]{};
    const uint32_t count = WmCollectTaskbarPopupSurfaces(sw, sh, surfaces);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& s = surfaces[i];
        if (DesktopRect{s.x, s.y, int(s.w), int(s.h)}.contains(x, y))
            return WmTaskbarPopupForSurface(s.kind);
    }
    return TaskbarPopup::None;
}

static DesktopRect WmInteractiveHudLayout(uint32_t sw, uint32_t sh)
{
    const auto panel = WmPlacedTaskbarPopup(TaskbarPopup::Performance, sw, sh);
    return {panel.x, panel.y, int(panel.w), int(panel.h)};
}

bool WmPerformanceHudRect(uint32_t sw, uint32_t sh, int32_t* x, int32_t* y, uint32_t* w, uint32_t* h)
{
    return WmPanelRect(WmInteractiveHudLayout(sw, sh), x, y, w, h);
}

bool WmTaskbarPopupPointerOwned(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarHidden() || WmLauncherVisible() || WmWindowMenuOpen()) return false;
    const auto hit = WmTaskbarPopupAt(x, y, sw, sh);
    if (hit != TaskbarPopup::None) return hit != TaskbarPopup::AppMenu;
    return WmTaskbarSystemPopupModal();
}

bool WmPerformanceHudPress(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    const auto panel = WmInteractiveHudLayout(sw, sh);
    if (!panel.contains(x, y)) return false;
    if (ChromePerformanceHudPinRect(WmChromeStyle(), panel).contains(x, y))
        WmTogglePopupPin(TaskbarPopup::Performance);
    return true;
}

static ChromePerformanceHudModel WmHudModel(DesktopRect rect)
{
    // Snapshot the histories together. Polling keys and rasterising the
    // result use the same data even when a client reports a new frame.
    static ChromePerformanceHudModel model{};
    static DesktopIntervals<> app, comp;
    static ThermalSample temp[ThermalGraphHistory];
    const uint64_t now = ApicTickCount();
    if (!model.telemetry.app || now - model.tick >= 500) {
        model.tick = now;
        model.telemetry = WmTelemetryModel(true, true);
        app = *model.telemetry.app;
        comp = *model.telemetry.compositor;
        model.telemetry.app = &app;
        model.telemetry.compositor = &comp;
        for (unsigned i = 0; i < model.telemetry.pointCount; ++i) temp[i] = model.telemetry.points[i];
        model.telemetry.points = temp;
    }
    model.rect = rect;
    return model;
}

static void WmCapturePopupPin(DesktopRect pin, int32_t mx, int32_t my, bool pinned, ChromeShellModel& snapshot)
{
    const bool hovered = pin.contains(mx, my);
    snapshot.mouseX = hovered ? pin.x : -1;
    snapshot.mouseY = hovered ? pin.y : -1;
    snapshot.popupPinned = pinned;
}

static void WmCaptureTrayFlyout(const WmShellSurface& surface, uint32_t sw, uint32_t sh,
                               uint64_t uptimeMs, int32_t mx, int32_t my, ChromeShellModel& snapshot)
{
    const auto popup = WmTaskbarPopupForSurface(surface.kind);
    if (popup == TaskbarPopup::Robot) {
        snapshot.kind = ChromeShellKind::TrayFlyout;
        snapshot.rect = {surface.x, surface.y, int(surface.w), int(surface.h)};
        snapshot.robotPopup = true;
        DebugNamedPresenceSnapshot(uptimeMs, snapshot.robot);
        snapshot.robotWorker = ShellServiceRobot();
        g_robotChat.Reconcile(snapshot.robotWorker);
        snapshot.robotComposer = g_robotChat;
        WmCapturePopupPin(ChromeTrayFlyoutPinRect(WmChromeStyle(), snapshot.rect), mx, my,
                          g_taskbarPopupPin.Is(popup), snapshot);
        return;
    }
    if (popup == TaskbarPopup::Build) {
        const auto info = WmBuildInformation(uptimeMs);
        const auto layout = WmBuildPopupLayout(sw, sh, info);
        const auto rect = layout.panel;
        if (rect.w <= 0 || rect.x != surface.x || rect.y != surface.y ||
            uint32_t(rect.w) != surface.w || uint32_t(rect.h) != surface.h) return;
        snapshot.kind = ChromeShellKind::TrayFlyout;
        snapshot.rect = rect;
        snapshot.buildPopup = true;
        snapshot.buildLayout = layout;
        snapshot.buildInfo = info;
        g_catalogPopup.displayedRevision = info.catalog.revision;
        if (info.catalog.page == DesktopBuildCatalog::Page::Confirm &&
            !g_catalogPopup.confirmVisible && layout.pageRows >= 4) {
            g_catalogPopup.visibleAfter = InputLatestSequence();
            g_catalogPopup.confirmVisible = true;
        }
        if (g_featureEdit.active && !g_featureEdit.visible &&
            layout.pageRows >= DesktopBuildFeatures::PreviewRows(g_featureEdit.length, layout.columns)) {
            g_featureEdit.visibleAfter = InputLatestSequence();
            g_featureEdit.visible = true;
        }
        snapshot.buildNotes = g_buildNotes;
        if (layout.pageRows)
            g_buildPopupFirst = DesktopDiskPageFirst(g_buildPopupFirst, layout.totalRows, layout.pageRows);
        snapshot.buildFirstRow = g_buildPopupFirst;
        const auto hover = layout.pin.contains(mx, my) ? layout.pin :
                           layout.previous.contains(mx, my) ? layout.previous :
                           layout.next.contains(mx, my) ? layout.next : DesktopRect{};
        WmCapturePopupPin(hover, mx, my, g_taskbarPopupPin.Is(TaskbarPopup::Build), snapshot);
        return;
    }
    if (popup == TaskbarPopup::Calendar) {
        const auto today = RtcReadTaskbarClock().date;
        const auto layout = WmCalendarPopupLayout(sw, sh, today);
        const auto rect = layout.panel;
        if (rect.w <= 0 || rect.x != surface.x || rect.y != surface.y ||
            uint32_t(rect.w) != surface.w || uint32_t(rect.h) != surface.h) return;
        snapshot.kind = ChromeShellKind::TrayFlyout;
        snapshot.rect = rect;
        snapshot.calendar = true;
        snapshot.calendarLayout = layout;
        snapshot.calendarToday = today;
        snapshot.calendarMonth = CalendarMonthValid(g_calendarMonth) ? g_calendarMonth : today.month;
        const auto hover = layout.pin.contains(mx, my) ? layout.pin :
                           layout.previous.contains(mx, my) ? layout.previous :
                           layout.next.contains(mx, my) ? layout.next : DesktopRect{};
        WmCapturePopupPin(hover, mx, my, g_taskbarPopupPin.Is(TaskbarPopup::Calendar), snapshot);
        return;
    }
    const auto panel = WmStatsPanel(popup);
    if (panel != DesktopStatsPanel::None) {
        const auto layout = WmStatsPopupLayout(sw, sh, panel);
        const auto rect = layout.panel;
        if (rect.w <= 0 || rect.x != surface.x || rect.y != surface.y ||
            uint32_t(rect.w) != surface.w || uint32_t(rect.h) != surface.h) return;
        snapshot.kind = ChromeShellKind::TrayFlyout;
        snapshot.rect = rect;
        snapshot.statsLayout = layout;
        snapshot.statsPanel = panel;
        const bool overBody = layout.body.contains(mx, my);
        const auto hover = layout.pin.contains(mx, my) ? layout.pin :
                           layout.modeToggle.contains(mx, my) ? layout.modeToggle :
                           layout.scrollUp.contains(mx, my) ? layout.scrollUp :
                           layout.scrollDown.contains(mx, my) ? layout.scrollDown :
                           overBody && layout.previous.contains(mx, my) ? layout.previous :
                           overBody && layout.next.contains(mx, my) ? layout.next : DesktopRect{};
        WmCapturePopupPin(hover, mx, my, g_taskbarPopupPin.Is(popup), snapshot);
        if (panel == DesktopStatsPanel::CpuMemory) {
            DesktopStatsRead(panel, snapshot.detailedStats);
            const auto cores = DesktopStatsCoreCount();
            auto& stats = snapshot.detailedStats;
            for (unsigned i = stats.coreCount; i < cores; ++i) stats.cores[i] = DetailedNoPercent;
            stats.coreCount = cores;
            if (layout.expanded && layout.coreRows) {
                snapshot.firstCoreRow = DesktopDiskPageFirst(g_cpuFirstRow, (cores + 1) / 2, layout.coreRows);
                g_cpuFirstRow = snapshot.firstCoreRow;
            }
            if (layout.body.h > 0) g_statsContentOffset = layout.contentOffset;
        } else {
            snapshot.hudTick = ShellCadenceTick;
            const bool app = panel == DesktopStatsPanel::App;
            const auto source = WmTelemetryModel(app, false, false);
            auto& telemetry = snapshot.telemetry;
            telemetry.hasApp = app;
            telemetry.hasCompositor = !app;
            if (app) WmCaptureCadence(telemetry.app, *source.app, uptimeMs);
            else WmCaptureCadence(telemetry.compositor, *source.compositor, uptimeMs);
        }
        return;
    }
    if (popup == TaskbarPopup::Disk) {
        const auto layout = WmDiskPopupLayout(sw, sh);
        // The worker can adopt a new volume count between choosing the
        // surface and building its model. Let the next frame use its geometry.
        if (!layout.pageRows || layout.panel.x != surface.x || layout.panel.y != surface.y ||
            uint32_t(layout.panel.w) != surface.w || uint32_t(layout.panel.h) != surface.h) return;
        snapshot.kind = ChromeShellKind::TrayFlyout;
        snapshot.rect = layout.panel;
        snapshot.diskLayout = layout;
        snapshot.diskPopup = true;
        g_diskPopupFirst = DesktopDiskReadPage(g_diskPopupFirst, layout.pageRows, snapshot.disk);
        snapshot.popupPinned = g_taskbarPopupPin.Is(TaskbarPopup::Disk);
        const auto hover = layout.pin.contains(mx, my) ? layout.pin :
                           layout.previous.contains(mx, my) ? layout.previous :
                           layout.next.contains(mx, my) ? layout.next : DesktopRect{};
        snapshot.mouseX = hover.w ? hover.x : -1;
        snapshot.mouseY = hover.h ? hover.y : -1;
        const auto stats = WmDesktopTelemetryRead();
        snapshot.telemetry.stats.readBytesPerSecond = WmShellRate(stats.readBytesPerSecond);
        snapshot.telemetry.stats.writeBytesPerSecond = WmShellRate(stats.writeBytesPerSecond);
        return;
    }
    const auto rect = WmTrayFlyoutLayout(sw, sh, popup);
    if (rect.w <= 0) return;
    const bool network = popup == TaskbarPopup::Network;
    const uint32_t address = __atomic_load_n(&g_netIndicatorAddress, __ATOMIC_ACQUIRE);
    if (network && address) {
        BootText label(snapshot.text, sizeof(snapshot.text));
        const auto* bytes = reinterpret_cast<const uint8_t*>(&address);
        for (unsigned i = 0; i < 4; ++i) {
            if (i) label.Add(".");
            label.Number(bytes[i]);
        }
    }
    snapshot.kind = ChromeShellKind::TrayFlyout;
    snapshot.rect = rect;
    WmCapturePopupPin(ChromeTrayFlyoutPinRect(WmChromeStyle(), rect), mx, my,
                      g_taskbarPopupPin.Is(popup), snapshot);
    snapshot.network = network;
    snapshot.networkConnected = address != 0;
    const auto source = WmTelemetryModel(false, !network);
    if (!network) {
        WmCaptureThermal(snapshot.telemetry, source, true);
        // Rows the rect was not sized for (PL1 first published after the
        // layout ran) wait for the next frame rather than overflow the panel.
        const auto power = WmPowerModel();
        const bool cpu = snapshot.telemetry.thermal;
        nvtelem::Sample gpu;
        const bool gpuRows = NvGpuTelemetryRead(&gpu);
        const unsigned powerRows = cpu ? ChromePowerRows(power) : 0;
        const int height = ChromeTrayFlyoutHeight(WmChromeStyle(), false, cpu, powerRows, gpuRows);
        if (height != rect.h) { snapshot.kind = ChromeShellKind::None; return; }
        if (cpu)
            snapshot.telemetry.power = power;
        if (gpuRows) {
            BootText sensor(snapshot.detail, sizeof(snapshot.detail));
            if (gpu.temp_mc == nvtelem::kNoTemp) sensor.Add("Unavailable");
            else {
                sensor.Number(uint32_t(gpu.temp_mc + 500) / 1000);
                sensor.Add(" " BROOK_CHROME_DEGREE "C");
            }
            nvtelem::FormatPopupActivity(gpu, snapshot.text, sizeof(snapshot.text));
        }
    }
    else if (snapshot.networkConnected) {
        snapshot.telemetry.stats.downBytesPerSecond = WmShellRate(source.stats.downBytesPerSecond);
        snapshot.telemetry.stats.upBytesPerSecond = WmShellRate(source.stats.upBytesPerSecond);
    }
}

static void WmCapturePerformanceHud(uint32_t sw, uint32_t sh, int32_t mx, int32_t my, ChromeShellModel& snapshot)
{
    const auto rect = WmPerformanceHudLayout(sw, sh);
    if (rect.w <= 0) return;
    const auto model = WmHudModel(rect);
    snapshot.kind = ChromeShellKind::PerformanceHud;
    snapshot.rect = model.rect;
    WmCapturePopupPin(ChromePerformanceHudPinRect(WmChromeStyle(), rect), mx, my,
                      g_taskbarPopupPin.Is(TaskbarPopup::Performance), snapshot);
    snapshot.hudTick = ShellCadenceTick;
    WmCaptureHudCadence(snapshot.telemetry, model);
    WmCaptureThermal(snapshot.telemetry, model.telemetry, true);
}

static void WmCaptureTaskbarInitial(ChromeShellEntry& entry, const LauncherItem* item, const char* title)
{
    int app = -1;
    if (item) {
        char key[LauncherLimits::KeyLength];
        LauncherItemKey(*item, key);
        app = g_launcherModel.FindApp(key);
    }
    const char* name = app >= 0 ? g_launcherModel.Name(uint32_t(app)) : item ? item->title : title;
    entry.initial = *name ? *name : '?';
    entry.color = app >= 0 ? g_launcherModel.IconColor(uint32_t(app)) : LauncherColor::Slate;
}

static void WmCaptureTaskbar(uint32_t screenW, uint32_t screenH, uint64_t uptimeMs,
                             int32_t mouseX, int32_t mouseY, ChromeShellModel& snapshot)
{
    if (!g_wmActive) return;
    LauncherReadGuard icons;
    snapshot.kind = ChromeShellKind::Taskbar;
    const auto& tray = ShellServiceTrayState();
    snapshot.tray.itemCount = tray.itemCount;
    for (uint32_t i = 0; i < tray.itemCount; ++i) snapshot.tray.items[i] = tray.items[i];
    snapshot.taskbar = GetTaskbarLayout(screenW, screenH);
    auto& layout = snapshot.taskbar;
    bool busy = false;
    for (int i = 0; i < layout.count; ++i) {
        const int index = layout.indices[i];
        layout.indices[i] = 0; // only the WM hit test needs these identities
        auto& entry = snapshot.entries[i];
        auto& icon = snapshot.icons[i];
        const int pin = TaskbarPinIndex(index);
        if (pin >= 0) {
            if (const auto* item = TaskbarPinItem(icons.get(), unsigned(pin))) {
                const int window = TaskbarPrimaryWindow(icons.get(), *item);
                if (window >= 0) {
                    entry.hasWindow = true;
                    entry.active = g_windows[window].focused && !g_windows[window].minimized;
                    entry.minimized = g_windows[window].minimized;
                } else {
                    SpinLockAcquire(&g_launchLock);
                    for (const auto& launch : g_launches.entries) {
                        if (!launch.present() || strcmp(item->catalogId, launch.identity)) continue;
                        entry.launch = true;
                        entry.busy = launch.busy();
                        break;
                    }
                    SpinLockRelease(&g_launchLock);
                }
                WmCaptureShellIcon(icon, item->iconPixels);
                if (!icon.present) WmCaptureTaskbarInitial(entry, item, item->title);
                busy |= entry.busy;
            }
            continue;
        }
        if (index <= -10) {
            const auto slot = static_cast<unsigned>(-10 - index);
            SpinLockAcquire(&g_launchLock);
            entry.busy = g_launches.entries[slot].busy();
            if (g_launchRequests[slot].hasIcon) WmCaptureShellIcon(icon, g_launchRequests[slot].icon);
            else {
                const auto& launch = g_launches.entries[slot];
                const LauncherItem* matched = nullptr;
                for (uint32_t item = 0; item < icons.get().count && !matched; ++item)
                    if (LaunchFeedbackTable::Exact(icons.get().items[item].catalogId, launch.identity)) matched = &icons.get().items[item];
                WmCaptureTaskbarInitial(entry, matched, launch.title);
            }
            SpinLockRelease(&g_launchLock);
            entry.launch = true;
            busy |= entry.busy;
            continue;
        }
        const Window& window = g_windows[index];
        entry.hasWindow = true;
        entry.active = window.focused && !window.minimized;
        entry.minimized = window.minimized;
        if (layout.buttons[i].w >= int(WmMetric(ChromeShellMetrics::TaskbarLabelMin)))
            WmStrCopy(entry.label, CaptureShellLabel(window.captureExcluded, WindowDisplayTitle(window)), sizeof(entry.label));
        const LauncherItem* matched = nullptr;
        WmCaptureShellIcon(icon, WindowIcon(window, icons.get(), &matched));
        if (!icon.present) WmCaptureTaskbarInitial(entry, matched, CaptureShellLabel(window.captureExcluded, WindowDisplayTitle(window)));
    }
    layout.nextIndex = 0;
    snapshot.launcherOpen = g_launcherOpen;
    if (layout.network.w > 0)
        snapshot.networkConnected = __atomic_load_n(&g_netIndicatorAddress, __ATOMIC_ACQUIRE) != 0;
    if (layout.volume.w > 0) {
        snapshot.volumeControl = g_volumeControl;
        snapshot.volumeAvailable = g_volumeAvailable;
    }
    if (layout.agent.w > 0) {
        const uint8_t agent = __atomic_load_n(&g_agentIndicatorState, __ATOMIC_ACQUIRE);
        snapshot.agentShown = true;
        snapshot.agentBusy = __atomic_load_n(&g_agentIndicatorBusy, __ATOMIC_ACQUIRE);
        snapshot.agentStale = agent == static_cast<uint8_t>(BridgePresenceState::Stale);
        snapshot.robotUnread = ShellServiceRobot().unread;
    }
    snapshot.uptimeMs = ShellCadenceTick + (busy ? (uptimeMs / 100 % 8) * 100 : 0);
    const DesktopRect bounds{0, layout.y, layout.screenW, layout.screenH - layout.y};
    const bool hovered = bounds.contains(mouseX, mouseY);
    snapshot.mouseX = hovered ? mouseX : -1;
    snapshot.mouseY = hovered ? mouseY : -1;
    WmCaptureShellIcon(snapshot.icons[ChromeShellModel::AppsIcon], icons.get().appsIcon);
    const bool comp = layout.metrics[4].w != 0, app = layout.metrics[5].w != 0;
    const auto source = WmTelemetryModel(app, layout.metrics[6].w != 0, false);
    auto& telemetry = snapshot.telemetry;
    if (layout.metrics[0].w > 0) telemetry.stats.cpuPercent = source.stats.cpuPercent;
    if (layout.metrics[1].w > 0) telemetry.stats.memoryPercent = source.stats.memoryPercent;
    if (layout.metrics[3].w > 0) {
        telemetry.stats.downBytesPerSecond = WmShellRate(source.stats.downBytesPerSecond);
        telemetry.stats.upBytesPerSecond = WmShellRate(source.stats.upBytesPerSecond);
    }
    if (comp) {
        telemetry.hasCompositor = true;
        WmCaptureCadence(telemetry.compositor, *source.compositor, uptimeMs, snapshot.uptimeMs);
    }
    if (app) {
        telemetry.hasApp = true;
        WmCaptureCadence(telemetry.app, *source.app, uptimeMs, snapshot.uptimeMs, true);
    }
    WmCaptureThermal(telemetry, source, false);
    if (layout.hud.w > 0) {
        snapshot.hudTick = ShellCadenceTick;
        WmCaptureHudCadence(snapshot.compactTelemetry, WmHudModel(layout.hud));
    }
}

// Tooltips float above the taskbar, centred on the hovered control. The
// launcher, volume popup and tray flyout take precedence.
static bool WmTrayTooltip(uint32_t screenW, uint32_t screenH, int32_t mx, int32_t my,
                          char (&text)[48], const char*& detail, DesktopRect& box)
{
    if (!g_wmActive || g_launcherOpen || g_volumePopupOpen || WmTrayFlyoutVisible() || WmTaskbarHidden() ||
        WmInteractiveHudLayout(screenW, screenH).w > 0) return false;
    const TaskbarLayout l = GetTaskbarLayout(screenW, screenH);
    const WmRect* anchor = nullptr;
    if (l.metrics[2].contains(mx, my)) {
        anchor = &l.metrics[2];
        WmStrCopy(text, "Disk", sizeof(text));
    } else if (l.volume.contains(mx, my)) {
        anchor = &l.volume;
        TaskbarVolumeTooltip(text, g_volumeControl, g_volumeAvailable);
    } else if (l.metrics[6].w && l.metrics[6].contains(mx, my)) {
        anchor = &l.metrics[6];
        DesktopThermalTooltip(text);
    } else if (l.agent.w && l.agent.contains(mx, my)) {
        anchor = &l.agent;
        AgentIndicatorTooltip(text);
    } else if (l.network.contains(mx, my)) {
        anchor = &l.network;
        const uint32_t address = __atomic_load_n(&g_netIndicatorAddress, __ATOMIC_ACQUIRE);
        if (address) {
            const uint8_t* o = reinterpret_cast<const uint8_t*>(&address);
            WmStrCopy(text, "Network: ", sizeof(text));
            char* out = text + strlen(text);
            for (int i = 0; i < 4; ++i) {
                DesktopNumber(out, o[i]);
                while (*out) ++out;
                if (i < 3) *out++ = '.';
            }
            *out = 0;
        } else WmStrCopy(text, "Network: disconnected", sizeof(text));
    }
    if (!anchor) {
        constexpr unsigned metrics[] = {0, 1, 4, 5};
        const char* labels[] = {"CPU usage", "Memory usage", "Compositor frame timing", "App frame timing"};
        for (unsigned i = 0; i < 4; ++i) {
            if (!l.metrics[metrics[i]].contains(mx, my)) continue;
            anchor = &l.metrics[metrics[i]];
            WmStrCopy(text, labels[i], sizeof(text));
            if (i >= 2) {
                const bool app = metrics[i] == 5;
                const auto telemetry = WmTelemetryModel(app, false, false);
                const auto& bins = (app ? telemetry.app : telemetry.compositor)->bins;
                constexpr unsigned columns = ChromeTaskbarSpacing::GraphBars;
                const int pitch = WmMetric(3);
                const int fromGraph = mx - (anchor->x + anchor->w - int(columns) * pitch);
                const uint64_t now = ApicTickCount();
                const auto sample = fromGraph >= 0 && pitch > 0 ?
                    bins.Column(now, unsigned(fromGraph / pitch), columns) : bins.Read(now);
                static char cadenceDetail[64];
                BootText value(cadenceDetail, sizeof(cadenceDetail));
                if (sample.count) {
                    value.Add("p80 "); value.Number(sample.p80); value.Add(" ms");
                    value.Add("  max "); value.Number(sample.max); value.Add(" ms");
                } else value.Add("No frames in this interval");
                detail = cadenceDetail;
            }
            break;
        }
    }
    if (!anchor) {
        const WmRect* controls[] = {&l.apps, &l.next};
        const char* labels[] = {"Applications", "More applications and windows"};
        for (unsigned i = 0; i < sizeof(controls) / sizeof(*controls); ++i) {
            if (!controls[i]->contains(mx, my)) continue;
            anchor = controls[i];
            WmStrCopy(text, labels[i], sizeof(text));
            break;
        }
    }
    if (!anchor) {
        for (int i = 0; i < l.count; ++i) {
            if (!l.buttons[i].contains(mx, my)) continue;
            const int index = l.indices[i];
            const int pin = TaskbarPinIndex(index);
            if (pin >= 0) {
                LauncherReadGuard reader;
                if (const auto* item = TaskbarPinItem(reader.get(), unsigned(pin)))
                    WmStrCopy(text, item->title, sizeof(text));
            } else if (index <= -10) {
                SpinLockAcquire(&g_launchLock);
                const LaunchFeedback entry = g_launches.entries[-10 - index];
                SpinLockRelease(&g_launchLock);
                WmStrCopy(text, entry.busy() ? "Starting: " :
                    entry.phase == LaunchPhase::TimedOut ? "Still waiting: " :
                    entry.phase == LaunchPhase::Exited ? "Exited without a window: " : "Launch failed: ", sizeof(text));
                const size_t length = strlen(text);
                WmStrCopy(text + length, entry.title, sizeof(text) - length);
            } else {
                const auto& window = g_windows[index];
                WmStrCopy(text, CaptureShellLabel(window.captureExcluded, WindowDisplayTitle(window)), sizeof(text));
            }
            if (!text[0]) break;
            anchor = &l.buttons[i];
            break;
        }
    }
    if (!anchor && l.build.contains(mx, my)) {
        anchor = &l.build;
        // Payload (or "Brook build"), then commit with any dirty suffix and the build date.
        static char buildDetail[64];
        WmStrCopy(text, g_buildPayloadId[0] ? g_buildPayloadId : "Brook build", sizeof(text));
        WmStrCopy(buildDetail, BuildGitHash(), sizeof(buildDetail));
        const size_t used = strlen(buildDetail);
        WmStrCopy(buildDetail + used, "  built ", sizeof(buildDetail) - used);
        WmStrCopy(buildDetail + strlen(buildDetail), "commit ", sizeof(buildDetail) - strlen(buildDetail));
        WmStrCopy(buildDetail + strlen(buildDetail), BuildDate(), sizeof(buildDetail) - strlen(buildDetail));
        detail = buildDetail;
    }
    if (!anchor) return false;
    const ChromeStyle style = WmChromeStyle();
    const int margin = WmMetric(4);
    int width = ChromeTooltipWidth(style, text, detail);
    if (width > int(screenW) - 2 * margin) width = int(screenW) - 2 * margin;
    box = TaskbarTooltipBox(*anchor, width, ChromeTooltipHeight(style, detail != nullptr), l.y,
                            WmMetric(ChromeShellMetrics::PanelMargin), static_cast<int>(screenW), margin);
    return box.w > 0 && box.h > 0;
}

bool WmTrayTooltipGetRect(uint32_t screenW, uint32_t screenH, int32_t mx, int32_t my,
                          int32_t* outX, int32_t* outY, uint32_t* outW, uint32_t* outH)
{
    char text[48]{};
    const char* detail = nullptr;
    DesktopRect box{};
    if (!WmTrayTooltip(screenW, screenH, mx, my, text, detail, box)) return false;
    *outX = box.x; *outY = box.y; *outW = static_cast<uint32_t>(box.w); *outH = static_cast<uint32_t>(box.h);
    return true;
}

static void WmCaptureTooltip(uint32_t screenW, uint32_t screenH, int32_t mx, int32_t my,
                             ChromeShellModel& snapshot)
{
    char text[48]{};
    const char* detail = nullptr;
    DesktopRect box{};
    if (!WmTrayTooltip(screenW, screenH, mx, my, text, detail, box)) return;
    snapshot.kind = ChromeShellKind::Tooltip;
    snapshot.rect = box;
    WmStrCopy(snapshot.text, text, sizeof(snapshot.text));
    if (detail) WmStrCopy(snapshot.detail, detail, sizeof(snapshot.detail));
}

int WmTaskbarHitTest(int32_t mx, int32_t my, uint32_t screenW, uint32_t screenH)
{
    if (mx < 0 || my < 0 || mx >= static_cast<int32_t>(screenW) || my >= static_cast<int32_t>(screenH)) return -1;
    if (WmTaskbarHidden()) return -1;
    const TaskbarLayout l = GetTaskbarLayout(screenW, screenH);
    if (l.apps.contains(mx, my)) return -3;
    if (l.next.contains(mx, my)) {
        const int pin = TaskbarPinIndex(l.nextIndex);
        if (pin >= 0) return TaskbarPinPageBase - pin;
        return l.nextIndex <= -10 ? l.nextIndex - 90 : l.nextIndex;
    }
    for (int i = 0; i < l.count; ++i)
        if (l.buttons[i].contains(mx, my)) return l.indices[i];
    return -1;
}


static const LauncherItem* TaskbarWindowItem(const Window& window, const LauncherSnapshot& catalog)
{
    return FindLauncherWindowItem(catalog.items, catalog.count, window.taskbarCatalogId, window.appId);
}

void WmTaskbarLaunchAnother(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    if (WmTaskbarHidden() || WmWindowMenuOpen()) return;
    const auto layout = GetTaskbarLayout(sw, sh);
    int target = -1;
    for (int i = 0; i < layout.count; ++i) {
        if (!layout.buttons[i].contains(x, y)) continue;
        target = layout.indices[i];
        break;
    }
    const int pin = TaskbarPinIndex(target);
    if (pin < 0 && (target < 0 || target >= int(WM_MAX_WINDOWS))) return;
    LauncherReadGuard reader;
    const auto& catalog = reader.get();
    const LauncherItem* item = nullptr;
    if (pin >= 0) item = TaskbarPinItem(catalog, unsigned(pin));
    else {
        VfbGuard guard;
        const auto& window = g_windows[target];
        if (window.proc && window.visible) item = TaskbarWindowItem(window, catalog);
    }
    if (!item) return;
    uint64_t token = 0;
    bool coalesced = false;
    AdmitLauncherItem(catalog, int(item - catalog.items), false, &token, &coalesced, true);
}

bool WmTaskbarStatsContains(int32_t x, int32_t y, uint32_t sw, uint32_t sh)
{
    return !WmTaskbarHidden() && ChromeTaskbarStatsContains(GetTaskbarLayout(sw, sh), x, y);
}

static DesktopRect TaskbarContextMenuRect(uint32_t sw, uint32_t sh)
{
    return ChromeWindowMenuRect(WmChromeStyle(), g_taskbarContextMenu.x, g_taskbarContextMenu.y, 1,
                                int(sw), int(WmDesktopHeight(sh)));
}

static bool TaskbarContextMenuValid(const LauncherSnapshot& catalog)
{
    const auto& menu = g_taskbarContextMenu;
    if (!menu.open || WmTaskbarHidden()) return false;
    if (menu.taskManager) return true;
    if ((g_launcherModel.DesktopPins().Find(menu.key) >= 0) != menu.pinned) return false;
    const auto* item = TaskbarCatalogItem(catalog, menu.key);
    if (!item) return false;
    if (menu.window < 0) return menu.pinned;
    if (menu.window >= int(WM_MAX_WINDOWS)) return false;
    const auto& w = g_windows[menu.window];
    return w.proc && w.visible && w.creationIdentity == menu.identity && TaskbarWindowItem(w, catalog) == item;
}

static bool TaskbarContextMenuPointer(uint32_t sw, uint32_t sh, int32_t x, int32_t y, bool pressed, int button)
{
    if (g_taskbarContextMenu.open) {
        bool openTaskManager = false;
        {
            LauncherReadGuard reader;
            VfbGuard guard;
            if (!TaskbarContextMenuValid(reader.get())) { TaskbarContextMenuCloseLocked(); return false; }
            if (!pressed) return true;
            auto& menu = g_taskbarContextMenu;
            const auto rect = TaskbarContextMenuRect(sw, sh);
            if (!button && ChromeTrayMenuRowRect(WmChromeStyle(), rect, 0).contains(x, y)) {
                if (menu.taskManager) openTaskManager = true;
                else if (g_launcherModel.DesktopPins().Toggle(menu.key)) TaskbarNotePins();
            }
            TaskbarContextMenuCloseLocked();
        }
        if (openTaskManager) WmOpenTaskManager();
        return true;
    }
    if (!pressed || button != 1 || WmWindowMenuOpen() || WmLauncherVisible() || WmTaskbarHidden() ||
        y < int32_t(WmTaskbarTop(sh))) return false;
    const auto layout = GetTaskbarLayout(sw, sh);
    const bool taskManager = ChromeTaskbarStatsContains(layout, x, y);
    {
        LauncherReadGuard reader;
        VfbGuard guard;
        TaskbarContextMenuState menu{};
        menu.taskManager = taskManager;
        if (!taskManager) {
            const int target = WmTaskbarHitTest(x, y, sw, sh);
            const int pin = TaskbarPinIndex(target);
            if (pin < 0 && (target < 0 || target >= int(WM_MAX_WINDOWS))) return false;
            if (layout.next.contains(x, y)) return false;
            const auto& catalog = reader.get();
            const Window* w = pin >= 0 ? nullptr : &g_windows[target];
            if (w && (!w->proc || !w->visible)) return false;
            const auto* item = w ? TaskbarWindowItem(*w, catalog) : TaskbarPinItem(catalog, unsigned(pin));
            const char* key = item ? TaskbarKeyForItem(catalog, item) : nullptr;
            if (!key) return false;
            WmStrCopy(menu.key, key, sizeof(menu.key));
            menu.window = w ? target : -1;
            menu.identity = w ? w->creationIdentity : 0;
            menu.pinned = g_launcherModel.DesktopPins().Find(key) >= 0;
        }
        menu.x = x;
        menu.y = y;
        menu.open = true;
        g_taskbarContextMenu = menu;
    }
    const auto& tray = ShellServiceTrayState();
    if (tray.menuOwner && !g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, tray.menuOwner))
        ShellServiceQueueTrayInput({TrayInputKind::DismissMenu, tray.menuOwner, 0, x, y});
    WmVolumePopupClose();
    WmTrayFlyoutClose();
    CompositorMarkDirty();
    CompositorWake();
    return true;
}

static int ShellTrayAt(const ChromeTaskbarLayout& bar, int32_t x, int32_t y)
{
    for (uint32_t i = 0; i < bar.trayAppCount; ++i)
        if (bar.trayApps[i].contains(x, y)) return static_cast<int>(i);
    return -1;
}

void WmGetShellTrayGeometry(uint32_t sw, uint32_t sh, int32_t x, int32_t y, WmShellTrayGeometry& out)
{
    out = {};
    const auto& tray = ShellServiceTrayState();
    const uint32_t owner = WmVisibleTrayMenuOwner();
    g_taskbarPopupPin.RetainAppMenu(owner);
    const auto style = WmChromeStyle();
    const auto hud = WmInteractiveHudLayout(sw, sh);
    if (!SystemNotificationsEnabled() && tray.notice.id) {
        const auto notice = ChromeNoticeRect(style, sw, WmDesktopHeight(sh), tray.notice.actionCount);
        if (hud.w <= 0 || notice.x >= hud.x + hud.w || hud.x >= notice.x + notice.w ||
            notice.y >= hud.y + hud.h || hud.y >= notice.y + notice.h)
            out.notice = notice;
    }
    // The window menu borrows the tray menu's surface (wm_window_menu.inc).
    if (g_windowMenu.open) {
        out.popup = WindowMenuRectLocked(sw, sh);
        out.menu = out.windowMenu = out.popup.w > 0;
        return;
    }
    if (g_taskbarContextMenu.open) {
        LauncherReadGuard reader;
        VfbGuard guard;
        if (TaskbarContextMenuValid(reader.get())) {
            out.popup = TaskbarContextMenuRect(sw, sh);
            out.menu = out.windowMenu = out.popup.w > 0;
            return;
        }
        TaskbarContextMenuCloseLocked();
    }
    if (!tray.itemCount || WmTaskbarHidden() || WmLauncherVisible()) return;
    if (owner) {
        const auto place = WmPlacedTaskbarPopup(TaskbarPopup::AppMenu, sw, sh);
        out.popup = {place.x, place.y, int(place.w), int(place.h)};
        out.menu = place.w > 0;
        return;
    }
    if (WmVolumePopupVisible() || WmTrayFlyoutVisible() ||
        y < static_cast<int32_t>(WmTaskbarTop(sh))) return;
    const auto bar = GetTaskbarLayout(sw, sh);
    if (hud.w > 0) return;
    const int hover = ShellTrayAt(bar, x, y);
    if (hover < 0) return;
    const auto& item = tray.items[hover];
    const auto anchor = bar.trayApps[hover];
    const int widthLimit = static_cast<int>(sw) - int(style.M(16));
    if (widthLimit <= 0) return;
    int width = style.TextWidth(item.title, ChromeFont::Label);
    const int detail = style.TextWidth(item.tooltip, ChromeFont::Label);
    if (detail > width) width = detail;
    width += 2 * ChromeTooltipPadding(style);
    if (width > widthLimit) width = widthLimit;
    const int height = style.Line(ChromeFont::Label) * (item.tooltip[0] ? 2 : 1) + 2 * style.M(8);
    int start = anchor.x + anchor.w - width;
    if (start < int(style.M(8))) start = style.M(8);
    if (anchor.y >= height + int(style.M(8)))
        out.popup = {start, anchor.y - height - int(style.M(8)), width, height};
}

bool WmShellTrayPointer(uint32_t sw, uint32_t sh, int32_t x, int32_t y,
                       bool pressed, int button, int scroll)
{
    if (WindowMenuPointer(sw, sh, x, y, pressed, button) ||
        TaskbarContextMenuPointer(sw, sh, x, y, pressed, button)) return true;
    const auto& tray = ShellServiceTrayState();
    if (!tray.itemCount && (SystemNotificationsEnabled() || !tray.notice.id)) return false;
    WmShellTrayGeometry geometry{};
    WmGetShellTrayGeometry(sw, sh, x, y, geometry);
    const auto style = WmChromeStyle();
    auto send = [&](TrayInputKind kind, uint32_t id, int32_t argument) {
        ShellServiceQueueTrayInput({kind, id, argument, x, y});
    };
    const bool pinned = g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, tray.menuOwner);
    if (geometry.menu && (geometry.popup.contains(x, y) ||
        (!pinned && WmTaskbarPopupAt(x, y, sw, sh) == TaskbarPopup::None))) {
        if (pressed) {
            if (!geometry.popup.contains(x, y)) send(TrayInputKind::DismissMenu, tray.menuOwner, 0);
            else if (!button && ChromeTrayMenuPinRect(style, geometry.popup).contains(x, y)) {
                WmTogglePopupPin(TaskbarPopup::AppMenu, tray.menuOwner);
                if (pinned) {
                    WmVolumePopupClose();
                    WmTrayFlyoutClose();
                }
            }
            else if (!button) for (uint32_t i = 0; i < tray.menuCount; ++i) {
                const auto& row = tray.menu[i];
                if (row.enabled && !row.separator && ChromeTrayMenuRowRect(style, geometry.popup, i, true).contains(x, y))
                    send(pinned ? TrayInputKind::MenuSelectPinned : TrayInputKind::MenuSelect, tray.menuOwner, row.id);
            }
        }
        return true;
    }
    if (!SystemNotificationsEnabled() && geometry.notice.contains(x, y) &&
        !WmLauncherVisible() && !WmVolumePopupVisible() && !WmTrayFlyoutVisible()) {
        if (pressed && !button) {
            const auto action = ChromeNoticeHit(style, geometry.notice, tray.notice.actionCount, x, y);
            if (action >= -1)
                ShellServiceQueueTrayInput({action < 0 ? TrayInputKind::CloseNotice :
                    TrayInputKind::NoticeAction, tray.notice.id, action, int32_t(tray.noticeRevision), 0});
        }
        return true;
    }
    if (!tray.itemCount || WmTaskbarHidden() || WmLauncherVisible() ||
        WmTaskbarSystemPopupModal() || y < static_cast<int32_t>(WmTaskbarTop(sh))) return false;
    const int hover = ShellTrayAt(GetTaskbarLayout(sw, sh), x, y);
    if (hover < 0) return false;
    if (pressed && button <= 1) {
        const bool popupPinned = g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, tray.menuOwner);
        if (!button) send(popupPinned ? TrayInputKind::ActivateWithoutMenu : TrayInputKind::Activate,
                          tray.items[hover].id, 0);
        else if (!popupPinned) send(TrayInputKind::Context, tray.items[hover].id, 0);
        else if (tray.items[hover].id == tray.menuOwner) WmPreferPopup(TaskbarPopup::AppMenu);
    }
    if (scroll) send(TrayInputKind::Scroll, tray.items[hover].id, scroll);
    return true;
}

// The compositor owns this snapshot. Buttons use the same IDs and geometry
// as the accepted display list, including replacements at identical positions.
static struct {
    ChromeNoticeCard cards[NoticeStackLimit];
    DesktopRect rects[NoticeStackLimit];
    ChromeNoticeHistoryItem history[NoticeHistoryLimit];
    DesktopRect bounds;
    uint32_t count, historyCount;
    uint64_t key;
    bool visible, centre;
} g_notificationFrame;
static bool g_notificationHistoryOpen;
static uint32_t g_notificationHistoryOffset;

bool WmNotificationSurface(uint32_t sw, uint32_t sh, WmShellSurface& surface)
{
    auto& frame = g_notificationFrame;
    frame = {};
    if (!SystemNotificationsEnabled() || !g_wmActive || WmLauncherVisible() ||
        WmVolumePopupVisible() || WmTrayFlyoutVisible()) return false;
    const auto& app = ShellServiceTrayState();
    const auto style = WmChromeStyle();
    const uint32_t height = WmDesktopHeight(sh);
    frame.key = 0xcbf29ce484222325ull;
    const auto mix = [&](uint64_t value){frame.key = (frame.key ^ value) * 0x100000001b3ull;};
    if (g_notificationHistoryOpen) {
        frame.centre = true;
        ChromeNoticeHistoryItem system[NoticeHistoryLimit]{};
        const auto systemCount = SystemNoticeHistory(system, NoticeHistoryLimit);
        const uint32_t count = systemCount + app.historyCount;
        auto& offset = g_notificationHistoryOffset;
        if (offset >= count) offset = count ? count - 1 : 0;
        frame.bounds = ChromeNoticeHistoryRect(style, sw, height, count - offset);
        if (!frame.bounds.w) return false;
        uint32_t si = 0, ai = 0, skip = offset;
        while ((si < systemCount || ai < app.historyCount) && frame.historyCount < NoticeHistoryLimit) {
            const bool useSystem = ai == app.historyCount ||
                (si < systemCount && system[si].tick >= app.history[ai].tick);
            const auto& row = useSystem ? system[si++] : app.history[ai++];
            if (skip) { --skip; continue; }
            frame.history[frame.historyCount++] = row;
            mix(row.tick); mix(uint64_t(row.state));
            for (const auto ch : row.title) mix(uint8_t(ch));
            for (const auto ch : row.app) mix(uint8_t(ch));
        }
    } else {
        ChromeNoticeCard system[NoticeStackLimit]{};
        const auto systemCount = SystemNoticeStack(system, NoticeStackLimit);
        uint32_t si = 0, ai = 0;
        int bottom = 0;
        while ((si < systemCount || ai < app.noticeCount) && frame.count < NoticeStackLimit) {
            const bool useSystem = ai == app.noticeCount ||
                (si < systemCount && system[si].severity >= app.notices[ai].severity);
            const auto& card = useSystem ? system[si++] : app.notices[ai++];
            const auto rect = ChromeNoticeStackRect(style, sw, height, card.content.actionCount, bottom);
            if (!rect.w) break;
            if (!frame.count) frame.bounds = rect;
            bottom = rect.y + rect.h;
            frame.bounds.h = bottom - frame.bounds.y;
            frame.cards[frame.count] = card;
            frame.rects[frame.count++] = rect;
            mix(card.content.id); mix(card.revision);
        }
    }
    const auto& bounds = frame.bounds;
    if (!bounds.w) return false;
    surface = {frame.centre ? WmShellSurfaceKind::NotificationHistory : WmShellSurfaceKind::Notification,
               bounds.x, bounds.y, uint32_t(bounds.w), uint32_t(bounds.h), true};
    return true;
}

uint64_t WmNotificationKey()
{
    if (SystemNotificationsEnabled()) return g_notificationFrame.key;
    const auto& tray = ShellServiceTrayState();
    return (uint64_t(tray.notice.id) << 32) | tray.noticeRevision;
}
void WmNotificationVisible(bool visible) { g_notificationFrame.visible = visible; }

bool WmNotificationPointer(int32_t x, int32_t y, uint32_t sw, uint32_t sh, bool pressed, int button, int scroll)
{
    const auto& frame = g_notificationFrame;
    if (y >= int32_t(WmDesktopHeight(sh)) && !WmTaskbarHiddenOn(0) &&
        GetTaskbarLayout(sw, sh).notifications.contains(x, y)) {
        if (pressed && !button) {
            g_notificationHistoryOpen = !g_notificationHistoryOpen;
            g_notificationHistoryOffset = 0;
            WmLauncherClose();
            CompositorMarkDirty();
            CompositorWake();
        }
        return true;
    }
    if (!frame.visible || !frame.bounds.contains(x, y)) {
        if (pressed && g_notificationHistoryOpen) {
            g_notificationHistoryOpen = false;
            CompositorMarkDirty();
        }
        return false;
    }
    const auto style = WmChromeStyle();
    if (frame.centre) {
        if (pressed && !button && ChromeNoticeCloseRect(style, frame.bounds).contains(x, y)) {
            g_notificationHistoryOpen = false;
            CompositorMarkDirty();
        }
        if (scroll < 0 && frame.historyCount > 1) {
            ++g_notificationHistoryOffset;
            CompositorMarkDirty();
        } else if (scroll > 0 && g_notificationHistoryOffset) {
            --g_notificationHistoryOffset;
            CompositorMarkDirty();
        }
        return true;
    }
    for (uint32_t i = 0; i < frame.count; ++i) {
        const auto& rect = frame.rects[i];
        if (!rect.contains(x, y)) continue;
        if (pressed && !button) {
            const auto& card = frame.cards[i];
            const auto id = card.content.id;
            const auto action = ChromeNoticeHit(style, rect, card.content.actionCount, x, y);
            if (action >= -1 && id) {
                if (SystemNoticeId(id)) SystemNoticeDispatch(id, action);
                else ShellServiceQueueTrayInput({action < 0 ? TrayInputKind::CloseNotice :
                     TrayInputKind::NoticeAction, id, action, int32_t(card.revision), 0});
            }
        }
        return true;
    }
    return true;
}

static void WmCaptureAppTray(const WmShellSurface& surface, uint32_t sw, uint32_t sh,
                            int32_t x, int32_t y, ChromeShellModel& model)
{
    const auto& tray = ShellServiceTrayState();
    model.rect = {surface.x, surface.y, int(surface.w), int(surface.h)};
    model.mouseX = x;
    model.mouseY = y;
    if (surface.kind == WmShellSurfaceKind::Notification) {
        model.kind = ChromeShellKind::Notification;
        if (!SystemNotificationsEnabled()) {
            model.tray.notice = tray.notice;
            return;
        }
        model.tray.noticeCount = g_notificationFrame.count;
        for (uint32_t i = 0; i < model.tray.noticeCount; ++i) {
            model.tray.notices[i] = g_notificationFrame.cards[i];
            model.noticeRects[i] = g_notificationFrame.rects[i];
        }
    } else if (surface.kind == WmShellSurfaceKind::NotificationHistory) {
        model.kind = ChromeShellKind::NotificationHistory;
        model.tray.historyCount = g_notificationFrame.historyCount;
        for (uint32_t i = 0; i < model.tray.historyCount; ++i)
            model.tray.history[i] = g_notificationFrame.history[i];
    } else if (surface.kind == WmShellSurfaceKind::AppTrayMenu) {
        model.kind = ChromeShellKind::AppTrayMenu;
        if (g_windowMenu.open) {
            model.tray.menuCount = g_windowMenu.count;
            for (uint32_t i = 0; i < g_windowMenu.count; ++i) model.tray.menu[i] = g_windowMenu.rows[i];
            return;
        }
        if (g_taskbarContextMenu.open) {
            LauncherReadGuard reader;
            VfbGuard guard;
            if (!TaskbarContextMenuValid(reader.get())) { model.kind = ChromeShellKind::None; return; }
            model.tray.menuCount = 1;
            auto& row = model.tray.menu[0];
            if (g_taskbarContextMenu.taskManager) { row = ChromeTaskManagerMenuRow; return; }
            row.id = 1;
            row.enabled = g_taskbarContextMenu.pinned || g_launcherModel.DesktopPins().Count() < TaskbarPins::Capacity;
            WmStrCopy(row.label, g_taskbarContextMenu.pinned ? "Unpin from taskbar" : "Pin to taskbar", sizeof(row.label));
            return;
        }
        model.popupPinnable = true;
        model.popupPinned = g_taskbarPopupPin.Is(TaskbarPopup::AppMenu, tray.menuOwner);
        model.tray.menuCount = tray.menuCount;
        for (uint32_t i = 0; i < tray.menuCount; ++i) model.tray.menu[i] = tray.menu[i];
    } else {
        const int hover = ShellTrayAt(GetTaskbarLayout(sw, sh), x, y);
        if (hover < 0) return;
        model.kind = ChromeShellKind::Tooltip;
        WmStrCopy(model.text, tray.items[hover].title, sizeof(model.text));
        WmStrCopy(model.detail, tray.items[hover].tooltip, sizeof(model.detail));
    }
}
