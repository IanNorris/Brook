#pragma once
// Shell-surface layouts and display list builders (compositor refactor stage
// 1.2): taskbar, launcher, tray flyouts, boot toast and performance HUD. The WM snapshots its state into the models below
// (wm_shell_*.inc); the builders read only the model and the style. These
// are the pieces a user-mode shell takes over at stage 3. Freestanding.
#include <stdint.h>
#include "chrome_style.h"
#include "desktop_telemetry.h"
#include "thermal_sampler.h"
#include "taskbar_volume.h"
#include "desktop_calendar.h"
#include "desktop_build_info.h"
#include "desktop_disk_popup.h"
#include "desktop_stats_popup.h"

#include "launcher_model.h"
#include "chrome_tray.h"
#include "chrome_media.h"
#include "named_bridge_presence_view.h"
#include "chrome_robot.h"
#include "../../shared/brook_debug_pairing_ui.h"

namespace brook {

// Logical sizes at 100% (window.h's WM_TASKBAR_* and the launcher's
// LAUNCHER_* are these values). Taskbar targets (stage 2.1, DESIGN.md
// "Sizes"): the full 48 px height and abutting, the launcher button 56 wide,
// window buttons 48 to 188 (sized to their label); each draws a visual pill
// inset 5 top and bottom and 2 each side (38 high), so a click anywhere in
// the column hits it. Task icons are 20, labels 12 px with 12 px padding.
struct ChromeShellMetrics {
    static constexpr uint32_t TaskbarButtonWidth = 48, TaskbarButtonHeight = 48, TaskbarPadding = 0;
    static constexpr uint32_t TaskbarMaxButtonWidth = 188, TaskbarLauncherWidth = 56, TaskbarPillInsetX = 2, TaskbarPillInsetY = 5;
    static constexpr uint32_t TaskbarIcon = 20, TaskbarButtonPad = 12, TaskbarLabelGap = 8, TaskbarLabelMin = 72;
    static constexpr uint32_t PanelMargin = 8; // shell panels: from the screen edge and the taskbar
    static constexpr uint32_t LauncherIconSize = 24; // icon sources (24x24 ARGB); the launcher is chrome_launcher.h
};

inline void DesktopNumber(char* out, unsigned value) {
    char rev[12]; unsigned n = 0;
    do { rev[n++] = '0' + value % 10; value /= 10; } while (value && n < sizeof(rev));
    while (n) *out++ = rev[--n];
    *out = 0;
}
// Decimal MB/s, one fractional digit. Never calls the potentially locking printf.
inline void DesktopRate(char* out, uint64_t bytes) {
    uint64_t tenths = bytes / 100000; if (tenths > 99999) tenths = 99999;
    DesktopNumber(out, static_cast<unsigned>(tenths / 10)); while (*out) ++out;
    *out++ = '.'; *out++ = '0' + tenths % 10; *out = 0;
}

// ---------------------------------------------------------------------------
// Taskbar
// ---------------------------------------------------------------------------

static constexpr uint32_t ChromeTaskbarButtonLimit = 40 + TaskbarPins::Capacity; // windows, launch feedback and app pins

struct ChromeTaskbarLayout {
    int y, textY, screenW, screenH;
    DesktopRect apps, next, clock, network, volume, agent, build, hud, pairing;
    DesktopRect separators[2]; // after the launcher button; before the tray
    DesktopRect metrics[7];
    DesktopRect trayApps[TrayItemLimit];
    DesktopRect notifications;
    uint32_t trayAppCount;
    DesktopRect buttons[ChromeTaskbarButtonLimit];
    int indices[ChromeTaskbarButtonLimit];
    int count, nextIndex;
    char clockText[32], clockDate[24], buildText[32];
};

inline bool ChromeTaskbarStatsContains(const ChromeTaskbarLayout& layout, int x, int y)
{
    return layout.metrics[0].contains(x, y) || layout.metrics[1].contains(x, y) ||
           layout.metrics[4].contains(x, y) || layout.metrics[5].contains(x, y);
}

inline int ChromeTaskbarButtonAt(const ChromeTaskbarLayout& layout, int x, int y)
{
    for (int i = 0; i < layout.count; ++i)
        if (layout.buttons[i].contains(x, y)) return i;
    return -1;
}

inline bool ChromeTaskbarBackgroundContains(const ChromeTaskbarLayout& layout, int x, int y)
{
    if (x < 0 || x >= layout.screenW || y < layout.y || y >= layout.screenH ||
        layout.apps.contains(x, y) || layout.next.contains(x, y) || layout.clock.contains(x, y) ||
        layout.network.contains(x, y) || layout.volume.contains(x, y) || layout.agent.contains(x, y) ||
        layout.build.contains(x, y) || layout.hud.contains(x, y) || layout.notifications.contains(x, y) ||
        ChromeTaskbarButtonAt(layout, x, y) >= 0) return false;
    for (const auto& metric : layout.metrics)
        if (metric.contains(x, y)) return false;
    for (unsigned i = 0; i < layout.trayAppCount; ++i)
        if (layout.trayApps[i].contains(x, y)) return false;
    return true;
}

// A secondary press on empty taskbar space opens the taskbar's own menu
// (ChromeTaskbarMenuRows), the same menu the stats chips open.
inline bool ChromeTaskbarOpensBlankMenu(const ChromeTaskbarLayout& layout, int x, int y,
                                        bool pressed, int button, bool popupModal)
{
    return pressed && button == 1 && !popupModal && ChromeTaskbarBackgroundContains(layout, x, y);
}

inline constexpr ChromeTrayMenuRow ChromeTaskManagerMenuRow{1, "Task Manager", true, false, false};
// The taskbar's own menu, top to bottom. Row ids are unique; append later
// entries here (the menu sizes itself from the count).
enum class ChromeTaskbarMenuAction : int32_t { TaskManager = 1 };
inline constexpr ChromeTrayMenuRow ChromeTaskbarMenuRows[] = {ChromeTaskManagerMenuRow};
inline constexpr uint32_t ChromeTaskbarMenuRowCount = sizeof(ChromeTaskbarMenuRows) / sizeof(ChromeTaskbarMenuRows[0]);

// ids: the taskbar entries in order (WM window indices, or -10 - launch
// slot); focused selects the page. agent: the agent indicator is shown.
// labels (optional, total entries): each entry's label; buttons are sized to
// them while every one fits, and share the space equally otherwise.
ChromeTaskbarLayout ChromeTaskbarLayoutFor(const ChromeStyle& s, uint32_t screenW, uint32_t screenH,
                                           const CalendarClock& clock, bool agent, uint32_t enabledMetrics,
                                           const int* ids, int total, int focused, const char* buildText = nullptr,
                                           bool compactHud = false, const char* const* labels = nullptr,
                                           uint32_t trayAppCount = 0, bool restartPending = false, bool notifications = false,
                                           bool pairingEnabled = false, ChromeMediaPanelLayout* media = nullptr);
DesktopRect ChromeRestartTaskbarTarget(const ChromeStyle& style, const ChromeTaskbarLayout& layout);

struct ChromeTaskbarButton {
    const uint32_t* icon;   // borrowed; null: missing glyph
    const char* hoverTitle; // window label; launch state is held by the WM
    bool active, minimized; // window entries
    bool launch, busy;      // launch feedback entries: progress ring, or "!"
    char initial = 0;
    LauncherColor color = LauncherColor::Slate;
    bool hasWindow = false;
};

// Power and clock limits for the Temperature flyout (owned values).
enum class ChromeBalanceMode : uint8_t { Unavailable, Off, OptedOut, Starting, Light, Heavy, Idle };
struct ChromePowerModel {
    uint32_t pl1Mw, pl2Mw;    // RAPL package sustained/burst limits (0 = not reported)
    uint32_t targetMw;        // balance package budget while it runs (0 = none)
    ChromeBalanceMode mode;   // Unavailable: no balance controller in this kernel
    uint8_t capRatio;         // applied CPU ratio cap (x100 MHz, 0 = released)
    uint16_t gpuMhz;          // render clock a recent job saw (0 = idle)
    uint16_t gpuTopMhz;       // the controller's current render ceiling (0 = unknown)
    uint16_t cpuMaxMhz;       // max non-turbo clock (PLATFORM_INFO ratio x100, 0 = unknown)
};
// Rows the flyout adds for `power`; fixed for a boot, so the height is stable.
inline unsigned ChromePowerRows(const ChromePowerModel& p)
{
    // Without a balance controller (desktop), only a CPU limit row with the
    // max non-turbo clock follows the RAPL limits.
    return (p.pl1Mw ? 1u : 0u) +
           (p.mode != ChromeBalanceMode::Unavailable ? 3u : (p.cpuMaxMhz ? 1u : 0u));
}

struct ChromeTelemetryModel {
    DesktopTelemetry stats;
    const DesktopIntervals<>* compositor; // COMP cadence (borrowed)
    const DesktopIntervals<>* app;        // APP cadence (borrowed)
    bool thermal;                         // a package temperature is available
    bool rapl;                            // package power is sampled
    uint32_t tjmax;
    ThermalSample latest;
    const ThermalSample* points;          // 1 s graph points (borrowed)
    uint32_t pointCount;
    ChromePowerModel power;               // Temperature flyout only
};

struct ChromeTaskbarModel {
    const ChromeTaskbarLayout* layout;
    const ChromeTaskbarButton* buttons; // layout->count entries
    bool launcherOpen;
    const uint32_t* appsIcon;
    bool networkConnected;
    uint32_t volumeControl;
    bool volumeAvailable;
    bool agentShown, agentStale;
    ChromeTelemetryModel telemetry;
    uint64_t uptimeMs;
    int32_t mouseX, mouseY;
    const ChromeTrayState* tray = nullptr;
    bool agentBusy = false;
    uint8_t robotUnread = 0;
    bool pairingCode = false;
    const ChromeMediaPanel* media = nullptr;
};

DesktopRect ChromeRobotPopupRect(const ChromeStyle&, DesktopRect anchor, int screenW, int taskbarY);
struct ChromeRobotChatLayout {
    DesktopRect edit, send, status, presence, queue, activity, thread, agents, agentsMore;
    DesktopRect pairedLabel, pairedFingerprint, pairedDisconnect, pairedForget;
    uint8_t pairedColumns;
    uint8_t queueRows, activeRows, readyRows, recentRows;
    DesktopRect leases[2], blockers[RobotBlockers];
};
ChromeRobotChatLayout ChromeRobotChat(const ChromeStyle&, DesktopRect, const RobotWorkerView&, const RobotComposer&,
                                     const BrookDebugPairingUiStatus& pairing={});
void ChromeRobotReadBatch(const ChromeStyle&, DesktopRect, const RobotWorkerView&, const RobotComposer&,
                          char (&shown)[RobotActionBytes], const BrookDebugPairingUiStatus& pairing={});
void ChromeBuildRobotPopup(DesktopRect, const NamedPresenceSnapshot&, const RobotWorkerView&,
                           const RobotComposer&, bool pinned, int mouseX, int mouseY,
                           const ChromeStyle&, ChromeDisplayList&, const BrookDebugPairingUiStatus& pairing={});
void ChromeBuildTaskbar(const ChromeTaskbarModel& model, const ChromeStyle& style, ChromeDisplayList& out);

// The speaker glyph shared by the tray icon and the popup's mute button.
void ChromeBuildVolumeGlyph(ChromeDisplayList& dl, const ChromeStyle& s, int x0, int y0, int size,
                            uint32_t control, bool available, uint32_t bg);

// ---------------------------------------------------------------------------
// Side dock (DESIGN.md "Side dock")
// ---------------------------------------------------------------------------

// Logical sizes at 100%. The sidebar is one column on the left or right edge
// (one dock at a time), from the top of the screen to the taskbar: the strip
// of entries across its top, the selected entry's window (the page) below it.
// Closed, a dock with entries shows only the edge tab. The inner edge is a
// resize grip (GripInside + GripOutside wide).
struct ChromeDockMetrics {
    static constexpr int Width = 420, MinWidth = 360, MaxWidth = 720, Strip = 48, Cell = 42, Pin = 38, TileButton = 32;
    // The grip straddles the inner edge unevenly: GripInside px over the
    // page (whose own edge, often a scrollbar, keeps the rest), GripOutside
    // px over the desktop.
    static constexpr int Icon = 24, Tab = 8, TabHeight = 120, GripInside = 6, GripOutside = 12;
    // Drag to dock: with the dock shut, the last DropEdge px of its screen
    // edge is the target, shown as a DropChipW x DropChipH chip on the edge.
    static constexpr int DropEdge = 28, DropChipW = 168, DropChipH = 44;
};
// Where the sidebar sits: the edge, and its width in logical pixels (0: the
// default Width). The width is clamped to [MinWidth, MaxWidth] and to half
// the screen.
struct ChromeDockPlacement {
    int width = 0;
    bool right = false;
};
static constexpr uint32_t ChromeDockEntryLimit = 32; // WM_MAX_WINDOWS

struct ChromeDockLayout {
    DesktopRect sidebar, strip, page, tab;
    DesktopRect pin, side, grip;               // side: move to the other edge; grip: the inner edge
    DesktopRect tile, title, back, close;      // tile: the selected entry's cell
    DesktopRect cells[ChromeDockEntryLimit];   // one per laid-out entry; cells[selected] == tile
    int count;    // entries laid out; any beyond the strip's room are not shown
    int selected; // -1: none
    bool open;    // strip shown (open or pinned); else the tab, when there are entries
    bool right;   // the sidebar is on the right edge
    bool drop;    // a dragged window is over the drop target (closed: tab is the chip)
};

enum class ChromeDockTarget : uint8_t { None, Entry, Tile, Return, Close, Pin, Strip, Tab, Side, Grip };
struct ChromeDockHit {
    ChromeDockTarget target;
    int index; // Entry, Tile: the entry
};

// The sidebar rectangle: the placement's width (scaled), clamped to
// [MinWidth, MaxWidth] and at most half the screen, on its edge.
DesktopRect ChromeDockSidebar(const DesktopMetrics& m, uint32_t screenW, uint32_t desktopH,
                              const ChromeDockPlacement& place = {});
// The logical width for a sidebar dragged to px physical pixels (clamped).
int ChromeDockWidthFor(const DesktopMetrics& m, uint32_t screenW, int px);
ChromeDockLayout ChromeDockLayoutFor(const DesktopMetrics& m, uint32_t screenW, uint32_t desktopH,
                                     int entries, int selected, bool open, const ChromeDockPlacement& place = {});
ChromeDockHit ChromeDockHitTest(const ChromeDockLayout& layout, int32_t x, int32_t y);

struct ChromeDockModel {
    const ChromeDockLayout* layout;
    const uint32_t* const* icons; // layout->count entries (borrowed; null: missing glyph)
    const char* title;            // the selected entry's window title
    bool pinned;
    bool resizing; // the grip is being dragged
    int32_t mouseX, mouseY;
};
void ChromeBuildDock(const ChromeDockModel& model, const ChromeStyle& style, ChromeDisplayList& out);

// ---------------------------------------------------------------------------
// Volume popup and tray tooltip
// ---------------------------------------------------------------------------

struct ChromeVolumePopupModel {
    TaskbarVolumePopupLayout layout;
    uint32_t control;
    bool available, dragging;
    int32_t mouseX, mouseY;
    bool pinned = false;
};
void ChromeBuildVolumePopup(const ChromeVolumePopupModel& model, const ChromeStyle& style, ChromeDisplayList& out);

struct ChromeTooltipModel {
    DesktopRect box;
    const char* text;
    const char* detail = nullptr;
};
// The tooltip's padded box for its text (12 px labels).
inline int ChromeTooltipPadding(const ChromeStyle& s) { return static_cast<int>(s.M(8)); }
inline int ChromeTooltipWidth(const ChromeStyle& s, const char* text, const char* detail) {
    const int a = s.TextWidth(text, ChromeFont::Label), b = detail ? s.TextWidth(detail, ChromeFont::Label) : 0;
    return (a > b ? a : b) + 2 * ChromeTooltipPadding(s);
}
inline int ChromeTooltipHeight(const ChromeStyle& s, bool detail) {
    return s.Line(ChromeFont::Label) * (detail ? 2 : 1) + static_cast<int>(s.M(10));
}
// Width of the volume popup's "100%" readout.
inline int ChromeVolumeValueWidth(const ChromeStyle& s) { return s.TextWidth("100%", ChromeFont::Label); }
void ChromeBuildTooltip(const ChromeTooltipModel& model, const ChromeStyle& style, ChromeDisplayList& out);

// The launcher is chrome_launcher.h.

// ---------------------------------------------------------------------------
// Boot summary
// ---------------------------------------------------------------------------

struct ChromeBootSummaryModel {
    DesktopRect rect;
    const char* total;       // hero readout, e.g. "8.12 s"; null: unknown
    const char* totalNote;   // e.g. "from power-on"
    const char* meta[3];     // machine and composition lines, then the build label (monospace); null: skipped
    uint64_t phaseMs[4]{};   // firmware, menu, loader, kernel
    const char* phaseNames[4]{};  // null: no phase bar or legend
    const char* phaseValues[4]{};
};
// The toast's height for its content (it is 360 wide, DESIGN.md "Geometry").
int ChromeBootSummaryHeight(const ChromeStyle& style, bool total, bool phases, unsigned metaLines);
void ChromeBuildBootSummary(const ChromeBootSummaryModel& model, const ChromeStyle& style, ChromeDisplayList& out);

struct ChromeTrayFlyoutModel {
    DesktopRect rect;
    bool network, connected; // connected: the network has an address
    const char* readout;     // network: the address
    ChromeTelemetryModel telemetry;
    bool pinned = false;
    int32_t mouseX = -1, mouseY = -1;
    const char* gpuTemperature = nullptr;
    const char* gpuActivity = nullptr;
};
DesktopRect ChromeTrayFlyoutPinRect(const ChromeStyle&, DesktopRect);
// live: the network is connected, or a package temperature is available.
// powerRows: ChromePowerRows() of the Temperature flyout's power model.
int ChromeTrayFlyoutHeight(const ChromeStyle& style, bool network, bool live, unsigned powerRows = 0,
                         bool gpu = false);
void ChromeBuildTrayFlyout(const ChromeTrayFlyoutModel&, const ChromeStyle&, ChromeDisplayList&);

struct ChromeDiskPopupLayout {
    DesktopRect panel, pin, rows, previous, next;
    uint32_t pageRows;
    int rowHeight;
};

ChromeDiskPopupLayout ChromeDiskPopupLayoutFor(const ChromeStyle&, DesktopRect anchor, int screenW,
                                              int taskbarY, uint32_t total);
void ChromeBuildDiskPopup(const ChromeDiskPopupLayout&, const DesktopDiskPage&, uint64_t readRate,
                          uint64_t writeRate, bool pinned, int32_t mouseX, int32_t mouseY,
                          const ChromeStyle&, ChromeDisplayList&);

struct ChromeStatsPopupLayout {
    DesktopRect panel, pin, body, previous, next, scrollUp, scrollDown, modeToggle;
    uint32_t coreRows, taskRows, scrollCount, scrollIndex;
    int rowHeight, cpuHeight, contentOffset, scrollLimit;
    int scrollStops[24];
    bool expanded;
};
ChromeStatsPopupLayout ChromeStatsPopupLayoutFor(const ChromeStyle&, DesktopRect anchor, int screenW,
                                                 int taskbarY, DesktopStatsPanel, uint32_t cores,
                                                 bool keepPinReachable = false, int contentOffset = 0,
                                                 uint32_t taskRows = DetailedTopTasks, bool expanded = true);
void ChromeBuildStatsPopup(const ChromeStatsPopupLayout&, DesktopStatsPanel, const DesktopDetailedStats&,
                           uint32_t firstCoreRow, const DesktopIntervals<>*, uint64_t tick, bool pinned,
                           int32_t mouseX, int32_t mouseY, const ChromeStyle&, ChromeDisplayList&);

struct ChromeCalendarLayout {
    DesktopRect panel, pin, monthTitle, previous, next, grid, unavailable;
    int rowHeight;
};
ChromeCalendarLayout ChromeCalendarLayoutFor(const ChromeStyle&, DesktopRect anchor, int screenW,
                                             int taskbarY, bool valid, bool keepPinReachable = false);
void ChromeBuildCalendar(const ChromeCalendarLayout&, CalendarMonth shown, CalendarDate today, bool pinned,
                         int32_t mouseX, int32_t mouseY, const ChromeStyle&, ChromeDisplayList&);

struct ChromeBuildPopupLayout {
    DesktopRect panel, pin, body, previous, next;
    uint32_t columns, totalRows, pageRows;
    int rowHeight;
};
ChromeBuildPopupLayout ChromeBuildPopupLayoutFor(const ChromeStyle&, DesktopRect anchor, int screenW,
                                                 int taskbarY, const DesktopBuildInfo&, bool keepPinReachable = false,
                                                 const char* notes = nullptr);
void ChromeBuildBuildPopup(const ChromeBuildPopupLayout&, const DesktopBuildInfo&, uint32_t first,
                           bool pinned, int32_t mouseX, int32_t mouseY, const ChromeStyle&, ChromeDisplayList&,
                           const char* notes = nullptr);

struct ChromePerformanceHudModel {
    DesktopRect rect;
    ChromeTelemetryModel telemetry;
    uint64_t tick;
    bool pinned = false;
    int32_t mouseX = -1, mouseY = -1;
};
DesktopRect ChromePerformanceHudPinRect(const ChromeStyle&, DesktopRect);
int ChromePerformanceHudHeight(const ChromeStyle& style, bool thermal);
void ChromeBuildCompactHud(const ChromePerformanceHudModel&, const ChromeStyle&, ChromeDisplayList&);
void ChromeBuildPerformanceHud(const ChromePerformanceHudModel&, const ChromeStyle&, ChromeDisplayList&);

} // namespace brook
