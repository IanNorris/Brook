// Shell-surface layouts and display list builders: taskbar, launcher, tray
// flyouts, boot toast and performance HUD, in the Clearwater type scale and
// geometry (DESIGN.md "Token sheet"; compositor refactor stages 1.2 and 2).
// Everything here is drawn once into a cached surface when its content key
// changes; nothing runs per frame. Freestanding.
#include "chrome_shell.h"
#include "chrome_launcher.h"

namespace brook {

using SM = ChromeShellMetrics;
using CF = ChromeFont;

static void CopyText(char* dst, const char* src, uint32_t capacity)
{
    uint32_t i = 0;
    while (src && src[i] && i + 1 < capacity) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}

static int Px(const ChromeStyle& s, int base) { return static_cast<int>(s.M(static_cast<uint32_t>(base))); }

// Text whose right edge is at `right`.
static void TextRight(ChromeDisplayList& dl, const ChromeStyle& s, CF font, int right, int y, const char* text,
                      uint32_t color)
{
    dl.Text(font, right - s.TextWidth(text, font), y, text, color);
}

// The recessed fill behind search fields, graphs and status pills
// (DESIGN.md "Well": black 22% on dark chrome, white 50% on light).
static uint32_t WellColor(const ChromeStyle& s, uint32_t surface)
{
    return s.MaterialColor(s.P().chromeDark ? ChromeBlendColor(0x000000, surface, 56)
                                            : ChromeBlendColor(0xffffff, surface, 128));
}
// A hairline on a material surface (the prototype's outer rim colour).
static uint32_t HairlineColor(const ChromeStyle& s, uint32_t surface)
{
    return s.MaterialColor(ChromeBlendColor(s.P().text, surface, s.P().chromeDark ? 36 : 61));
}

static void IconAt(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int size, const uint32_t* pixels,
                   unsigned opacity = 255)
{
    if (pixels && opacity < 255) dl.Icon(x, y, size, pixels, opacity);
    else ChromeIcon(dl, s, x, y, size, pixels);
}

// ---------------------------------------------------------------------------
// Taskbar
// ---------------------------------------------------------------------------

// Compact HUD: 8 px padding, then for APP and COMP a caption label, a 16-bar
// graph and a three-digit value (6 px gaps, 12 px between the two), then "ms".
static constexpr int CompactHudBars = 16;
static int CompactHudWidth(const ChromeStyle& s)
{
    const int series = Px(s, 6) + CompactHudBars * Px(s, 3) + Px(s, 6) + s.TextWidth("000", CF::Label);
    return 2 * Px(s, 8) + s.TextWidth("APP", CF::Small) + s.TextWidth("COMP", CF::Small) + 2 * series + Px(s, 12) +
           Px(s, 4) + s.TextWidth("ms", CF::Small);
}

// The CPU and MEM bar: wide enough for "100%" inside it, at every scale.
static int ChromeLoadBarWidth(const ChromeStyle& s)
{
    return s.TextWidth("100%", CF::Small) + 2 * Px(s, ChromeTaskbarSpacing::Pad);
}

static void TwoDigits(char* out, unsigned value)
{
    out[0] = char('0' + value / 10);
    out[1] = char('0' + value % 10);
}

static void TaskbarClockText(ChromeTaskbarLayout& l, const CalendarClock& clock, bool weekday)
{
    if (!CalendarDateValid(clock.date) || clock.hour > 23 || clock.minute > 59) {
        CopyText(l.clockText, "--:--", sizeof(l.clockText));
        return;
    }
    char* time = l.clockText;
    if (weekday) {
        CopyText(time, CalendarWeekdays[CalendarWeekday(clock.date)], 4);
        time[3] = ' ';
        time += 4;
    }
    TwoDigits(time, clock.hour);
    time[2] = ':';
    TwoDigits(time + 3, clock.minute);
    time[5] = 0;
    TwoDigits(l.clockDate, clock.date.day);
    l.clockDate[2] = ' ';
    CopyText(l.clockDate + 3, CalendarMonths[clock.date.month.month - 1], 4);
}

static int ClockMaxAdvance(const ChromeStyle& s, const char* set, CF font)
{
    int width = 0;
    for (; *set; ++set) {
        const char glyph[] = {*set, 0};
        const int candidate = s.TextWidth(glyph, font);
        if (width < candidate) width = candidate;
    }
    return width;
}

ChromeTaskbarLayout ChromeTaskbarLayoutFor(const ChromeStyle& s, uint32_t screenW, uint32_t screenH,
                                           const CalendarClock& clock, bool agent, uint32_t enabledMetrics,
                                           const int* ids, int total, int focused, const char* buildText,
                                           bool compactHud, const char* const* labels, uint32_t trayAppCount, bool restartPending, bool notifications, bool pairingEnabled, ChromeMediaPanelLayout* media)
{
    ChromeTaskbarLayout l = {};
    l.nextIndex = -1;
    l.screenW = static_cast<int>(screenW); l.screenH = static_cast<int>(screenH);
    const int sw = static_cast<int>(screenW), sh = static_cast<int>(screenH);
    l.y = sh > static_cast<int>(s.M(DesktopMetrics::TaskbarBase)) ? sh - s.M(DesktopMetrics::TaskbarBase) : 0;
    const int height = sh - l.y;
    // Targets span the whole taskbar height (Fitts: the screen's bottom edge
    // and the bottom-left corner hit them); pills are drawn inset.
    const int bh = height < static_cast<int>(s.M(SM::TaskbarButtonHeight)) ? height : s.M(SM::TaskbarButtonHeight);
    const int by = l.y + (height - bh) / 2;
    l.textY = by + (bh - s.Line(CF::Label)) / 2;
    // A 1 px, 20 px high separator with 4 px either side.
    const int sepGap = Px(s, 4), sepH = Px(s, 20) < bh ? Px(s, 20) : bh;
    int x = s.M(SM::TaskbarPadding);
    const int launcherW = s.M(SM::TaskbarLauncherWidth);
    const int restartW = s.TextWidth("Restart pending", CF::Label) + Px(s, 16);
    const int appsW = launcherW + (restartPending && sw >= launcherW + restartW + Px(s, 80) ? restartW : 0);
    l.apps = {x, by, appsW, bh}; x += appsW + s.M(SM::TaskbarPadding);
    l.separators[0] = {x + sepGap, by + (bh - sepH) / 2, 1, sepH};
    x += 2 * sepGap + 1;
    int right = sw - Px(s, 4);
    // Reserve measured widgets from right to left. Keep one useful window
    // button on small displays; diagnostics yield before the clock does.
    auto reserve = [&](DesktopRect& r, int width, int gap = 0) {
        if (right - width - gap < x + Px(s, 80)) return false;
        right -= width;
        r = {right, by, width, bh};
        right -= gap;
        return true;
    };
    using SP = ChromeTaskbarSpacing;
    const int gap = Px(s, SP::Gap), pad = Px(s, SP::Pad), trayTarget = Px(s, 44);
    // Reserve the same width across all displayed dates and times.
    int dayWidth = 0, monthWidth = 0;
    for (const auto& day : CalendarWeekdays) {
        const int width = s.TextWidth(day, CF::Label);
        if (dayWidth < width) dayWidth = width;
    }
    for (const auto& month : CalendarMonths) {
        const char abbreviation[] = {month[0], month[1], month[2], 0};
        const int width = s.TextWidth(abbreviation, CF::Small);
        if (monthWidth < width) monthWidth = width;
    }
    const int time = 4 * ClockMaxAdvance(s, "0123456789-", CF::Label) + s.TextWidth(":", CF::Label);
    const int date = 2 * ClockMaxAdvance(s, "0123456789", CF::Small) + s.TextWidth(" ", CF::Small) + monthWidth;
    const auto clockWidth = [&](int firstLine) {
        const int content = firstLine > date ? firstLine : date;
        return 2 * pad + content > trayTarget ? 2 * pad + content : trayTarget;
    };
    const bool weekday = reserve(l.clock, clockWidth(time + dayWidth + s.TextWidth(" ", CF::Label)));
    if (!weekday) reserve(l.clock, clockWidth(time));
    TaskbarClockText(l, clock, weekday);
    // Tray, as the prototype orders it: network, volume, temperature.
    if (enabledMetrics & (1u << 6)) {
        const int width = 2 * pad + Px(s, 16) + Px(s, 4) + s.TextWidth("100" BROOK_CHROME_DEGREE, CF::Label);
        reserve(l.metrics[6], width > trayTarget ? width : trayTarget);
    }
    if (notifications) reserve(l.notifications, Px(s, 36));
    reserve(l.volume, trayTarget);
    reserve(l.network, trayTarget);
    if (enabledMetrics & (1u << 2)) reserve(l.metrics[2], trayTarget);
    if (pairingEnabled) reserve(l.pairing, Px(s, 28));
    // Leftmost fixed icon, so its appearance never moves the tray targets.
    if (agent) reserve(l.agent, Px(s, 16) + Px(s, 12));
    while (l.trayAppCount < trayAppCount && l.trayAppCount < TrayItemLimit &&
           reserve(l.trayApps[l.trayAppCount], Px(s, 36)))
        ++l.trayAppCount;
    {
        DesktopRect separator{};
        if (reserve(separator, 2 * sepGap + 1))
            l.separators[1] = {separator.x + sepGap, by + (bh - sepH) / 2, 1, sepH};
    }
    if (buildText && *buildText) {
        // The build or payload name (e.g. "dell-int51-20261119"), in the
        // small monospace face; on a tight tray without its trailing
        // "-YYYYMMDD" date, then without a "+dirty" suffix. The tooltip has
        // the full detail.
        unsigned length = 0;
        while (buildText[length] && length + 1 < sizeof(l.buildText)) ++length;
        auto reserveBuild = [&](const char* value, unsigned count) {
            if (!count) return false;
            char text[sizeof(l.buildText)];
            for (unsigned i = 0; i < count; ++i) text[i] = value[i];
            text[count] = 0;
            const int width = s.TextWidth(text, CF::Mono) + 2 * pad;
            if (width > Px(s, 188) || !reserve(l.build, width, gap)) return false;
            CopyText(l.buildText, text, sizeof(l.buildText));
            return true;
        };
        unsigned dated = length, plus = 0;
        if (length > 9 && buildText[length - 9] == '-') {
            bool digits = true;
            for (unsigned i = length - 8; i < length; ++i) digits &= buildText[i] >= '0' && buildText[i] <= '9';
            if (digits) dated = length - 9;
        }
        for (unsigned i = 0; i < length && !plus; ++i) if (buildText[i] == '+') plus = i;
        if (!reserveBuild(buildText, length) && !(dated != length && reserveBuild(buildText, dated)) &&
            !reserveBuild(buildText, plus))
            reserveBuild("Build", 5);
    }
    if (compactHud) reserve(l.hud, CompactHudWidth(s));
    // Diagnostics, right to left: APP and COMP (label and graph over updates/s),
    // then CPU over MEM in one chip. Disk and network rates live in flyouts.
    const int row = s.Line(CF::Small) + Px(s, SP::RowGap), pairTop = by + (bh - 2 * row) / 2;
    const int cadence = [&] {
        const int top = s.TextWidth("COMP", CF::Small) + pad + SP::GraphBars * Px(s, 3);
        const int bottom = s.TextWidth("999 /s", CF::Small);
        return top > bottom ? top : bottom;
    }();
    const int load = s.TextWidth("MEM", CF::Small) + pad + ChromeLoadBarWidth(s);
    auto metric = [&](int index, int width) {
        const int before = right;
        right -= gap;
        if (!reserve(l.metrics[index], width)) { right = before; return false; }
        l.metrics[index].y = l.y + Px(s, 2);
        l.metrics[index].h = height - 2 * Px(s, 2);
        return true;
    };
    if (enabledMetrics & (1u << 5)) metric(5, cadence);
    if (enabledMetrics & (1u << 4)) metric(4, cadence);
    const bool cpu = enabledMetrics & 1u, mem = enabledMetrics & 2u;
    if ((cpu || mem) && metric(cpu ? 0 : 1, load) && cpu && mem) {
        // Stacked: CPU's row over MEM's, one chip wide.
        DesktopRect& top = l.metrics[0];
        l.metrics[1] = {top.x, pairTop + row, top.w, row};
        top = {top.x, pairTop, top.w, row};
    }
    if (media) {
        const int button = Px(s, 30), details = Px(s, 134);
        if (reserve(media->bounds, 3 * button + details, gap) ||
            reserve(media->bounds, 3 * button, gap)) {
            auto r = media->bounds;
            if (r.w > 3 * button) {
                const int artWidth = Px(s, 32);
                media->artwork = {r.x, r.y, artWidth, r.h};
                media->title = {r.x + artWidth, r.y, details - artWidth, r.h};
                r.x += details;
            }
            media->previous = {r.x, r.y, button, r.h};
            media->toggle = {r.x + button, r.y, button, r.h};
            media->next = {r.x + 2 * button, r.y, button, r.h};
        }
    }
    if (total > static_cast<int>(ChromeTaskbarButtonLimit)) total = ChromeTaskbarButtonLimit;
    int available = right - x;
    if (!total || available <= 0) return l;
    // Sized to their labels while every entry fits (48 to 188 wide).
    if (labels) {
        int natural[ChromeTaskbarButtonLimit], sum = 0;
        for (int i = 0; i < total; ++i) {
            const int label = labels[i] && labels[i][0] ? s.TextWidth(labels[i], CF::Label) : 0;
            int width = 2 * Px(s, SM::TaskbarButtonPad) + Px(s, SM::TaskbarIcon) + (label ? Px(s, SM::TaskbarLabelGap) + label : 0);
            if (width < Px(s, SM::TaskbarButtonWidth)) width = Px(s, SM::TaskbarButtonWidth);
            if (width > Px(s, SM::TaskbarMaxButtonWidth)) width = Px(s, SM::TaskbarMaxButtonWidth);
            natural[i] = width; sum += width;
        }
        if (sum <= available) {
            l.count = total;
            for (int i = 0; i < total; ++i) {
                l.indices[i] = ids[i];
                l.buttons[i] = {x, by, natural[i], bh};
                x += natural[i];
            }
            return l;
        }
    }
    int capacity = (available + s.M(SM::TaskbarPadding)) / (s.M(SM::TaskbarButtonWidth) + s.M(SM::TaskbarPadding));
    bool overflow = capacity < total;
    if (overflow)
    {
        // The arrow focuses the first window on the next page. The focused
        // window selects the page, so every hidden/minimized window remains
        // reachable through the existing focus/restore input path.
        int arrowW = available < static_cast<int>(s.M(32)) ? available : static_cast<int>(s.M(32));
        l.next = {right - arrowW, by, arrowW, bh};
        available -= arrowW + s.M(SM::TaskbarPadding);
        capacity = (available + s.M(SM::TaskbarPadding)) / (s.M(SM::TaskbarButtonWidth) + s.M(SM::TaskbarPadding));
        if (capacity < 1 && available > 0) capacity = 1;
        if (capacity < 1) { l.nextIndex = ids[(focused + 1) % total]; return l; }
    }
    if (capacity > total) capacity = total;
    const int first = (focused / capacity) * capacity;
    l.count = total - first < capacity ? total - first : capacity;
    int width = (available - (capacity - 1) * s.M(SM::TaskbarPadding)) / capacity;
    if (width > static_cast<int>(s.M(SM::TaskbarMaxButtonWidth))) width = s.M(SM::TaskbarMaxButtonWidth);
    for (int i = 0; i < l.count; ++i)
    {
        l.indices[i] = ids[first + i];
        l.buttons[i] = {x, by, width, bh};
        x += width + s.M(SM::TaskbarPadding);
    }
    if (overflow) l.nextIndex = ids[(first + capacity) % total];
    return l;
}

// The network line icon in the tray colour; disconnected dims the arrows and
// adds a cross (one mask, ChromeGlyph::NetworkOff).
static void NetworkIndicator(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& r, bool connected)
{
    if (r.w <= 0) return;
    const int size = Px(s, 16);
    dl.Glyph(connected ? ChromeGlyph::Network : ChromeGlyph::NetworkOff, r.x + (r.w - size) / 2,
             r.y + (r.h - size) / 2, s.P().secondaryText);
}

// A small robot head: antenna, outlined face, two eyes. Connected draws it in
// the clock colour with green eyes; stale dims it, closes the eyes and adds
// an amber "!" badge at the lower right.
static void AgentIndicator(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& r, bool shown, bool stale, bool busy)
{
    if (r.w <= 0 || !shown) return;
    const uint32_t fg = s.P().secondaryText;
    const uint32_t ink = stale ? ChromeBlendColor(fg, s.P().taskbar, 120) : fg;
    // Drawn on a 16-unit grid scaled to the 16-pixel metric (any UI scale).
    const int size = static_cast<int>(s.M(16));
    const int x0 = r.x + (r.w - size) / 2, y0 = r.y + (r.h - size) / 2;
    auto px = [&](int v) { return v * size / 16; };
    auto box = [&](int x, int y, int w, int h, uint32_t c) {
        dl.Fill(x0 + px(x), y0 + px(y), px(x + w) - px(x), px(y + h) - px(y), c);
    };
    box(6, 0, 4, 2, ink);           // antenna knob
    box(7, 2, 2, 2, ink);           // antenna stem
    box(1, 4, 14, 2, ink);          // face outline
    box(1, 14, 14, 2, ink);
    box(1, 6, 2, 8, ink);
    box(13, 6, 2, 8, ink);
    if (!stale) {
        const uint32_t eye = busy ? BROOK_AGENT_ICON_EYE : s.P().mutedText;
        box(4, 8, 3, 3, eye);
        box(9, 8, 3, 3, eye);
        return;
    }
    box(4, 9, 3, 1, ink);           // closed eyes
    box(9, 9, 3, 1, ink);
    const uint32_t badge = BROOK_AGENT_ICON_BADGE, mark = BROOK_AGENT_ICON_MARK;
    box(10, 9, 6, 7, badge);
    box(12, 10, 2, 3, mark);
    box(12, 14, 2, 1, mark);
}


// The speaker line icon for the level, centred in a size x size cell: two
// waves when loud, one when quiet, a cross when muted. No device draws the
// muted icon dimmed toward bg.
void ChromeBuildVolumeGlyph(ChromeDisplayList& dl, const ChromeStyle& s, int x0, int y0, int size,
                            uint32_t control, bool available, uint32_t bg)
{
    const uint32_t fg = s.P().secondaryText;
    const TaskbarVolumeGlyph level = TaskbarVolumeGlyphFor(control);
    const ChromeGlyph glyph = !available || level == TaskbarVolumeGlyph::Muted ? ChromeGlyph::VolumeMuted :
                              level == TaskbarVolumeGlyph::High ? ChromeGlyph::VolumeHigh : ChromeGlyph::VolumeLow;
    const int icon = Px(s, 16);
    dl.Glyph(glyph, x0 + (size - icon) / 2, y0 + (size - icon) / 2, available ? fg : ChromeBlendColor(fg, bg, 110));
}

// Colour band of a package temperature (ThermalColour's margins to TjMax).
static uint32_t ThermalInk(const ChromeStyle& s, int32_t tempC, uint32_t tjmax, uint32_t cool)
{
    const int32_t margin = int32_t(tjmax ? tjmax : 100) - tempC;
    return margin <= 10 ? s.P().hot : margin <= 25 ? s.P().warm : cool;
}
static const char* ThermalWord(int32_t tempC, uint32_t tjmax)
{
    const int32_t margin = int32_t(tjmax ? tjmax : 100) - tempC;
    return margin <= 10 ? "Hot" : margin <= 25 ? "Warm" : "Cool";
}
// "57<degree>" or "57 <degree>C".
static void ThermalText(char* out, int32_t tempC, bool unit)
{
    DesktopNumber(out, static_cast<unsigned>(tempC < 0 ? 0 : tempC));
    while (*out) ++out;
    CopyText(out, unit ? " " BROOK_CHROME_DEGREE "C" : BROOK_CHROME_DEGREE, 8);
}
// "6.2 W".
static void PowerText(char* out, uint32_t milliwatts)
{
    DesktopNumber(out, milliwatts / 1000); while (*out) ++out;
    *out++ = '.'; *out++ = static_cast<char>('0' + (milliwatts / 100) % 10);
    CopyText(out, " W", 4);
}

// Solid p80, a lighter cap to the maximum, and a top marker when
// the scale clips that maximum. Empty time slices stay blank.
static void CadenceBars(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& r,
                        const DesktopIntervals<>& history, uint64_t tick, unsigned fullMs, uint32_t ink, int pitchPx = 3)
{
    const int pitch = Px(s, pitchPx);
    if (r.w < pitch || r.h <= 0) return;
    const unsigned capacity = static_cast<unsigned>(r.w / pitch);
    const unsigned columns = capacity < DesktopFrameBins::SlotCount ? capacity : DesktopFrameBins::SlotCount;
    const auto height = [&](uint32_t interval) {
        const unsigned ms = interval < fullMs ? interval : fullMs;
        return 1 + int(uint64_t(r.h - 1) * ms / fullMs);
    };
    for (unsigned i = 0; i < columns; ++i) {
        const auto sample = history.bins.Column(tick, i, columns);
        if (!sample.count) continue;
        const int peak = height(sample.max);
        int stem = height(sample.p80);
        if (sample.max > sample.p80 && stem == peak && peak > 1) --stem;
        const int x = r.x + int(i * r.w / columns);
        const int next = r.x + int((i + 1) * r.w / columns);
        const int available = next - x - Px(s, 1);
        const int width = available > 0 ? available : 1;
        const int bottom = r.y + r.h;
        const auto solid = sample.p80 >= 17 ? s.P().hot : ink;
        dl.Fill(x, bottom - stem, width, stem, 0xff000000u | solid);
        if (peak > stem) {
            const auto cap = sample.max >= 17 ? s.P().hot : ink;
            dl.Fill(x, bottom - peak, width, peak - stem,
                    0xff000000u | ChromeBlendColor(0xffffffu, cap, 108));
        }
        if (sample.max > fullMs) dl.Fill(x, r.y, width, Px(s, 1), 0xff000000u | s.P().text);
    }
}
// The newest sample's interval in ms, or false when none is recent.
static bool CadenceLatest(const DesktopIntervals<>& history, uint64_t tick, char* out)
{
    if (!history.count) return false;
    const auto& v = history.samples[(history.next + 127) % 128];
    if (tick < v.tick || tick - v.tick > 10000) return false;
    DesktopNumber(out, v.ms > 999 ? 999 : v.ms);
    return true;
}

// Taskbar diagnostics (Settings > Taskbar), condensed (Ian, 19 November):
// CPU over MEM as label and a bar with the percentage inside it, and the
// cadence histories as label and graph over updates per second (19 Dec: the rate, not
// p95; the percentiles stay in the popup and HUD).
static void DesktopMetric(ChromeDisplayList& dl, const ChromeStyle& s, const ChromeTelemetryModel& t,
                          const DesktopRect& r, unsigned kind, uint64_t now)
{
    if (r.w <= 0) return;
    using SP = ChromeTaskbarSpacing;
    const auto& p = s.P(); const int line = s.Line(CF::Small);
    const int row = line + Px(s, SP::RowGap);
    const int top = r.y + (r.h - 2 * row) / 2 + Px(s, SP::RowGap) / 2, bottom = top + row;
    auto text = [&](int x, int y, const char* v, uint32_t color) { dl.Text(CF::Small, x, y, v, color, r.x + r.w - x); };
    if (kind < 2) {
        unsigned percent = kind ? t.stats.memoryPercent : t.stats.cpuPercent; if (percent > 100) percent = 100;
        const uint32_t color = percent >= 90 ? p.hot : percent >= 70 ? p.warm : p.ok;
        const int y = r.y + (r.h - line) / 2;
        dl.Text(CF::Small, r.x, y, kind ? "MEM" : "CPU", p.mutedText);
        // The bar, its fill and the value inside it: an ink that contrasts
        // with the fill over the fill, the tray ink over the well, each clipped to its part so the digits
        // read over both in every theme.
        const int barW = ChromeLoadBarWidth(s), barH = line, barX = r.x + r.w - barW, barY = y;
        dl.MaterialRect({barX, barY, barW, barH}, WellColor(s, p.taskbar), Px(s, 3));
        const int fill = barW * static_cast<int>(percent) / 100;
        if (fill > 0) dl.MaterialRect({barX, barY, fill < Px(s, 6) ? Px(s, 6) : fill, barH}, color | 0xff000000u, Px(s, 3));
        char value[12]; DesktopNumber(value, percent);
        unsigned n = 0; while (value[n]) ++n; value[n] = '%'; value[n + 1] = 0;
        const int vx = barX + (barW - s.TextWidth(value, CF::Small)) / 2;
        const DesktopRect filled{barX, barY, fill, barH}, empty{barX + fill, barY, barW - fill, barH};
        // Light theme levels are dark fills, dark theme levels light ones.
        const unsigned luma = (((color >> 16) & 255) * 3 + ((color >> 8) & 255) * 6 + (color & 255)) / 10;
        if (filled.w > 0) dl.Text(vx, barY, value, luma > 128 ? 0x0b1a2bu : 0xffffffu, 0, &filled, CF::Small);
        if (empty.w > 0) dl.Text(vx, barY, value, p.taskText, 0, &empty, CF::Small);
        return;
    }
    if (kind != 4 && kind != 5) return;
    const DesktopIntervals<>* source = kind == 4 ? t.compositor : t.app;
    if (!source) return;
    const auto& history = *source;
    const auto summary = history.bins.Read(now);
    text(r.x, top, kind == 4 ? "COMP" : "APP", p.mutedText);
    const int graphW = SP::GraphBars * Px(s, 3), graphX = r.x + r.w - graphW;
    CadenceBars(dl, s, {graphX, top + Px(s, 1), graphW, line - Px(s, 2)}, history, now, summary.Scale(), p.accent);
    if (!summary.count || (kind == 5 && (!history.last || now - history.last > 2000))) {
        text(r.x, bottom, "idle", p.mutedText); return;
    }
    char value[32]{};
    const uint32_t rate = history.bins.UpdatesPerSecond(now);
    DesktopNumber(value, rate > 999 ? 999 : rate);
    unsigned n = 0; while (value[n]) ++n; CopyText(value + n, " /s", sizeof(value) - n);
    text(r.x, bottom, value, p.secondaryText);
}

DesktopRect ChromeRestartTaskbarTarget(const ChromeStyle& s,const ChromeTaskbarLayout& l)
{
    const int launcherW=s.M(SM::TaskbarLauncherWidth);
    return {l.apps.x+launcherW,l.apps.y,l.apps.w-launcherW,l.apps.h};
}

static void PairingIndicator(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& r, bool code)
{
    if (!r.w) return;
    constexpr uint16_t link[] = {0x0000,0x1800,0x2400,0x4200,0x4100,0x2080,0x1240,0x0920,
                                0x0490,0x0248,0x0104,0x0082,0x0042,0x0024,0x0018,0x0000};
    const int size = Px(s, 16), x = r.x + (r.w - size) / 2, y = r.y + (r.h - size) / 2;
    const uint32_t ink = code ? s.P().accent : s.P().secondaryText;
    for (unsigned row = 0; row < 16; ++row) {
        for (unsigned col = 0; col < 16; ++col) {
            if (!(link[row] & (1u << col))) continue;
            const int x0 = x + int(col) * size / 16, y0 = y + int(row) * size / 16;
            dl.Fill(x0, y0, x + int(col+1) * size / 16 - x0,
                    y + int(row+1) * size / 16 - y0, ink | 0xff000000u);
        }
    }
}

void ChromeBuildTaskbar(const ChromeTaskbarModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const ChromeTaskbarLayout& l = *m.layout;
    const auto& p = s.P();
    const int screenW = l.screenW, screenH = l.screenH;
    const int32_t mouseX = m.mouseX, mouseY = m.mouseY;
    const int barHeight = screenH - l.y;
    if (s.glass && s.material && s.material->taskbarHeight >= static_cast<unsigned>(barHeight))
        dl.Rows(0, l.y, screenW, barHeight, s.material->taskbarRows);
    else dl.Fill(0, l.y, screenW, barHeight, s.MaterialColor(p.taskbar));
    if (!s.glass) dl.Fill(0, l.y, screenW, 1, 0xff000000u | p.launcherBorder);
    auto pill = [&](const DesktopRect& r) {
        const int ix = r.w > static_cast<int>(4 * s.M(SM::TaskbarPillInsetX)) ? s.M(SM::TaskbarPillInsetX) : 0;
        const int iy = r.h > static_cast<int>(4 * s.M(SM::TaskbarPillInsetY)) ? s.M(SM::TaskbarPillInsetY) : 0;
        return DesktopRect{r.x + ix, r.y + iy, r.w - 2 * ix, r.h - 2 * iy};
    };
    // The visual pill appears only for the focused window, an open launcher
    // or the pointer; idle targets are bare (DESIGN.md "Taskbar").
    auto target = [&](const DesktopRect& r, bool on) {
        const bool hovered = r.contains(mouseX, mouseY);
        if (on || hovered) dl.MaterialRect(pill(r), s.MaterialColor(on ? p.taskActive : p.taskHover), s.M(6));
        return hovered;
    };
    // State pill, 7 px above the screen edge: wide accent for the focused
    // window, short for running, outlined for minimised.
    auto indicator = [&](const DesktopRect& r, bool active, bool minimized) {
        const int width = Px(s, active ? 20 : 6), height = Px(s, 3);
        const DesktopRect mark{r.x + (r.w - width) / 2, r.y + r.h - Px(s, 7) - height, width, height};
        if (minimized) dl.MaterialOutline(mark, 0xff000000u | p.mutedText, Px(s, 1));
        else dl.MaterialRect(mark, 0xff000000u | (active ? p.accent : p.mutedText), Px(s, 1));
    };
    for (const DesktopRect& separator : l.separators)
        if (separator.w > 0) dl.Fill(separator.x, separator.y, separator.w, separator.h, HairlineColor(s, p.taskbar));
    const int icon = Px(s, SM::TaskbarIcon), mark = Px(s, 24);
    auto centeredIcon = [&](const DesktopRect& r, const uint32_t* pixels, int size) {
        if (r.w >= size && r.h >= size) ChromeIcon(dl, s, r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, size, pixels);
    };
    if (m.media && m.media->layout.bounds.w > 0) {
        const auto& media = m.media->layout;
        const auto& view = m.media->snapshot;
        if (media.artwork.w > 0) {
            if ((view.flags & MediaRaise) && (media.artwork.contains(mouseX, mouseY) || media.title.contains(mouseX, mouseY))) {
                target(media.artwork, false);
                target(media.title, false);
            }
            const auto a = media.artwork;
            if (a.w >= int(MediaArtSide) && a.h >= int(MediaArtSide)) {
                if (view.flags & MediaArtwork)
                    dl.Icon(a.x + (a.w - MediaArtSide) / 2, a.y + (a.h - MediaArtSide) / 2, MediaArtSide, view.art);
                else dl.Glyph(ChromeGlyph::Play, a.x + (a.w - Px(s, 16)) / 2,
                              a.y + (a.h - Px(s, 16)) / 2, p.mutedText);
            }
            const int titleWidth = media.title.w - Px(s, 4);
            const int textWidth = s.TextWidth(view.title, CF::Label);
            if (titleWidth > 0 && textWidth > titleWidth && media.title.contains(mouseX, mouseY)) {
                const int overflow = textWidth - titleWidth;
                const int cycle = overflow + Px(s, 24);
                const int phase = int((m.uptimeMs / 120) % unsigned(cycle)) - Px(s, 12);
                const int offset = phase < 0 ? 0 : phase > overflow ? overflow : phase;
                const DesktopRect clip{media.title.x, media.title.y, titleWidth, media.title.h};
                dl.Text(media.title.x - offset, l.textY, view.title, p.taskText, 0, &clip, CF::Label);
            } else ChromeElidedText(dl, s, CF::Label, media.title.x, l.textY, view.title, p.taskText, titleWidth);
        }
        auto transport = [&](DesktopRect r, MediaPanelAction action) {
            const bool enabled = MediaActionAllowed(view, action);
            if (enabled) target(r, false);
            const uint32_t ink = 0xff000000u | (enabled ? p.taskText : p.mutedText);
            const int unit = Px(s, 2), h = 6 * unit;
            const int x = r.x + (r.w - 6 * unit) / 2, y = r.y + (r.h - h) / 2;
            if (action == MediaPanelAction::Toggle && (view.flags & MediaPlaying)) {
                dl.Fill(x + unit, y, unit, h, ink);
                dl.Fill(x + 4 * unit, y, unit, h, ink);
                return;
            }
            const bool back = action == MediaPanelAction::Previous;
            const int triangle = x + (back ? 2 * unit : 0);
            for (int i = 0; i < 6; ++i) {
                const int span = (i < 3 ? i + 1 : 6 - i) * unit;
                dl.Fill(back ? triangle + 3 * unit - span : triangle, y + i * unit, span, unit, ink);
            }
            if (back) dl.Fill(x, y, unit, h, ink);
            else if (action == MediaPanelAction::Next) dl.Fill(x + 4 * unit, y, unit, h, ink);
        };
        transport(media.previous, MediaPanelAction::Previous);
        transport(media.toggle, MediaPanelAction::Toggle);
        transport(media.next, MediaPanelAction::Next);
    }
    auto apps=l.apps;
    const auto restart=ChromeRestartTaskbarTarget(s,l);
    if (restart.w>0) {
        apps.w-=restart.w;
        target(restart,true);
        ChromeElidedText(dl,s,CF::Label,restart.x+Px(s,8),l.textY,"Restart pending",
                         p.text,restart.w-Px(s,16));
    }
    target(apps, m.launcherOpen);
    centeredIcon(apps, m.appsIcon, mark);
    if (l.notifications.w) {
        const auto& n = l.notifications;
        target(n, false);
        // Three lines use the same glyph at every desktop scale.
        const int x = n.x + (n.w - Px(s, 14)) / 2;
        const int y = n.y + (n.h - Px(s, 12)) / 2;
        for (int i = 0; i < 3; ++i) {
            dl.Fill(x, y + Px(s, 4) * i, Px(s, 2), Px(s, 2), p.taskText);
            dl.Fill(x + Px(s, 4), y + Px(s, 4) * i, Px(s, 10), Px(s, 2), p.taskText);
        }
    }
    if (m.tray) for (uint32_t i = 0; i < l.trayAppCount; ++i) {
        const auto& item = m.tray->items[i];
        const auto& r = l.trayApps[i];
        target(r, item.attention);
        if (item.hasIcon) centeredIcon(r, item.icon, Px(s, 20));
        else {
            char initial[2] = {item.title[0] ? item.title[0] : '?', 0};
            const int x = r.x + (r.w - s.TextWidth(initial, CF::Strong)) / 2;
            dl.Text(CF::Strong, x, r.y + (r.h - s.Line(CF::Strong)) / 2, initial,
                    p.taskText, r.w);
        }
    }
    const int labelY = l.textY;
    for (int i = 0; i < l.count; ++i) {
        const DesktopRect& r = l.buttons[i];
        const ChromeTaskbarButton& b = m.buttons[i];
        const bool hovered = target(r, b.active);
        const auto appIcon = [&](int x, unsigned opacity) {
            const int y = r.y + (r.h - icon) / 2;
            if (!b.icon && b.initial) {
                const char initial[] = {b.initial, 0};
                ChromeLauncherInitial(dl, s, x, y, icon, b.color, initial);
            } else IconAt(dl, s, x, y, icon, b.icon, opacity);
        };
        if (b.launch) {
            if (r.w >= icon && r.h >= icon) appIcon(r.x + (r.w - icon) / 2, 255);
            const DesktopRect pr = pill(r);
            if (b.busy) {
                static const int dx[8] = {0, 3, 4, 3, 0, -3, -4, -3};
                static const int dy[8] = {-4, -3, 0, 3, 4, 3, 0, -3};
                unsigned step = (m.uptimeMs / 100) % 8;
                for (unsigned dot = 0; dot < 8; ++dot)
                    dl.Fill(pr.x + pr.w - 8 + dx[dot], pr.y + pr.h - 8 + dy[dot], 2, 2,
                            0xff000000u | (dot == step ? p.taskText : p.minimized));
            } else if (pr.w > Px(s, 10)) {
                dl.Text(CF::Label, pr.x + pr.w - Px(s, 10), labelY, "!", p.taskText, Px(s, 10));
            }
            continue;
        }
        if (b.hasWindow) indicator(r, b.active, b.minimized);
        const unsigned opacity = b.minimized ? 153 : 255;
        if (r.w >= Px(s, SM::TaskbarLabelMin) && r.h >= icon && b.hoverTitle && b.hoverTitle[0]) {
            const int ix = r.x + Px(s, SM::TaskbarButtonPad), tx = ix + icon + Px(s, SM::TaskbarLabelGap);
            appIcon(ix, opacity);
            ChromeElidedText(dl, s, CF::Label, tx, labelY, b.hoverTitle,
                             b.active || hovered ? p.text : b.minimized ? p.mutedText : p.secondaryText,
                             r.x + r.w - tx - Px(s, SM::TaskbarButtonPad));
        } else if (r.w >= icon && r.h >= icon)
            appIcon(r.x + (r.w - icon) / 2, opacity);
    }
    if (l.next.w > 0) {
        target(l.next, false);
        const int size = Px(s, 16);
        if (size <= l.next.w)
            dl.Glyph(ChromeGlyph::ChevronRight, l.next.x + (l.next.w - size) / 2, l.next.y + (l.next.h - size) / 2, p.taskText);
    }
    if (l.build.w > 0) {
        target(l.build, false);
        dl.Text(CF::Mono, l.build.x + Px(s, ChromeTaskbarSpacing::Pad), l.build.y + (l.build.h - s.Line(CF::Mono)) / 2,
                l.buildText, p.badgeText, l.build.w - Px(s, ChromeTaskbarSpacing::Pad));
    }
    if (l.clock.w > 0) {
        target(l.clock, false);
        // Time over date, right-aligned a pad from the target's edge.
        const int timeH = s.Line(CF::Label), dateH = s.Line(CF::Small);
        const int right = l.clock.x + l.clock.w - Px(s, ChromeTaskbarSpacing::Pad);
        const bool twoLines = l.clockDate[0] && l.clock.h >= timeH + dateH;
        const int top = l.clock.y + (l.clock.h - (twoLines ? timeH + dateH : timeH)) / 2;
        TextRight(dl, s, CF::Label, right, top, l.clockText, p.text);
        if (twoLines) TextRight(dl, s, CF::Small, right, top + timeH, l.clockDate, p.secondaryText);
    }
    target(l.network, false);
    target(l.volume, false);
    target(l.metrics[0], false);
    target(l.metrics[1], false);
    target(l.metrics[4], false);
    target(l.metrics[5], false);
    if (l.metrics[6].w > 0) {
        // Thermometer and package temperature, coloured only when warm or hot.
        const DesktopRect& r = l.metrics[6];
        target(r, false);
        const auto& t = m.telemetry;
        const bool live = t.thermal && t.latest.pkgC >= 0;
        char value[16] = "n/a";
        if (live) ThermalText(value, t.latest.pkgC, false);
        const uint32_t ink = live ? ThermalInk(s, t.latest.pkgC, t.tjmax, p.secondaryText) : p.mutedText;
        const int glyph = Px(s, 16), space = Px(s, 4), width = glyph + space + s.TextWidth(value, CF::Label);
        const int x = r.x + (r.w - width) / 2;
        dl.Glyph(ChromeGlyph::Temperature, x, r.y + (r.h - glyph) / 2, ink);
        dl.Text(CF::Label, x + glyph + space, labelY, value, ink, r.x + r.w - x - glyph - space);
    }
    const auto& disk = l.metrics[2];
    if (disk.w > 0) {
        target(disk, false);
        const int glyph = Px(s, 16);
        dl.Glyph(ChromeGlyph::Disk, disk.x + (disk.w - glyph) / 2, disk.y + (disk.h - glyph) / 2,
                 p.secondaryText);
    }
    NetworkIndicator(dl, s, l.network, m.networkConnected);
    if (l.volume.w > 0) {
        const int size = Px(s, 16);
        ChromeBuildVolumeGlyph(dl, s, l.volume.x + (l.volume.w - size) / 2,
                               l.volume.y + (l.volume.h - size) / 2, size,
                               m.volumeControl, m.volumeAvailable, p.taskbar);
    }
    AgentIndicator(dl, s, l.agent, m.agentShown, m.agentStale, m.agentBusy);
    if (m.agentShown && m.robotUnread && l.agent.w > 0) {
        char count[12];
        DesktopNumber(count, m.robotUnread);
        const char* text = m.robotUnread > 99 ? "99+" : count;
        const int h = s.Line(CF::Small), w = s.TextWidth(text, CF::Small) + Px(s, 4);
        const DesktopRect badge{l.agent.x + l.agent.w - w - Px(s, 1), l.agent.y + Px(s, 2), w, h};
        dl.MaterialRect(badge, 0xff000000u | p.accent, Px(s, 4));
        const uint32_t ink = p.chromeDark ? 0xff061121u : 0xffffffffu;
        dl.Text(CF::Small, badge.x + Px(s, 2), badge.y, text, ink);
    }
    PairingIndicator(dl, s, l.pairing, m.pairingCode);
    for (unsigned i = 0; i < 6; ++i) DesktopMetric(dl, s, m.telemetry, l.metrics[i], i, m.uptimeMs);
}

// ---------------------------------------------------------------------------
// Side dock
// ---------------------------------------------------------------------------

using DM = ChromeDockMetrics;

static int DockClampPixels(const DesktopMetrics& m, uint32_t screenW, int width)
{
    const int minimum = m.pixels(DM::MinWidth), half = static_cast<int>(screenW / 2);
    const int maximum = m.pixels(DM::MaxWidth) < half ? m.pixels(DM::MaxWidth) : half;
    if (width < minimum) width = minimum;
    if (width > maximum) width = maximum;
    return width;
}

DesktopRect ChromeDockSidebar(const DesktopMetrics& m, uint32_t screenW, uint32_t desktopH,
                              const ChromeDockPlacement& place)
{
    const int width = DockClampPixels(m, screenW, m.pixels(place.width > 0 ? place.width : DM::Width));
    return {place.right ? static_cast<int>(screenW) - width : 0, 0, width, static_cast<int>(desktopH)};
}

int ChromeDockWidthFor(const DesktopMetrics& m, uint32_t screenW, int px)
{
    const int width = DockClampPixels(m, screenW, px);
    const int percent = m.percent ? static_cast<int>(m.percent) : 100;
    return (width * 100 + percent / 2) / percent;
}

ChromeDockLayout ChromeDockLayoutFor(const DesktopMetrics& m, uint32_t screenW, uint32_t desktopH,
                                     int entries, int selected, bool open, const ChromeDockPlacement& place)
{
    ChromeDockLayout l{};
    l.selected = -1;
    l.right = place.right;
    l.sidebar = ChromeDockSidebar(m, screenW, desktopH, place);
    if (entries <= 0 || l.sidebar.w <= 0 || l.sidebar.h <= 0) return l;
    if (entries > static_cast<int>(ChromeDockEntryLimit)) entries = ChromeDockEntryLimit;
    const int stripH = m.pixels(DM::Strip) < l.sidebar.h ? m.pixels(DM::Strip) : l.sidebar.h;
    if (!open) {
        // The 8 px tab, vertically centred on the sidebar's screen edge.
        const int h = m.pixels(DM::TabHeight) < l.sidebar.h ? m.pixels(DM::TabHeight) : l.sidebar.h;
        const int w = m.pixels(DM::Tab);
        l.tab = {place.right ? l.sidebar.x + l.sidebar.w - w : l.sidebar.x, l.sidebar.y + (l.sidebar.h - h) / 2, w, h};
        l.count = entries;
        return l;
    }
    l.open = true;
    l.strip = {l.sidebar.x, l.sidebar.y, l.sidebar.w, stripH};
    l.page = {l.sidebar.x, l.sidebar.y + stripH, l.sidebar.w, l.sidebar.h - stripH};
    // The resize grip straddles the inner edge, the full height of the
    // sidebar, mostly outside it.
    const int gin = m.pixels(DM::GripInside), gout = m.pixels(DM::GripOutside);
    const int inner = place.right ? l.sidebar.x : l.sidebar.x + l.sidebar.w;
    l.grip = {place.right ? inner - gout : inner - gin, l.sidebar.y, gin + gout, l.sidebar.h};
    const int pinW = m.pixels(DM::Pin), cell = m.pixels(DM::Cell), button = m.pixels(DM::TileButton);
    l.pin = {l.strip.x + l.strip.w - pinW, l.strip.y, pinW, stripH};
    l.side = {l.pin.x - pinW, l.strip.y, pinW, stripH};
    if (selected < 0 || selected >= entries) selected = -1;
    // The selected tile keeps an icon cell and both buttons. Entries that
    // leave it less are not laid out (overflow is a later slice).
    const int room = l.strip.w - 2 * pinW, tileMin = selected >= 0 ? cell + 2 * button : 0;
    int fit = selected >= 0 ? 1 + (room - tileMin) / cell : room / cell;
    if (fit < 0) fit = 0;
    l.count = entries < fit ? entries : fit;
    if (selected >= l.count) selected = l.count - 1;
    l.selected = selected;
    const int tileW = room - (selected >= 0 ? (l.count - 1) * cell : 0);
    int x = l.strip.x;
    for (int i = 0; i < l.count; ++i) {
        const int w = i == selected ? tileW : cell;
        l.cells[i] = {x, l.strip.y, w, stripH};
        x += w;
    }
    if (selected >= 0) {
        l.tile = l.cells[selected];
        l.close = {l.tile.x + l.tile.w - button, l.tile.y, button, stripH};
        l.back = {l.close.x - button, l.tile.y, button, stripH};
        const int titleX = l.tile.x + cell;
        l.title = {titleX, l.tile.y, l.back.x - titleX, stripH};
    }
    return l;
}

ChromeDockHit ChromeDockHitTest(const ChromeDockLayout& l, int32_t x, int32_t y)
{
    if (!l.open) return {l.tab.contains(x, y) ? ChromeDockTarget::Tab : ChromeDockTarget::None, -1};
    if (l.grip.contains(x, y)) return {ChromeDockTarget::Grip, -1};
    if (!l.strip.contains(x, y)) return {ChromeDockTarget::None, -1};
    if (l.pin.contains(x, y)) return {ChromeDockTarget::Pin, -1};
    if (l.side.contains(x, y)) return {ChromeDockTarget::Side, -1};
    if (l.selected >= 0) {
        if (l.close.contains(x, y)) return {ChromeDockTarget::Close, l.selected};
        if (l.back.contains(x, y)) return {ChromeDockTarget::Return, l.selected};
        if (l.tile.contains(x, y)) return {ChromeDockTarget::Tile, l.selected};
    }
    for (int i = 0; i < l.count; ++i)
        if (l.cells[i].contains(x, y)) return {ChromeDockTarget::Entry, i};
    return {ChromeDockTarget::Strip, -1};
}

// "Return to desktop": a bar at the sidebar's edge and an arrow leaving it
// (mirrored for a right-edge sidebar).
static void DockReturnGlyph(ChromeDisplayList& dl, const ChromeStyle& s, int x0, int y0, int size, uint32_t ink,
                            bool mirror)
{
    auto px = [&](int v) { return v * size / 16; };
    auto box = [&](int x, int y, int w, int h) {
        if (mirror) x = 16 - x - w;
        dl.Fill(x0 + px(x), y0 + px(y), px(x + w) - px(x), px(y + h) - px(y), 0xff000000u | ink);
    };
    box(2, 3, 2, 10);  // the edge being left
    box(6, 7, 8, 2);   // shaft
    for (int k = 0; k < 4; ++k) { // head: two diagonals meeting at the tip
        box(9 + k, 3 + k, 2, 1);
        box(9 + k, 12 - k, 2, 1);
    }
    (void)s;
}

void ChromeBuildDock(const ChromeDockModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const ChromeDockLayout& l = *m.layout;
    const auto& p = s.P();
    if (!l.open && l.drop) {
        // Drag to dock, dock shut: a glass chip on the edge, the accent bar
        // on its screen side, the dock glyph and "Send to dock".
        const DesktopRect& t = l.tab;
        if (t.w <= 0 || t.h <= 0) return;
        dl.MaterialRect(t, s.MaterialColor(p.taskbar), Px(s, 8));
        const int bar = Px(s, 4);
        dl.Fill(l.right ? t.x + t.w - bar : t.x, t.y, bar, t.h, 0xff000000u | p.accent);
        const int glyph = Px(s, 16), gx = t.x + Px(s, 16), gy = t.y + (t.h - glyph) / 2;
        dl.Glyph(l.right ? ChromeGlyph::DockRight : ChromeGlyph::DockLeft, gx, gy, p.text);
        const int tx = gx + glyph + Px(s, 10);
        dl.Text(CF::Label, tx, t.y + (t.h - s.Line(CF::Label)) / 2, "Send to dock", p.text, t.x + t.w - tx - Px(s, 8));
        return;
    }
    if (!l.open) {
        // At rest: an opaque pill on the screen edge, no glass. The muted
        // rim separates it from light and dark wallpaper alike and the
        // accent grip marks it as a handle; hovered, it fills with the
        // accent and the grip takes the on-accent ink.
        const DesktopRect& t = l.tab;
        if (t.w <= 0 || t.h <= 0) return;
        const bool hot = t.contains(m.mouseX, m.mouseY);
        const int radius = Px(s, 3) < t.w / 2 ? Px(s, 3) : t.w / 2;
        // Rounded on the desktop side only: the pill runs past the screen
        // edge (primitives clip to the surface), so that side stays flush.
        const DesktopRect pill{l.right ? t.x : t.x - radius - 1, t.y, t.w + radius + 1, t.h};
        dl.MaterialRect(pill, 0xff000000u | (hot ? p.accent : p.taskbar), unsigned(radius));
        dl.MaterialOutline(pill, 0xff000000u | (hot ? p.accent : p.mutedText), unsigned(radius));
        const int inset = Px(s, 3);
        const int grip = t.w - 2 * inset >= Px(s, 2) ? Px(s, 2) : (t.w > 2 ? 2 : t.w);
        const int gripH = Px(s, 40) < t.h - 2 * inset ? Px(s, 40) : t.h / 2;
        dl.MaterialRect({t.x + (t.w - grip) / 2, t.y + (t.h - gripH) / 2, grip, gripH},
                        0xff000000u | (hot ? p.onAccent : p.accent), unsigned(grip / 2));
        return;
    }
    const DesktopRect& r = l.strip;
    if (r.w <= 0 || r.h <= 0) return;
    // The taskbar's material: the same glass gradient at the same height.
    if (s.glass && s.material && s.material->taskbarHeight >= static_cast<unsigned>(r.h))
        dl.Rows(r.x, r.y, r.w, r.h, s.material->taskbarRows);
    else dl.Fill(r.x, r.y, r.w, r.h, s.MaterialColor(p.taskbar));
    const uint32_t edge = s.glass ? HairlineColor(s, p.taskbar) : 0xff000000u | p.launcherBorder;
    dl.Fill(r.x, r.y + r.h - 1, r.w, 1, edge);
    // The inner edge: a hairline, the accent while the grip is hovered or dragged.
    const int innerX = l.right ? r.x : r.x + r.w - 1;
    const bool gripHot = m.resizing || l.grip.contains(m.mouseX, m.mouseY);
    if (gripHot || l.drop)
        dl.Fill(l.right ? r.x : r.x + r.w - Px(s, 2), r.y, Px(s, 2), r.h, 0xff000000u | p.accent);
    else dl.Fill(innerX, r.y, 1, r.h - 1, edge);
    if (l.drop) dl.Fill(r.x, r.y + r.h - Px(s, 2), r.w, Px(s, 2), 0xff000000u | p.accent);
    // The resize handle: a short pill on the inner edge, always shown.
    {
        const int pw = Px(s, 3), ph = Px(s, 20) < r.h ? Px(s, 20) : r.h;
        const int px = l.right ? r.x + Px(s, 3) : r.x + r.w - Px(s, 3) - pw;
        dl.MaterialRect({px, r.y + (r.h - ph) / 2, pw, ph}, 0xff000000u | (gripHot ? p.accent : p.mutedText), Px(s, 1));
    }
    auto pill = [&](const DesktopRect& c) {
        const int ix = c.w > 4 * Px(s, SM::TaskbarPillInsetX) ? Px(s, SM::TaskbarPillInsetX) : 0;
        const int iy = c.h > 4 * Px(s, SM::TaskbarPillInsetY) ? Px(s, SM::TaskbarPillInsetY) : 0;
        return DesktopRect{c.x + ix, c.y + iy, c.w - 2 * ix, c.h - 2 * iy};
    };
    auto hovered = [&](const DesktopRect& c) { return c.contains(m.mouseX, m.mouseY); };
    const int icon = Px(s, DM::Icon), cell = Px(s, DM::Cell), glyph = Px(s, 16);
    for (int i = 0; i < l.count; ++i) {
        const DesktopRect& c = l.cells[i];
        const uint32_t* pixels = m.icons ? m.icons[i] : nullptr;
        if (i == l.selected) continue;
        if (hovered(c)) dl.MaterialRect(pill(c), s.MaterialColor(p.taskHover), Px(s, 6));
        if (c.w >= icon && c.h >= icon)
            ChromeIcon(dl, s, c.x + (c.w - icon) / 2, c.y + (c.h - icon) / 2, icon, pixels);
        // Docked and running: a 4x3 dot under the icon.
        const int dotW = Px(s, 4), dotH = Px(s, 3);
        dl.MaterialRect({c.x + (c.w - dotW) / 2, c.y + c.h - Px(s, 7) - dotH, dotW, dotH},
                        0xff000000u | p.mutedText, Px(s, 1));
    }
    if (l.selected >= 0) {
        // The selected tile: the lighter fill is the only selection mark.
        const DesktopRect& t = l.tile;
        dl.MaterialRect(pill(t), s.MaterialColor(p.taskActive), Px(s, 6));
        const uint32_t* pixels = m.icons ? m.icons[l.selected] : nullptr;
        const int iconCell = cell < t.w ? cell : t.w;
        if (iconCell >= icon) ChromeIcon(dl, s, t.x + (iconCell - icon) / 2, t.y + (t.h - icon) / 2, icon, pixels);
        if (m.title && m.title[0] && l.title.w > Px(s, 8))
            ChromeElidedText(dl, s, CF::Label, l.title.x, t.y + (t.h - s.Line(CF::Label)) / 2, m.title, p.text,
                             l.title.w - Px(s, 4));
        const DesktopRect* buttons[2] = {&l.back, &l.close};
        for (const DesktopRect* b : buttons) {
            if (b->w <= 0) continue;
            const bool hover = hovered(*b);
            if (hover) {
                const int inset = Px(s, 8);
                dl.MaterialRect({b->x + Px(s, 2), b->y + inset, b->w - Px(s, 4), b->h - 2 * inset},
                                s.MaterialColor(p.taskHover), Px(s, 4));
            }
            const uint32_t ink = hover ? p.text : p.secondaryText;
            const int gx = b->x + (b->w - glyph) / 2, gy = b->y + (b->h - glyph) / 2;
            if (b == &l.close) dl.Glyph(ChromeGlyph::Close, gx, gy, ink);
            else DockReturnGlyph(dl, s, gx, gy, glyph, ink, l.right);
        }
    }
    // Pin: the lighter fill while pinned, a hover pill otherwise.
    if (m.pinned || hovered(l.pin))
        dl.MaterialRect(pill(l.pin), s.MaterialColor(m.pinned ? p.taskActive : p.taskHover), Px(s, 6));
    dl.Glyph(ChromeGlyph::Pin, l.pin.x + (l.pin.w - glyph) / 2, l.pin.y + (l.pin.h - glyph) / 2,
             m.pinned || hovered(l.pin) ? p.text : p.secondaryText);
    // Side: move the sidebar to the other screen edge.
    if (l.side.w > 0) {
        if (hovered(l.side)) dl.MaterialRect(pill(l.side), s.MaterialColor(p.taskHover), Px(s, 6));
        dl.Glyph(ChromeGlyph::Swap, l.side.x + (l.side.w - glyph) / 2, l.side.y + (l.side.h - glyph) / 2,
                 hovered(l.side) ? p.text : p.secondaryText);
    }
}

// ---------------------------------------------------------------------------
// Shell panels: shared pieces
// ---------------------------------------------------------------------------

static void PanelFrame(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& p)
{
    const auto& pal = s.P();
    dl.Fill(p.x, p.y, p.w, p.h, s.MaterialColor(pal.launcher));
    dl.Fill(p.x, p.y, p.w, 1, pal.launcherBorder);
    dl.Fill(p.x, p.y + p.h - 1, p.w, 1, pal.launcherBorder);
    dl.Fill(p.x, p.y, 1, p.h, pal.launcherBorder);
    dl.Fill(p.x + p.w - 1, p.y, 1, p.h, pal.launcherBorder);
}

static void PopupPin(ChromeDisplayList& dl, const ChromeStyle& s, DesktopRect rect,
                     bool pinned, int32_t mx, int32_t my)
{
    if (rect.w <= 0) return;
    const auto& p = s.P();
    const bool hover = rect.contains(mx, my);
    dl.MaterialRect(rect, pinned || hover ? s.MaterialColor(pinned ? p.taskActive : p.taskHover)
                                          : WellColor(s, p.launcher), Px(s, 6));
    const int glyph = Px(s, 16), left = rect.x + Px(s, 6);
    dl.Glyph(ChromeGlyph::Pin, left, rect.y + (rect.h - glyph) / 2, p.text);
    dl.Text(CF::Label, left + glyph + Px(s, 4), rect.y + (rect.h - s.Line(CF::Label)) / 2,
            pinned ? "Unpin" : "Pin", p.text, rect.w - glyph - Px(s, 16));
}

static int PanelHeaderHeight(const ChromeStyle& s)
{
    const int line = s.Line(CF::Lead), pill = Px(s, 20);
    return line > pill ? line : pill;
}
// Flyout header: 16 px icon, 15 px bold title and, at the right, a status
// pill (a 6 px dot and an 11 px word on the well).
static void PanelHeader(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w, ChromeGlyph icon,
                        const char* title, const char* status, uint32_t dot, bool robot = false)
{
    const auto& pal = s.P();
    const int h = PanelHeaderHeight(s), glyph = Px(s, 16);
    if (robot) AgentIndicator(dl, s, {x, y, glyph, h}, true, false, dot == pal.ok);
    else dl.Glyph(icon, x, y + (h - glyph) / 2, pal.text);
    const int pillH = Px(s, 20), dotSize = Px(s, 6), pad = Px(s, 8);
    const int titleX = x + glyph + Px(s, 8), titleRoom = w - glyph - Px(s, 8);
    const int pillW = status ? 2 * pad + dotSize + Px(s, 6) + s.TextWidth(status, CF::Small) : 0;
    const bool showStatus = status && titleRoom >= s.TextWidth(title, CF::Lead) + pillW + pad;
    ChromeElidedText(dl, s, CF::Lead, titleX, y + (h - s.Line(CF::Lead)) / 2, title, pal.text,
                     titleRoom - (showStatus ? pillW + pad : 0));
    if (!showStatus) return;
    const DesktopRect pill{x + w - pillW, y + (h - pillH) / 2, pillW, pillH};
    dl.MaterialRect(pill, WellColor(s, pal.launcher), pillH / 2);
    dl.MaterialRect({pill.x + pad, pill.y + (pillH - dotSize) / 2, dotSize, dotSize}, 0xff000000u | dot, dotSize / 2);
    dl.Text(CF::Small, pill.x + pad + dotSize + Px(s, 6), pill.y + (pillH - s.Line(CF::Small)) / 2, status,
            pal.secondaryText);
}
// A key on the left, its value right-aligned (12 px); returns the next row's y.
static int PanelRow(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w, const char* key, const char* value)
{
    dl.Text(CF::Label, x, y, key, s.P().mutedText, w);
    TextRight(dl, s, CF::Label, x + w, y, value, s.P().text);
    return y + s.Line(CF::Label) + Px(s, 5);
}
// The recessed graph box (6 px radius, 6 px padding); returns its plot area.
static DesktopRect GraphBox(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& box)
{
    dl.MaterialRect(box, WellColor(s, s.P().launcher), Px(s, 6));
    const int pad = Px(s, 6);
    return {box.x + pad, box.y + pad, box.w - 2 * pad, box.h - pad - Px(s, 4)};
}
// Package temperature, one bar per second, 40 degrees to TjMax.
static void ThermalBars(ChromeDisplayList& dl, const ChromeStyle& s, const DesktopRect& r, const ChromeTelemetryModel& t)
{
    const int pitch = Px(s, 3), bar = pitch > 1 ? pitch - Px(s, 1) : 1;
    if (r.w < pitch || r.h <= 0 || !t.points) return;
    const unsigned capacity = static_cast<unsigned>(r.w / pitch);
    const unsigned shown = t.pointCount < capacity ? t.pointCount : capacity;
    const int floorC = 40, ceilC = int(t.tjmax ? t.tjmax : 100);
    for (unsigned i = 0; i < shown; ++i) {
        const auto& v = t.points[t.pointCount - shown + i];
        if (v.pkgC < 0) continue;
        const int c = v.pkgC < floorC ? floorC : v.pkgC > ceilC ? ceilC : v.pkgC;
        const int height = 1 + (r.h - 1) * (c - floorC) / (ceilC > floorC ? ceilC - floorC : 1);
        dl.Fill(r.x + r.w - static_cast<int>(shown - i) * pitch, r.y + r.h - height, bar, height,
                0xff000000u | ThermalInk(s, v.pkgC, t.tjmax, s.P().warm));
    }
}

// ---------------------------------------------------------------------------
// Volume popup and tray tooltip
// ---------------------------------------------------------------------------

void ChromeBuildVolumePopup(const ChromeVolumePopupModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const TaskbarVolumePopupLayout& l = m.layout;
    const auto& pal = s.P();
    const DesktopRect& p = l.panel;
    if (p.w <= 2 || p.h <= 2) return;
    PanelFrame(dl, s, p);
    const bool muted = (m.control & BROOK_AUDIO_MUTED) != 0;
    const int glyph = Px(s, 16);
    ChromeBuildVolumeGlyph(dl, s, l.title.x, l.title.y + (l.title.h - glyph) / 2, glyph, m.control, m.available,
                           pal.launcher);
    ChromeMaterialString(dl, s, l.title.x + glyph + Px(s, 8), l.title.y + (l.title.h - s.Line(CF::Lead)) / 2,
                         "Volume", pal.text, l.title.w - glyph - Px(s, 8), CF::Lead);
    PopupPin(dl, s, l.pin, m.pinned, m.mouseX, m.mouseY);
    // Mute: a 36 px icon button, filled only under the pointer.
    const bool muteHover = l.mute.contains(m.mouseX, m.mouseY);
    if (muteHover) ChromeMaterialRect(dl, s, l.mute, pal.taskHover);
    ChromeBuildVolumeGlyph(dl, s, l.mute.x + (l.mute.w - glyph) / 2, l.mute.y + (l.mute.h - glyph) / 2, glyph,
                           m.control, m.available, muteHover ? pal.taskHover : pal.launcher);
    const uint32_t level = brook_audio_volume(m.control);
    const int barH = Px(s, 4), barY = l.track.y + (l.track.h - barH) / 2;
    const int knobX = TaskbarVolumeSliderX(l.track, level);
    const uint32_t fill = muted || !m.available ? ChromeBlendColor(pal.secondaryText, pal.launcher, 110) : pal.accent;
    dl.MaterialRect({l.track.x, barY, l.track.w, barH}, WellColor(s, pal.launcher), barH / 2);
    if (knobX > l.track.x)
        dl.MaterialRect({l.track.x, barY, knobX - l.track.x + 1, barH}, 0xff000000u | fill, barH / 2);
    // Thumb: a 20 px disc with a 2 px ring in the fill colour.
    const int knob = l.thumbSize, ring = Px(s, 2);
    const DesktopRect disc{knobX - knob / 2, l.track.y + (l.track.h - knob) / 2, knob, knob};
    dl.MaterialRect(disc, 0xff000000u | fill, knob / 2);
    if (!m.dragging)
        dl.MaterialRect({disc.x + ring, disc.y + ring, knob - 2 * ring, knob - 2 * ring}, 0xffffffffu,
                        (knob - 2 * ring) / 2);
    char value[8]{};
    char* out = value;
    DesktopNumber(out, level);
    while (*out) ++out;
    *out++ = '%'; *out = 0;
    const int textY = l.value.y + (l.value.h - s.Line(CF::Label)) / 2;
    ChromeMaterialString(dl, s, l.value.x + l.value.w - s.TextWidth(value, CF::Label), textY,
                         value, muted ? pal.mutedText : pal.secondaryText, l.value.w, CF::Label);
}

void ChromeBuildTooltip(const ChromeTooltipModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const DesktopRect& p = m.box;
    if (p.w <= 0 || p.h <= 0 || !m.text) return;
    PanelFrame(dl, s, p);
    const int pad = ChromeTooltipPadding(s);
    const int line = s.Line(CF::Label);
    const int y = p.y + (p.h - line * (m.detail ? 2 : 1)) / 2;
    const int width = p.w - 2 * pad;
    if (width <= 0) return;
    ChromeMaterialString(dl, s, p.x + pad, y, m.text, s.P().text, width, CF::Label);
    if (m.detail)
        ChromeMaterialString(dl, s, p.x + pad, y + line, m.detail, s.P().secondaryText, width, CF::Label);
}

void ChromeBuildAppTrayMenu(const ChromeTrayState& state, DesktopRect rect, int32_t mx, int32_t my,
                            const ChromeStyle& s, ChromeDisplayList& dl, bool pinnable, bool pinned)
{
    PanelFrame(dl, s, rect);
    if (pinnable) PopupPin(dl, s, ChromeTrayMenuPinRect(s, rect), pinned, mx, my);
    for (uint32_t i = 0; i < state.menuCount; ++i) {
        const auto& row = state.menu[i];
        const auto r = ChromeTrayMenuRowRect(s, rect, i, pinnable);
        const int pad = Px(s, 8);
        if (row.separator) {
            dl.Fill(r.x + pad, r.y + r.h / 2, r.w - 2 * pad, 1, HairlineColor(s, s.P().launcher));
            continue;
        }
        if (row.enabled && r.contains(mx, my))
            dl.MaterialRect(r, s.MaterialColor(s.P().taskHover), Px(s, 6));
        ChromeElidedText(dl, s, CF::Label, r.x + pad, r.y + (r.h - s.Line(CF::Label)) / 2, row.label,
                         row.enabled ? s.P().text : s.P().mutedText, r.w - 2 * pad - Px(s, 16));
        if (row.submenu)
            dl.Glyph(ChromeGlyph::ChevronRight, r.x + r.w - Px(s, 20), r.y + (r.h - Px(s, 16)) / 2, s.P().taskText);
    }
}

void ChromeBuildNotice(const ChromeNotice& notice, DesktopRect rect, int32_t mx, int32_t my,
                       const ChromeStyle& s, ChromeDisplayList& dl, SystemNoticeSeverity severity)
{
    PanelFrame(dl, s, rect);
    if (severity != SystemNoticeSeverity::Info)
        dl.Fill(rect.x + Px(s, 5), rect.y + Px(s, 12), Px(s, 3), rect.h - Px(s, 24),
                severity == SystemNoticeSeverity::Critical ? 0xffe5484du : 0xffd99a24u);
    const int x = rect.x + Px(s, 16), y = rect.y + Px(s, 12);
    const auto close = ChromeNoticeCloseRect(s, rect);
    const auto& p = s.P();
    if (close.contains(mx, my)) dl.MaterialRect(close, s.MaterialColor(p.taskHover), Px(s, 6));
    dl.Glyph(ChromeGlyph::Close, close.x + (close.w - Px(s, 16)) / 2,
             close.y + (close.h - Px(s, 16)) / 2, p.taskText);
    ChromeElidedText(dl, s, CF::Small, x, y, notice.app, p.mutedText, close.x - x);
    ChromeElidedText(dl, s, CF::Strong, x, y + s.Line(CF::Small) + Px(s, 3), notice.title, p.text, close.x - x);
    ChromeElidedText(dl, s, CF::Label, x, y + s.Line(CF::Small) + s.Line(CF::Strong) + Px(s, 8),
                     notice.body, p.secondaryText, rect.w - Px(s, 32));
    for (uint32_t i = 0; i < notice.actionCount; ++i) {
        const auto r = ChromeNoticeActionRect(s, rect, notice.actionCount, i);
        if (r.w <= 0) continue;
        dl.MaterialRect(r, s.MaterialColor(r.contains(mx, my) ? p.taskHover : p.taskActive), Px(s, 6));
        ChromeElidedText(dl, s, CF::Label, r.x + Px(s, 8), r.y + (r.h - s.Line(CF::Label)) / 2,
                         notice.actions[i], p.text, r.w - Px(s, 16));
    }
}

// ---------------------------------------------------------------------------
// Boot toast
// ---------------------------------------------------------------------------

// DESIGN.md "Token sheet": boot segments, the same in every theme.
static constexpr uint32_t BootPhaseInk[4] = {0x7db8ff, 0xb9a6f5, 0x5fd6c8, 0xf0b35a};

int ChromeBootSummaryHeight(const ChromeStyle& s, bool total, bool phases, unsigned metaLines)
{
    int h = Px(s, 12) + s.Line(CF::Strong) + Px(s, 2);
    if (total) h += s.Line(CF::Hero) + Px(s, 8);
    if (phases) h += Px(s, 6) + Px(s, 8) + s.Line(CF::Small) + s.Line(CF::Label) + Px(s, 8);
    h += static_cast<int>(metaLines) * s.Line(CF::Small);
    return h + Px(s, 12);
}

// Icon column, bold title, then the body: the total as the hero number, a
// proportional Firmware / Menu / Loader / Kernel bar with its legend, and the
// machine, composition and build lines (DESIGN.md "Toasts").
void ChromeBuildBootSummary(const ChromeBootSummaryModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    if (m.rect.w <= 0 || m.rect.h <= 0) return;
    const auto& p = s.P();
    PanelFrame(dl, s, m.rect);
    const int glyph = Px(s, 16);
    const int x = m.rect.x + Px(s, 16) + Px(s, 20) + Px(s, 12), right = m.rect.x + m.rect.w - Px(s, 12);
    const int w = right - x;
    if (w <= 0) return;
    int y = m.rect.y + Px(s, 12);
    dl.Glyph(ChromeGlyph::Bolt, m.rect.x + Px(s, 16) + (Px(s, 20) - glyph) / 2, y + (s.Line(CF::Strong) - glyph) / 2,
             p.accent);
    dl.Text(CF::Strong, x, y, "Desktop ready", p.text, w);
    const int titleW = s.TextWidth("Desktop ready", CF::Strong) + Px(s, 6);
    dl.Text(CF::Small, x + titleW, y + s.Font(CF::Strong).ascent - s.Font(CF::Small).ascent, "boot", p.mutedText,
            w - titleW);
    y += s.Line(CF::Strong) + Px(s, 2);
    if (m.total) {
        dl.Text(CF::Hero, x, y, m.total, p.text, w);
        if (m.totalNote) {
            const int lead = s.TextWidth(m.total, CF::Hero) + Px(s, 6);
            dl.Text(CF::Label, x + lead, y + s.Font(CF::Hero).ascent - s.Font(CF::Label).ascent, m.totalNote,
                    p.secondaryText, w - lead);
        }
        y += s.Line(CF::Hero) + Px(s, 8);
    }
    if (m.phaseNames[0]) {
        uint64_t total = 0;
        for (uint64_t ms : m.phaseMs) total += ms;
        const int gap = Px(s, 2), barH = Px(s, 6);
        if (total) {
            int last = 0;
            uint64_t elapsed = 0;
            for (unsigned phase = 0; phase < 4; ++phase) {
                elapsed += m.phaseMs[phase];
                const int edge = static_cast<int>(elapsed * static_cast<uint64_t>(w) / total);
                const int width = edge - last - (phase < 3 ? gap : 0);
                if (width > 0) dl.MaterialRect({x + last, y, width, barH}, 0xff000000u | BootPhaseInk[phase], Px(s, 2));
                last = edge;
            }
        } else dl.MaterialRect({x, y, w, barH}, WellColor(s, p.launcher), Px(s, 2));
        y += barH + Px(s, 8);
        // Legend: four columns, a 6 px swatch and the phase name over its time.
        const int swatch = Px(s, 6), lead = swatch + Px(s, 5);
        for (unsigned phase = 0; phase < 4; ++phase) {
            if (!m.phaseNames[phase]) continue;
            const int column = x + static_cast<int>(phase) * w / 4, columnW = w / 4 - lead;
            dl.MaterialRect({column, y + (s.Line(CF::Small) - swatch) / 2, swatch, swatch},
                            0xff000000u | BootPhaseInk[phase], Px(s, 2));
            dl.Text(CF::Small, column + lead, y, m.phaseNames[phase], p.secondaryText, columnW);
            if (m.phaseValues[phase])
                dl.Text(CF::Label, column + lead, y + s.Line(CF::Small), m.phaseValues[phase], p.text, columnW);
        }
        y += s.Line(CF::Small) + s.Line(CF::Label) + Px(s, 8);
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (!m.meta[i]) continue;
        dl.Text(i == 2 ? CF::Mono : CF::Small, x, y, m.meta[i], p.mutedText, w);
        y += s.Line(CF::Small);
    }
}

// ---------------------------------------------------------------------------
// Tray flyouts
// ---------------------------------------------------------------------------

static constexpr int FlyoutPad = 16, FlyoutGap = 12, FlyoutGraph = 48;

DesktopRect ChromeTrayFlyoutPinRect(const ChromeStyle& s, DesktopRect panel)
{
    return TaskbarPopupPinRect(*s.metrics, panel, Px(s, FlyoutPad), PanelHeaderHeight(s));
}

DesktopRect ChromeRobotPopupRect(const ChromeStyle& s, DesktopRect anchor, int screenW, int taskbarY)
{
    const int margin = Px(s, SM::PanelMargin);
    const int availableW = screenW - 2 * margin, availableH = taskbarY - 2 * margin;
    if (anchor.w <= 0 || availableW < Px(s, 180) || availableH < Px(s, 100)) return {};
    const int width = Px(s, 470), height = Px(s, 640);
    return TaskbarTooltipBox(anchor, width < availableW ? width : availableW,
                             height < availableH ? height : availableH,
                             taskbarY, margin, screenW, margin);
}

ChromeRobotChatLayout ChromeRobotChat(const ChromeStyle& s, DesktopRect p, const RobotWorkerView& worker,
                                     const RobotComposer& chat,const BrookDebugPairingUiStatus& pairing)
{
    ChromeRobotChatLayout l{};
    const int pad = Px(s, FlyoutPad), gap = Px(s, 6), row = s.Line(CF::Label) + Px(s, 5);
    const int left = p.x + pad, width = p.w - 2 * pad, buttonW = Px(s, 64), height = Px(s, 30);
    if (width < buttonW + 2 * gap) return l;
    int top = p.y + pad + PanelHeaderHeight(s) + gap;
    const int bottom = p.y + p.h - pad;
    int footer = bottom - height;
    if (footer - row <= top) return {};
    l.edit = {left, footer, width - buttonW - gap, height};
    l.send = {left + width - buttonW, footer, buttonW, height};
    const bool delivery = !worker.paired ||
        (chat.attempt && (chat.receipt == RobotReceipt::Pending || chat.receipt == RobotReceipt::Uncertain)) ||
        (!worker.threadAvailable && worker.receipt >= RobotReceipt::Delivered);
    if (delivery) {
        footer -= row;
        l.status = {left, footer, width, row};
    }
    footer -= row + gap;
    l.presence = {left, footer, width, row};
    footer -= gap;

    if (pairing.state==BROOK_DEBUG_PAIRING_PAIRED && pairing.operator_count) {
        const int columns=width>=Px(s,320)?32:16;
        const int pairingHeight=(1+64/columns)*row;
        if(top+pairingHeight+row+gap<=footer) {
            l.pairedColumns=columns;
            l.pairedLabel={left,top,width,row};
            l.pairedFingerprint={left,top+row,width,pairingHeight-row};
            const int controls=top+pairingHeight;
            const int actionW=(width-gap)/2;
            l.pairedDisconnect={left,controls,actionW,row};
            l.pairedForget={left+actionW+gap,controls,width-actionW-gap,row};
            top=controls+row+gap;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (top + 3 * row > footer) break;
        const int leaseHeight = worker.observed && worker.holders[i].step[0] && top + 5 * row <= footer ? 2 * row : row;
        l.leases[i] = {left, top, width, leaseHeight};
        top += leaseHeight;
    }
    for (unsigned i = 0; i < worker.blockerCount && i < RobotBlockers; ++i) {
        if (top + 4 * row > footer) break;
        l.blockers[i] = {left, top, width, 2 * row};
        top += 2 * row + gap / 2;
    }
    const int sectionGap = Px(s, 10);
    if (worker.observed && top + 3 * row + sectionGap <= footer) {
        top += sectionGap;
        l.queue = {left, top, width, row};
        top += row;
        if (chat.queueOpen) {
            const int room = footer - top - 4 * row;
            const unsigned count = room > 0 ? static_cast<unsigned>(room / row) : 0;
            l.queueRows = count < worker.queueCount ? count : worker.queueCount;
            top += row * l.queueRows;
        }
    }
    if (worker.observed && top + 4 * row + sectionGap <= footer) {
        top += sectionGap;
        l.agents = {left, top, width, row};
        top += row;
        if (chat.agentsOpen) {
            // Reserve the thread and room for the board link on short displays.
            int availableRows = (footer - top - Px(s, 122)) / row;
            if (availableRows >= 2 && worker.readyCount) {
                l.readyRows = 1;
                availableRows -= 2;  // Budget the Up next heading and first item together.
            }
            while (availableRows > 0 && l.activeRows < worker.activeCount) { ++l.activeRows; --availableRows; }
            while (availableRows > 0 && l.readyRows && l.readyRows < worker.readyCount) {
                ++l.readyRows; --availableRows;
            }
            top += row * (l.activeRows + l.readyRows + (l.readyRows ? 1 : 0));
            if (worker.activeTotal > l.activeRows || worker.readyTotal > l.readyRows) {
                l.agentsMore = {left, top, width, row};
                top += row;
            }
        }
    }
    if (top + 3 * row + sectionGap <= footer) {
        top += sectionGap;
        l.activity = {left, top, width, row};
        top += row;
        if (chat.activityOpen) {
            const int room = footer - top - 3 * row;
            const unsigned count = room > 0 ? static_cast<unsigned>(room / row) : 0;
            l.recentRows = count < worker.recentCount ? count : worker.recentCount;
            top += row * l.recentRows;
        }
    }
    if (top + 2 * row + sectionGap <= footer) {
        top += sectionGap;
        l.thread = {left, top + row, width, footer - top - row};
    }
    return l;
}

static void RobotNumber(char* output, unsigned value, const char* suffix)
{
    DesktopNumber(output, value);
    while (*output) ++output;
    while (*suffix) *output++ = *suffix++;
    *output = 0;
}

static unsigned RobotWrap(const ChromeStyle& s, const char* text, int width, char (&lines)[5][128])
{
    unsigned count = 0;
    for (; *text && count < 5; ++count) {
        while (*text == ' ') ++text;
        const char* begin = text;
        const char* word = nullptr;
        unsigned n = 0;
        while (*text && n + 5 < sizeof(lines[0])) {
            const auto lead = static_cast<unsigned char>(*text);
            unsigned bytes = lead < 128 ? 1 : lead < 224 ? 2 : lead < 240 ? 3 : 4;
            for (unsigned i = 1; i < bytes; ++i) {
                if (!text[i]) { bytes = i; break; }
            }
            for (unsigned i = 0; i < bytes; ++i) lines[count][n + i] = text[i];
            lines[count][n + bytes] = 0;
            if (n && s.TextWidth(lines[count], CF::Label) > width) break;
            if (*text == ' ') word = text;
            n += bytes;
            text += bytes;
        }
        if (*text && word && word > begin && count != 4) text = word;
        lines[count][text - begin] = 0;
        if (count == 4 && *text) {
            auto* end = lines[count] + (text - begin);
            *end++ = '.'; *end++ = '.'; *end++ = '.'; *end = 0;
        }
    }
    return count;
}

template<typename Visitor>
static void RobotThreadRows(const ChromeStyle& s, DesktopRect thread, const RobotWorkerView& worker,
                            const RobotComposer& chat, Visitor visit)
{
    if (!thread.w || !worker.messageCount) return;
    const int gap = Px(s, 6), line = s.Line(CF::Label), clock = s.Line(CF::Small);
    const int last = worker.messageCount - 1;
    int lastOutgoing = last;
    while (lastOutgoing >= 0 && worker.messages[lastOutgoing].incoming) --lastOutgoing;
    int firstUnread = 0;
    while (firstUnread <= last && (!worker.messages[firstUnread].incoming || worker.messages[firstUnread].read)) ++firstUnread;
    int bottom = thread.y + thread.h - gap;
    const int offset = chat.threadOffset < last ? chat.threadOffset : last;
    for (int i = last - offset; i >= 0 && bottom > thread.y; --i) {
        const auto& message = worker.messages[i];
        char lines[5][128]{};
        const unsigned count = RobotWrap(s, message.text, thread.w * 4 / 5 - 2 * gap, lines);
        if (!count) continue;
        const bool receipt = i == lastOutgoing;
        const bool divider = worker.unread > 1 && i == firstUnread;
        if (receipt) bottom -= clock;
        const int y = bottom - static_cast<int>(count) * line - clock - 2 * gap;
        visit(message, lines, count, receipt, divider, y, bottom);
        bottom = y - gap - (divider ? clock + gap : 0);
    }
}

void ChromeRobotReadBatch(const ChromeStyle& s, DesktopRect panel, const RobotWorkerView& worker,
                         const RobotComposer& chat, char (&shown)[RobotActionBytes], const BrookDebugPairingUiStatus& pairing)
{
    shown[0] = 0;
    if (!worker.paired || !worker.unread) return;
    const auto layout = ChromeRobotChat(s, panel, worker, chat, pairing);
    unsigned count = 0;
    RobotThreadRows(s, layout.thread, worker, chat, [&](const RobotMessage& message, auto&, unsigned, bool, bool,
                                                       int top, int bottom) {
        if (!message.incoming || message.read || !message.id[0] || top < layout.thread.y ||
            bottom > layout.thread.y + layout.thread.h) return;
        if (count) shown[count++] = ',';
        for (const char* id = message.id; *id; ++id) shown[count++] = *id;
        shown[count] = 0;
    });
}

void ChromeBuildRobotPopup(DesktopRect p, const NamedPresenceSnapshot& fallback,
                           const RobotWorkerView& worker, const RobotComposer& chat, bool pinned,
                           int mx, int my, const ChromeStyle& s, ChromeDisplayList& dl,const BrookDebugPairingUiStatus& pairing)
{
    if (p.w <= 0 || p.h <= 0) return;
    const auto& pal = s.P();
    dl.MaterialRect(p, s.MaterialColor(pal.launcher), Px(s, 10));
    dl.MaterialOutline(p, s.MaterialColor(pal.launcherBorder), Px(s, 10));
    const int pad = Px(s, FlyoutPad), gap = Px(s, 6), x = p.x + pad, width = p.w - 2 * pad;
    const int row = s.Line(CF::Label) + Px(s, 5);
    const auto l = ChromeRobotChat(s, p, worker, chat, pairing);
    const auto pin = ChromeTrayFlyoutPinRect(s, p);
    PopupPin(dl, s, pin, pinned, mx, my);
    const char* state = "Free";
    uint32_t dot = pal.mutedText;
    if (worker.state == RobotMachine::Down) { state = "Down"; dot = 0xe14a54; }
    else if (worker.state == RobotMachine::Limit) { state = "Blocked"; dot = 0xcc902b; }
    else if (worker.state == RobotMachine::Decision) { state = "Blocked"; dot = 0xcc902b; }
    else if (worker.state == RobotMachine::Busy || (!worker.observed && fallback.busy)) {
        state = "Busy"; dot = pal.ok;
    }
    PanelHeader(dl, s, x, p.y + pad, pin.x - x - gap, ChromeGlyph::Inbox,
                worker.machine[0] ? worker.machine : "Agents", state, dot, true);
    if (l.edit.w <= 0) return;
    if(l.pairedLabel.w) {
        const bool connected=pairing.flags&BROOK_DEBUG_PAIRING_CONNECTED;
        const bool persistent=pairing.flags&BROOK_DEBUG_PAIRING_PERSISTENT;
        const char* status=connected?(persistent?"Connected · Allow forever":"Connected · This boot"):
                                     (persistent?"Idle · Allow forever":"Idle · This boot");
        const auto label=l.pairedLabel;
        ChromeElidedText(dl,s,CF::Strong,label.x,label.y,status,pal.text,label.w);
        const auto digest=l.pairedFingerprint;
        for(unsigned at=0;at<64;at+=l.pairedColumns) {
            char part[33]{};
            for(unsigned j=0;j<l.pairedColumns;++j)part[j]=pairing.fingerprint[0][at+j];
            ChromeElidedText(dl,s,CF::Label,digest.x,digest.y+int(at/l.pairedColumns)*row,part,pal.mutedText,digest.w);
        }
        const auto disconnect=l.pairedDisconnect, forget=l.pairedForget;
        dl.MaterialRect(disconnect,s.MaterialColor(pal.taskHover),Px(s,4));
        dl.MaterialRect(forget,s.MaterialColor(pal.taskHover),Px(s,4));
        dl.Text(CF::Label,disconnect.x+gap,disconnect.y,"Disconnect",
                connected?pal.text:pal.mutedText,disconnect.w-2*gap);
        dl.Text(CF::Label,forget.x+gap,forget.y,"Forget",pal.text,forget.w-2*gap);
    }

    auto headline = [&](const DesktopRect& rect, const char* label, bool open, bool expandable) {
        if (!rect.w) return;
        ChromeElidedText(dl, s, CF::Strong, rect.x, rect.y, label, pal.text, rect.w - Px(s, 20));
        if (expandable)
            dl.Glyph(open ? ChromeGlyph::ChevronUp : ChromeGlyph::ChevronDown, rect.x + rect.w - Px(s, 17),
                     rect.y, pal.mutedText);
    };
    for (unsigned i = 0; i < 2; ++i) {
        const auto r = l.leases[i];
        if (!r.w || !worker.observed) continue;
        const auto& holder = worker.holders[i];
        const int column = Px(s, 90);
        dl.Text(CF::Small, r.x, r.y, i ? "Read only" : "Read/write", pal.mutedText);
        char lease[152]{};
        unsigned used = 0;
        auto add = [&](const char* part) {
            while (*part && used + 1 < sizeof(lease)) lease[used++] = *part++;
        };
        if (holder.agent[0]) {
            add(holder.session); add(" " BROOK_CHROME_DOT " "); add(holder.agent);
            if (holder.status[0]) { add(" " BROOK_CHROME_DOT " "); add(holder.status); }
        } else add("Free");
        ChromeElidedText(dl, s, CF::Label, r.x + column, r.y, lease, pal.text, r.w - column);
        if (r.h > row)
            ChromeElidedText(dl, s, CF::Small, r.x + column, r.y + row, holder.step, pal.secondaryText, r.w - column);
    }
    if (!worker.observed) {
        const int y = p.y + pad + PanelHeaderHeight(s) + gap;
        bool shown = false;
        for (const auto& session : fallback.sessions) {
            if (!session.occupied) continue;
            const auto& info = session.data;
            ChromeElidedText(dl, s, CF::Label, x, y, info.display, pal.text, width / 2);
            ChromeElidedText(dl, s, CF::Small, x + width / 2, y, info.machine, pal.secondaryText, width / 2);
            ChromeElidedText(dl, s, CF::Small, x, y + row, info.name, pal.secondaryText, width / 2);
            ChromeElidedText(dl, s, CF::Small, x + width / 2, y + row, info.step, pal.secondaryText, width / 2);
            shown = true;
            break;
        }
        if (!shown && l.leases[0].w) dl.Text(CF::Label, x, y, "No agent attached", pal.mutedText);
    }
    for (unsigned i = 0; i < RobotBlockers; ++i) {
        const auto r = l.blockers[i];
        if (!r.w) continue;
        const auto& blocker = worker.blockers[i];
        const bool decision = blocker.kind == RobotBlockerKind::Decision;
        const bool limit = blocker.kind == RobotBlockerKind::Limit;
        const char* label = decision ? "Needs Ian" : limit ? "Can't complete" : "Unavailable";
        const uint32_t ink = decision ? pal.accent : limit ? 0xcc902b : 0xe14a54;
        dl.MaterialRect(r, WellColor(s, pal.launcher), Px(s, 5));
        dl.Fill(r.x + Px(s, 1), r.y + Px(s, 4), Px(s, 2), r.h - Px(s, 8), ink);
        dl.Text(CF::Strong, r.x + gap, r.y + Px(s, 1), label, pal.text);
        ChromeElidedText(dl, s, CF::Small, r.x + gap, r.y + row, blocker.reason, pal.secondaryText, r.w - 2 * gap);
        if (decision && blocker.decision[0])
            TextRight(dl, s, CF::Small, r.x + r.w - gap, r.y + Px(s, 2), "Open decision", pal.accent);
    }

    if (l.queue.w) {
        if (worker.queueTotal) {
            char count[40];
            RobotNumber(count, worker.queueTotal, " waiting");
            headline(l.queue, count, chat.queueOpen, worker.queueCount != 0);
        } else dl.Text(CF::Small, l.queue.x, l.queue.y, "No one waiting", pal.mutedText);
        int y = l.queue.y + row;
        for (unsigned i = 0; i < l.queueRows; ++i, y += row) {
            const auto& entry = worker.queue[i];
            const int mid = Px(s, 90);
            ChromeElidedText(dl, s, CF::Label, x, y, entry.agent, pal.text, mid - gap);
            ChromeElidedText(dl, s, CF::Small, x + mid, y, entry.session, pal.secondaryText, width - mid);
        }
    }
    if (l.agents.w) {
        const bool populated = worker.activeTotal || worker.readyTotal;
        headline(l.agents, "Agents", chat.agentsOpen, populated);
        const int taskColumn = Px(s, 90), elapsedColumn = Px(s, 56);
        int y = l.agents.y + row;
        for (unsigned i = 0; i < l.activeRows; ++i, y += row) {
            const auto& entry = worker.active[i];
            ChromeElidedText(dl, s, CF::Small, x, y, entry.agent, pal.secondaryText, taskColumn - gap);
            ChromeElidedText(dl, s, CF::Label, x + taskColumn, y, entry.step, pal.text,
                             width - taskColumn - elapsedColumn);
            TextRight(dl, s, CF::Small, x + width, y, entry.status, pal.secondaryText);
        }
        if (l.readyRows) {
            dl.Text(CF::Small, x, y, "Up next", pal.mutedText);
            y += row;
        }
        for (unsigned i = 0; i < l.readyRows; ++i, y += row) {
            const auto& entry = worker.ready[i];
            const char* owner = entry.agent[0] ? entry.agent : "Unassigned";
            const int ownerWidth = Px(s, 105);
            ChromeElidedText(dl, s, CF::Label, x + taskColumn, y, entry.step, pal.secondaryText,
                             width - taskColumn - ownerWidth - gap);
            ChromeElidedText(dl, s, CF::Small, x + width - ownerWidth, y, owner, pal.mutedText, ownerWidth);
        }
        if (l.agentsMore.w) {
            char remaining[24];
            RobotNumber(remaining, worker.activeTotal + worker.readyTotal - l.activeRows - l.readyRows, " more");
            dl.Text(CF::Small, x + taskColumn, l.agentsMore.y, remaining, pal.accent);
        }
    }
    headline(l.activity, "Recent activity", chat.activityOpen, worker.recentCount != 0);
    if (l.recentRows) {
        int y = l.activity.y + row;
        for (unsigned i = 0; i < l.recentRows; ++i, y += row) {
            const auto& entry = worker.recent[i];
            ChromeElidedText(dl, s, CF::Label, x, y, entry.step, pal.text, width / 2);
            TextRight(dl, s, CF::Small, x + width, y, entry.status, pal.secondaryText);
        }
    }

    if (l.thread.w) {
        const int heading = l.thread.y - row;
        dl.Fill(x, heading - Px(s, 1), width, Px(s, 1), HairlineColor(s, pal.launcher));
        dl.Text(CF::Strong, x, heading + Px(s, 2), "Coordinator", pal.text);
        if (!worker.messageCount) {
            const char* label = worker.threadAvailable ? "No messages yet" : "Conversation unavailable";
            dl.Text(CF::Label, x, l.thread.y + gap, label, pal.mutedText, width);
        }
        dl.Clip(l.thread);
        const int bubbleWidth = width * 4 / 5;
        const int line = s.Line(CF::Label), clockH = s.Line(CF::Small);
        RobotThreadRows(s, l.thread, worker, chat, [&](const RobotMessage& message, char (&lines)[5][128],
                unsigned lineCount, bool receipt, bool divider, int y, int bottom) {
            const int bx = message.incoming ? x : x + width - bubbleWidth;
            const int h = bottom - y;
            if (receipt) {
                const char* label = message.read ? "Read" : "Delivered";
                const int right = x + width;
                const uint32_t ink = message.read ? pal.accent : pal.secondaryText;
                TextRight(dl, s, CF::Small, right, bottom, label, ink);
                const int mark = Px(s, 1);
                int tick = right - s.TextWidth(label, CF::Small) - Px(s, 9);
                const int tickY = bottom + clockH / 2;
                for (unsigned n = 0; n < (message.read ? 2u : 1u); ++n, tick -= Px(s, 6)) {
                    dl.Squares(tick, tickY, mark, mark, mark, mark, 2, ink);
                    dl.Squares(tick + 2 * mark, tickY + mark, mark, mark, mark, -mark, 4, ink);
                }
            }
            const uint32_t outgoing = ChromeBlendColor(pal.accent, pal.launcher, 38);
            dl.MaterialRect({bx, y, bubbleWidth, h}, message.incoming ? WellColor(s, pal.launcher)
                                                                   : s.MaterialColor(outgoing), Px(s, 7));
            if (message.incoming && !message.read)
                dl.Fill(bx, y + Px(s, 5), Px(s, 3), h - Px(s, 10), pal.accent);
            if (divider) {
                char label[24];
                RobotNumber(label, worker.unread, " new");
                const int dividerY = y - clockH - gap;
                const int labelW = s.TextWidth(label, CF::Small);
                const int mid = x + width / 2;
                const int rule = (width - labelW) / 2 - gap;
                dl.Fill(x, dividerY + clockH / 2, rule, Px(s, 1), pal.accent);
                dl.Fill(mid + labelW / 2 + gap, dividerY + clockH / 2, rule, Px(s, 1), pal.accent);
                dl.Text(CF::Small, mid - labelW / 2, dividerY, label, pal.accent);
            }
            for (unsigned lineIndex = 0; lineIndex < lineCount; ++lineIndex)
                ChromeElidedText(dl, s, CF::Label, bx + gap, y + gap + static_cast<int>(lineIndex) * line,
                                 lines[lineIndex], pal.text, bubbleWidth - 2 * gap);
            dl.Text(CF::Small, bx + gap, bottom - clockH - gap, message.clock, pal.secondaryText);
            if (message.clipped)
                TextRight(dl, s, CF::Small, bx + bubbleWidth - gap, bottom - clockH - gap, "Excerpt", pal.secondaryText);
        });
        dl.Unclip();
    }

    dl.Fill(x, l.presence.y - gap + Px(s, 1), width, Px(s, 1), HairlineColor(s, pal.launcher));
    const bool canSend = worker.paired && chat.CanSend();
    const auto edit = l.edit, send = l.send;
    dl.MaterialRect(edit, WellColor(s, pal.launcher), Px(s, 5));
    if (chat.focused) dl.MaterialOutline(edit, s.MaterialColor(pal.text), Px(s, 5));
    dl.MaterialRect(send, canSend ? s.MaterialColor(pal.taskHover) : WellColor(s, pal.launcher), Px(s, 5));
    const int editLeft = edit.x + Px(s, 7), editWidth = edit.w - Px(s, 14);
    const int editY = edit.y + (edit.h - s.Line(CF::Label)) / 2;
    const char* tail = chat.draft;
    while (*tail && s.TextWidth(tail, CF::Label) > editWidth - Px(s, 2)) ++tail;
    ChromeElidedText(dl, s, CF::Label, editLeft, editY, chat.length ? tail : "Message Coordinator",
                     chat.length ? pal.text : pal.mutedText, editWidth);
    const char* button = chat.attempt && chat.receipt == RobotReceipt::Uncertain ? "Retry" : "Send";
    dl.Text(CF::Label, send.x + (send.w - s.TextWidth(button, CF::Label)) / 2, editY,
            button, canSend ? pal.text : pal.mutedText);
    const char* status = !worker.paired ? "Desktop chat is not paired" :
        chat.attempt && chat.receipt == RobotReceipt::Pending ? "Sending" :
        chat.attempt && chat.receipt == RobotReceipt::Uncertain ? "Delivery unconfirmed" :
        !worker.threadAvailable && worker.receipt == RobotReceipt::Read ? "Read by coordinator" :
        !worker.threadAvailable && worker.receipt == RobotReceipt::Delivered ? "Delivered to Mission Control" : "";
    const bool online = worker.listener == RobotListener::Online;
    const int presenceX = l.presence.x + Px(s, 11);
    const int presenceY = l.presence.y + s.Line(CF::Small) / 2;
    dl.MaterialRect({l.presence.x, presenceY - Px(s, 3), Px(s, 6), Px(s, 6)},
                    online ? pal.ok : pal.mutedText, Px(s, 3));
    const char* label = online ? "Coordinator online" : "Coordinator offline";
    dl.Text(CF::Small, presenceX, l.presence.y, label, online ? pal.ok : pal.secondaryText, l.presence.w);
    if (!online) {
        const int dashX = presenceX + s.TextWidth(label, CF::Small) + gap;
        dl.Fill(dashX, presenceY, Px(s, 11), Px(s, 1), pal.secondaryText);
        dl.Text(CF::Small, dashX + Px(s, 11) + gap, l.presence.y, "messages will wait",
                pal.secondaryText, l.presence.x + l.presence.w - dashX - Px(s, 11) - gap);
    }
    if (*status) ChromeElidedText(dl, s, CF::Small, l.status.x, l.status.y, status, pal.secondaryText, l.status.w);
}

int ChromeTrayFlyoutHeight(const ChromeStyle& s, bool network, bool live, unsigned powerRows, bool gpu)
{
    const int row = s.Line(CF::Label), rowGap = Px(s, 5);
    const int h = 2 * Px(s, FlyoutPad) + PanelHeaderHeight(s) + Px(s, FlyoutGap);
    if (network) return h + (live ? 3 * row + 2 * rowGap : row);
    if (!live) return h + (gpu ? 2 * row + rowGap : row);
    const int rows = 2 + static_cast<int>(powerRows) + (gpu ? 2 : 0);
    return h + s.Line(CF::Hero) + Px(s, FlyoutGap) + Px(s, FlyoutGraph) + Px(s, FlyoutGap) + rows * row + (rows - 1) * rowGap;
}

namespace {
// Bounded text builder for the flyout's power rows.
struct FlyoutText {
    char text[48]{};
    unsigned used = 0;
    FlyoutText& Add(const char* v) { while (*v && used + 1 < sizeof(text)) text[used++] = *v++; text[used] = 0; return *this; }
    FlyoutText& Number(unsigned v) { char n[12]; DesktopNumber(n, v); return Add(n); }
    // "15 W", "12.5 W": tenths only when they are not zero.
    FlyoutText& Watts(uint32_t mw) {
        const uint32_t tenths = (mw + 50) / 100;
        Number(tenths / 10);
        if (tenths % 10) { const char d[3] = {'.', static_cast<char>('0' + tenths % 10), 0}; Add(d); }
        return Add(" W");
    }
    // A PERF_CTL ratio (x100 MHz) as "1.8 GHz".
    FlyoutText& Ghz(unsigned ratio) {
        Number(ratio / 10);
        const char d[3] = {'.', static_cast<char>('0' + ratio % 10), 0};
        return Add(d).Add(" GHz");
    }
};
} // namespace

// A PanelRow drawing the first value (longest first) that leaves room after the key.
static int PanelRowFit(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w, const char* key,
                       const FlyoutText* values, unsigned count)
{
    const int room = w - s.TextWidth(key, CF::Label) - Px(s, 12);
    unsigned pick = 0;
    while (pick + 1 < count && s.TextWidth(values[pick].text, CF::Label) > room) ++pick;
    return PanelRow(dl, s, x, y, w, key, values[pick].text);
}

// Sensor/Throttles-at continuation: RAPL limits, then the balance controller.
static int PowerRows(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w, const ChromePowerModel& p)
{
    using M = ChromeBalanceMode;
    if (p.pl1Mw) {
        FlyoutText t[3];
        t[0].Watts(p.pl1Mw).Add(" sustained");
        t[1].Watts(p.pl1Mw);
        t[2].Watts(p.pl1Mw);
        if (p.pl2Mw) {
            t[0].Add(" " BROOK_CHROME_DOT " ").Watts(p.pl2Mw).Add(" burst");
            t[1].Add(" " BROOK_CHROME_DOT " ").Watts(p.pl2Mw).Add(" burst");
            t[2].Add(" / ").Watts(p.pl2Mw);
        }
        y = PanelRowFit(dl, s, x, y, w, "Power limit", t, 3);
    }
    if (p.mode == M::Unavailable) {
        // No balance controller (e.g. a desktop): the CPU's own limit only.
        if (!p.cpuMaxMhz) return y;
        FlyoutText cpu[2];
        cpu[0].Add("Turbo " BROOK_CHROME_DOT " base ").Ghz(p.cpuMaxMhz / 100);
        cpu[1].Add("Base ").Ghz(p.cpuMaxMhz / 100);
        return PanelRowFit(dl, s, x, y, w, "CPU limit", cpu, 2);
    }
    const bool capping = p.mode == M::Light || p.mode == M::Heavy || p.mode == M::Idle;
    // Longest first; the first that leaves room after the key is drawn.
    // With the max non-turbo clock first, then with "(balance)" alone, then bare.
    FlyoutText cpu[4];
    const bool idleCap = capping && p.capRatio && p.mode == M::Idle, balanceCap = capping && p.capRatio && !idleCap;
    for (unsigned i = 0; i < 4; ++i) {
        if (idleCap) cpu[i].Add("Idle " BROOK_CHROME_DOT " ").Ghz(p.capRatio);
        else if (balanceCap) cpu[i].Ghz(p.capRatio).Add(i == 0 || i == 2 ? " (balance)" : "");
        else cpu[i].Add("Turbo");
        if (p.cpuMaxMhz && i < 2) cpu[i].Add(" " BROOK_CHROME_DOT " max ").Ghz(p.cpuMaxMhz / 100);
    }
    y = PanelRowFit(dl, s, x, y, w, "CPU limit", cpu, 4);
    FlyoutText gpu;
    if (p.gpuMhz) gpu.Number(p.gpuMhz).Add(" MHz");
    else gpu.Add("Idle");
    // The unit once: "900 MHz · max 950", "Idle · max 450 MHz".
    if (p.gpuTopMhz) gpu.Add(" " BROOK_CHROME_DOT " max ").Number(p.gpuTopMhz).Add(p.gpuMhz ? "" : " MHz");
    y = PanelRow(dl, s, x, y, w, "GPU clock", gpu.text);
    FlyoutText ctl;
    const char* phase = p.mode == M::Heavy ? "heavy" : p.mode == M::Idle ? "idle" :
                        p.mode == M::Light ? "light" : p.mode == M::Starting ? "starting" : nullptr;
    if (phase) ctl.Add("Balance " BROOK_CHROME_DOT " ").Add(phase);
    else ctl.Add(p.mode == M::OptedOut ? "Opted out" : "Off");
    // The package budget; drop the word, then the budget, when crowded.
    FlyoutText c[3] = {ctl, ctl, ctl};
    if (phase && p.targetMw) {
        c[0].Add(" " BROOK_CHROME_DOT " ").Watts(p.targetMw).Add(" target");
        c[1].Add(" " BROOK_CHROME_DOT " ").Watts(p.targetMw);
    }
    return PanelRowFit(dl, s, x, y, w, "Controller", c, 3);
}

void ChromeBuildTrayFlyout(const ChromeTrayFlyoutModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const DesktopRect& p = m.rect;
    if (p.w <= 0 || p.h <= 0) return;
    const auto& pal = s.P();
    PanelFrame(dl, s, p);
    const int pad = Px(s, FlyoutPad), x = p.x + pad, w = p.w - 2 * pad;
    int y = p.y + pad;
    const auto pin = ChromeTrayFlyoutPinRect(s, p);
    const int headerW = pin.x - x - Px(s, 8);
    PopupPin(dl, s, pin, m.pinned, m.mouseX, m.mouseY);
    const auto& t = m.telemetry;
    if (m.network) {
        PanelHeader(dl, s, x, y, headerW, m.connected ? ChromeGlyph::Network : ChromeGlyph::NetworkOff, "Network",
                    m.connected ? "Connected" : "Disconnected", m.connected ? pal.ok : pal.mutedText);
        y += PanelHeaderHeight(s) + Px(s, FlyoutGap);
        if (!m.connected) { dl.Text(CF::Label, x, y, "No network connection.", pal.secondaryText, w); return; }
        char rate[24];
        y = PanelRow(dl, s, x, y, w, "Address", m.readout ? m.readout : "");
        DesktopRate(rate, t.stats.downBytesPerSecond);
        unsigned n = 0; while (rate[n]) ++n; CopyText(rate + n, " MB/s", sizeof(rate) - n);
        y = PanelRow(dl, s, x, y, w, "Download", rate);
        DesktopRate(rate, t.stats.upBytesPerSecond);
        n = 0; while (rate[n]) ++n; CopyText(rate + n, " MB/s", sizeof(rate) - n);
        PanelRow(dl, s, x, y, w, "Upload", rate);
        return;
    }
    const bool live = t.thermal && t.latest.pkgC >= 0;
    const bool gpu = m.gpuTemperature && *m.gpuTemperature;
    const ThermalSample& now = t.pointCount && t.points ? t.points[t.pointCount - 1] : t.latest;
    PanelHeader(dl, s, x, y, headerW, ChromeGlyph::Temperature, "Temperature",
                live ? ThermalWord(now.pkgC, t.tjmax) : gpu ? "RTX 2080" : "Unavailable",
                live ? ThermalInk(s, now.pkgC, t.tjmax, pal.ok) : pal.mutedText);
    y += PanelHeaderHeight(s) + Px(s, FlyoutGap);
    if (live) {
        char value[24];
        ThermalText(value, now.pkgC, true);
        dl.Text(CF::Hero, x, y, value, pal.text, w);
        if (t.rapl) {
            char power[24];
            PowerText(power, now.pkgMw);
            dl.Text(CF::Body, x + s.TextWidth(value, CF::Hero) + Px(s, 8), y + s.Font(CF::Hero).ascent - s.Font(CF::Body).ascent,
                    power, pal.secondaryText);
        }
        y += s.Line(CF::Hero) + Px(s, FlyoutGap);
        ThermalBars(dl, s, GraphBox(dl, s, {x, y, w, Px(s, FlyoutGraph)}), t);
        y += Px(s, FlyoutGraph) + Px(s, FlyoutGap);
        y = PanelRow(dl, s, x, y, w, "Sensor", "CPU package");
        char limit[24];
        ThermalText(limit, static_cast<int32_t>(t.tjmax ? t.tjmax : 100), true);
        y = PanelRow(dl, s, x, y, w, "Throttles at", limit);
        y = PowerRows(dl, s, x, y, w, t.power);
    } else if (!gpu) {
        dl.Text(CF::Label, x, y, "No temperature sensor reported.", pal.secondaryText, w);
    }
    if (gpu) {
        y = PanelRow(dl, s, x, y, w, "GPU temperature", m.gpuTemperature);
        PanelRow(dl, s, x, y, w, "GPU activity", m.gpuActivity && *m.gpuActivity ? m.gpuActivity : "Unavailable");
    }
}

ChromeDiskPopupLayout ChromeDiskPopupLayoutFor(const ChromeStyle& s, DesktopRect anchor, int screenW,
                                               int taskbarY, uint32_t total)
{
    ChromeDiskPopupLayout layout{};
    const int pad = Px(s, FlyoutPad), gap = Px(s, FlyoutGap), margin = Px(s, 8);
    const int w = screenW - 2 * margin < Px(s, 368) ? screenW - 2 * margin : Px(s, 368);
    const int footer = Px(s, 28);
    const int header = PanelHeaderHeight(s) + gap + 2 * (s.Line(CF::Label) + Px(s, 5)) + gap + s.Line(CF::Small);
    const int row = s.Line(CF::Label) + Px(s, 7);
    const int available = taskbarY - 2 * margin - 2 * pad - header;
    if (w < Px(s, 180) || available < row) return layout;

    const int room = available / row;
    const uint32_t fit = room < int(DiskPopupPageRows) ? uint32_t(room) : DiskPopupPageRows;
    const bool overflow = total > fit;
    const int scrollRoom = (available - footer) / row;
    if (overflow && scrollRoom < 1) return layout;
    const uint32_t rows = overflow ? (scrollRoom < int(fit) ? uint32_t(scrollRoom) : fit)
                                  : total ? total : 1;
    const int h = 2 * pad + header + int(rows) * row + (overflow ? footer : 0);
    layout.panel = TaskbarTooltipBox(anchor, w, h, taskbarY, margin, screenW, margin);
    const auto& p = layout.panel;
    layout.pin = ChromeTrayFlyoutPinRect(s, p);
    layout.rows = {p.x + pad, p.y + pad + header, w - 2 * pad, int(rows) * row};
    layout.pageRows = rows;
    layout.rowHeight = row;
    if (overflow) {
        const int button = Px(s, 24), right = p.x + p.w - pad;
        const int top = layout.rows.y + layout.rows.h + Px(s, 2);
        layout.next = {right - button, top, button, button};
        layout.previous = {layout.next.x - button - Px(s, 4), top, button, button};
    }
    return layout;
}

static void StorageSize(char* out, uint64_t bytes, bool decimal)
{
    static const char* const units[] = {" B", " KiB", " MiB", " GiB", " TiB", " PiB", " EiB"};
    uint64_t unit = 1;
    unsigned index = 0;
    for (; index < 6 && bytes / unit >= 1024; ++index) unit *= 1024;
    DesktopNumber(out, unsigned(bytes / unit));
    while (*out) ++out;
    if (index && decimal) {
        *out++ = '.';
        *out++ = char('0' + (bytes % unit) * 10 / unit);
    }
    CopyText(out, units[index], 8);
}

static void DiskSizes(char (&out)[48], const DesktopDiskVolume& row, bool decimal)
{
    StorageSize(out, row.freeBytes, decimal);
    unsigned len = 0; while (out[len]) ++len;
    CopyText(out + len, " / ", sizeof(out) - len);
    StorageSize(out + len + 3, row.totalBytes, decimal);
}

void ChromeBuildDiskPopup(const ChromeDiskPopupLayout& l, const DesktopDiskPage& page, uint64_t readRate,
                          uint64_t writeRate, bool pinned, int32_t mx, int32_t my,
                          const ChromeStyle& s, ChromeDisplayList& dl)
{
    if (!l.pageRows) return;
    const auto& p = s.P();
    const int pad = Px(s, FlyoutPad), x = l.panel.x + pad, w = l.panel.w - 2 * pad;
    int y = l.panel.y + pad;
    PanelFrame(dl, s, l.panel);
    PanelHeader(dl, s, x, y, l.pin.x - x - Px(s, 8), ChromeGlyph::Disk, "Disk", nullptr, 0);
    PopupPin(dl, s, l.pin, pinned, mx, my);
    y += PanelHeaderHeight(s) + Px(s, FlyoutGap);
    const auto rate = [&](const char* label, uint64_t value) {
        char text[24]{};
        DesktopRate(text, value);
        unsigned len = 0; while (text[len]) ++len;
        CopyText(text + len, " MB/s", sizeof(text) - len);
        y = PanelRow(dl, s, x, y, w, label, text);
    };
    rate("Read", readRate);
    rate("Write", writeRate);

    const int headingY = l.rows.y - s.Line(CF::Small);
    dl.Text(CF::Small, x, headingY, "Mounted volumes", p.mutedText);
    TextRight(dl, s, CF::Small, x + w, headingY, "Free / total", p.mutedText);
    if (!page.count) {
        dl.Text(CF::Label, x, l.rows.y + Px(s, 3),
                page.measured ? "No mounted storage volumes" : "Checking volumes...", p.secondaryText, w);
    }
    for (uint32_t i = 0; i < page.count; ++i) {
        const auto& row = page.rows[i];
        char value[48] = "Unknown";
        if (row.available) {
            DiskSizes(value, row, true);
            if (s.TextWidth(value, CF::Small) > w - Px(s, 42)) DiskSizes(value, row, false);
        }
        const int valueW = s.TextWidth(value, CF::Small);
        const int top = l.rows.y + int(i) * l.rowHeight;
        const int nameWidth = w - valueW - Px(s, 8);
        if (row.available && row.totalBytes && row.freeBytes <= row.totalBytes) {
            const uint32_t percent = DesktopDiskUsagePercent(row.totalBytes, row.freeBytes);
            const uint64_t warningFree = row.totalBytes / 10 + (row.totalBytes % 10 != 0);
            const uint32_t color = row.freeBytes < warningFree ? p.hot :
                                   percent < 80 ? p.accent : p.secondaryText;
            const int barY = top + l.rowHeight - Px(s, 3);
            const int height = Px(s, 2);
            const uint32_t track = ChromeBlendColor(p.launcher, p.mutedText, 66);
            dl.Fill(x, barY, w, height, 0xff000000u | track);
            const int filled = w * int(percent) / 100;
            if (filled > 0) dl.Fill(x, barY, filled, height, 0xff000000u | color);
        }
        ChromeElidedText(dl, s, CF::Label, x, top + (l.rowHeight - s.Line(CF::Label)) / 2,
                         row.path, p.text, nameWidth);
        if (valueW <= w) TextRight(dl, s, CF::Small, x + w, top + (l.rowHeight - s.Line(CF::Small)) / 2,
                                  value, row.available ? p.secondaryText : p.mutedText);
    }
    if (l.next.w > 0 && page.total > l.pageRows && page.count) {
        char pageText[48]{};
        DesktopNumber(pageText, page.first + 1);
        unsigned n = 0; while (pageText[n]) ++n;
        pageText[n++] = '-';
        DesktopNumber(pageText + n, page.first + page.count);
        while (pageText[n]) ++n;
        CopyText(pageText + n, " of ", sizeof(pageText) - n);
        DesktopNumber(pageText + n + 4, page.total);
        dl.Text(CF::Small, x, l.next.y + (l.next.h - s.Line(CF::Small)) / 2, pageText, p.secondaryText);
        const auto button = [&](DesktopRect rect, ChromeGlyph glyph, bool enabled) {
            if (enabled && rect.contains(mx, my)) ChromeMaterialRect(dl, s, rect, p.taskHover);
            const int g = Px(s, 16);
            dl.Glyph(glyph, rect.x + (rect.w - g) / 2, rect.y + (rect.h - g) / 2,
                     enabled ? p.text : p.mutedText);
        };
        button(l.previous, ChromeGlyph::ChevronUp, page.first != 0);
        button(l.next, ChromeGlyph::ChevronDown, page.first + page.count < page.total);
    }
}

// ---------------------------------------------------------------------------
// Performance HUD
// ---------------------------------------------------------------------------

static constexpr int HudPad = 12, HudGap = 8, HudGraph = 44;

// Compact: APP and COMP in the taskbar, each a caption label, a 16-bar graph
// and the newest interval.
void ChromeBuildCompactHud(const ChromePerformanceHudModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const auto& p = s.P();
    if (m.rect.w <= 0) return;
    const int small = s.Line(CF::Small), label = s.Line(CF::Label), graphH = Px(s, 16), graphW = CompactHudBars * Px(s, 3);
    const int labelY = m.rect.y + (m.rect.h - small) / 2, valueY = m.rect.y + (m.rect.h - label) / 2;
    const int valueW = s.TextWidth("000", CF::Label);
    int x = m.rect.x + Px(s, 8);
    for (unsigned series = 0; series < 2; ++series) {
        const char* name = series ? "COMP" : "APP";
        const auto* h = series ? m.telemetry.compositor : m.telemetry.app;
        dl.Text(CF::Small, x, labelY, name, p.mutedText);
        x += s.TextWidth(name, CF::Small) + Px(s, 6);
        if (h) CadenceBars(dl, s, {x, m.rect.y + (m.rect.h - graphH) / 2, graphW, graphH}, *h, m.tick, h->bins.Read(m.tick).Scale(),
                           series ? p.ok : p.accent);
        x += graphW + Px(s, 6);
        char value[12] = "-";
        if (h) CadenceLatest(*h, m.tick, value);
        TextRight(dl, s, CF::Label, x + valueW, valueY, value, p.text);
        x += valueW + (series ? Px(s, 4) : Px(s, 12));
    }
    dl.Text(CF::Small, x, labelY, "ms", p.mutedText);
}

DesktopRect ChromePerformanceHudPinRect(const ChromeStyle& s, DesktopRect panel)
{
    return TaskbarPopupPinRect(*s.metrics, panel, Px(s, HudPad), s.Line(CF::Strong));
}

int ChromePerformanceHudHeight(const ChromeStyle& s, bool thermal)
{
    const int group = s.Line(CF::Body) + Px(s, 4) + Px(s, HudGraph);
    return 2 * Px(s, HudPad) + s.Line(CF::Strong) + 3 * Px(s, HudGap) + 2 * group +
           (thermal ? group : s.Line(CF::Body));
}

// One HUD graph: caption label, the newest value, percentiles at the right,
// then the graph in its well.
static int HudGroup(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w, const char* label,
                    const char* value, const char* detail, bool graph, DesktopRect* plot)
{
    const auto& p = s.P();
    const int row = s.Line(CF::Body), ascent = s.Font(CF::Body).ascent;
    const int labelW = s.TextWidth("COMP", CF::Small) + Px(s, 8);
    dl.Text(CF::Small, x + Px(s, 2), y + ascent - s.Font(CF::Small).ascent, label, p.secondaryText);
    dl.Text(CF::Body, x + Px(s, 2) + labelW, y, value, p.text);
    if (detail) TextRight(dl, s, CF::Small, x + w - Px(s, 2), y + ascent - s.Font(CF::Small).ascent, detail, p.mutedText);
    y += row;
    if (!graph) return y;
    y += Px(s, 4);
    *plot = GraphBox(dl, s, {x, y, w, Px(s, HudGraph)});
    return y + Px(s, HudGraph);
}

static void HudCadence(ChromeDisplayList& dl, const ChromeStyle& s, int x, int& y, int w,
                       const DesktopIntervals<>* history, uint64_t tick, const char* label, uint32_t ink)
{
    char value[24] = "-", detail[48]{};
    const auto summary = history ? history->bins.Read(tick) : DesktopFrameBins::Summary{};
    if (history) {
        char number[12];
        if (CadenceLatest(*history, tick, number)) { CopyText(value, number, sizeof(value)); unsigned n = 0; while (value[n]) ++n; CopyText(value + n, " ms", sizeof(value) - n); }
        if (summary.count) {
            unsigned used = 0;
            auto append = [&](const char* v) { while (*v && used + 1 < sizeof(detail)) detail[used++] = *v++; detail[used] = 0; };
            append("p80 "); DesktopNumber(number, summary.p80); append(number);
            append(" " BROOK_CHROME_DOT " p95 "); DesktopNumber(number, summary.p95); append(number);
            append(" " BROOK_CHROME_DOT " max "); DesktopNumber(number, summary.max); append(number);
        } else CopyText(detail, "no recent frames", sizeof(detail));
    }
    DesktopRect plot{};
    y = HudGroup(dl, s, x, y, w, label, value, detail, true, &plot);
    const int budget = int(uint64_t(plot.h) * 167 / (uint64_t(summary.Scale()) * 10));
    dl.Fill(plot.x, plot.y + plot.h - (budget ? budget : 1), plot.w, 1, HairlineColor(s, s.P().launcher));
    if (history) CadenceBars(dl, s, plot, *history, tick, summary.Scale(), ink);
}

void ChromeBuildPerformanceHud(const ChromePerformanceHudModel& m, const ChromeStyle& s, ChromeDisplayList& dl)
{
    if (m.rect.w <= 0 || m.rect.h <= 0) return;
    const auto& p = s.P();
    const int pad = Px(s, HudPad), x = m.rect.x + pad, w = m.rect.w - 2 * pad;
    int y = m.rect.y + pad;
    PanelFrame(dl, s, m.rect);
    dl.Text(CF::Strong, x + Px(s, 4), y, "Performance", p.text, w);
    const auto pin = ChromePerformanceHudPinRect(s, m.rect);
    PopupPin(dl, s, pin, m.pinned, m.mouseX, m.mouseY);
    TextRight(dl, s, CF::Small, pin.x - Px(s, 8), y + s.Font(CF::Strong).ascent - s.Font(CF::Small).ascent,
              "16.7 ms budget", p.mutedText);
    y += s.Line(CF::Strong) + Px(s, HudGap);
    const auto& t = m.telemetry;
    HudCadence(dl, s, x, y, w, t.app, m.tick, "APP", p.accent);
    y += Px(s, HudGap);
    HudCadence(dl, s, x, y, w, t.compositor, m.tick, "COMP", p.ok);
    y += Px(s, HudGap);
    const bool live = t.thermal && t.latest.pkgC >= 0;
    char value[24] = "n/a", power[32]{};
    DesktopRect plot{};
    if (live) {
        const ThermalSample& now = t.pointCount && t.points ? t.points[t.pointCount - 1] : t.latest;
        ThermalText(value, now.pkgC, true);
        if (t.rapl) { PowerText(power, now.pkgMw); unsigned n = 0; while (power[n]) ++n; CopyText(power + n, " package", sizeof(power) - n); }
    }
    HudGroup(dl, s, x, y, w, "TEMP", value, power[0] ? power : nullptr, live, &plot);
    if (live) ThermalBars(dl, s, plot, t);
}

ChromeStatsPopupLayout ChromeStatsPopupLayoutFor(const ChromeStyle& s, DesktopRect anchor, int screenW,
                                                 int taskbarY, DesktopStatsPanel panel, uint32_t cores,
                                                 bool keepPinReachable, int contentOffset, uint32_t taskRows, bool expanded)
{
    ChromeStatsPopupLayout layout{};
    const int pad = Px(s, FlyoutPad), gap = Px(s, FlyoutGap), margin = Px(s, 8);
    const int maxW = screenW - 2 * margin, preferredW = Px(s, 368);
    const int w = maxW < preferredW ? maxW : preferredW;
    const int head = 2 * pad + PanelHeaderHeight(s) + gap;
    const int budget = taskbarY - 2 * margin - head;
    const int row = s.Line(CF::Label) + Px(s, 5);
    const int caption = s.Line(CF::Small);
    const int footer = Px(s, 28);
    if (!anchor.w || w < Px(s, 180)) return layout;

    // A pinned panel keeps its header available on a display that no longer
    // has room for its data. Growing the display restores the same panel.
    const auto collapse = [&]() {
        ChromeStatsPopupLayout header{};
        if (keepPinReachable && budget >= 0) {
            header.panel = TaskbarTooltipBox(anchor, w, head, taskbarY, margin, screenW, margin);
            header.pin = ChromeTrayFlyoutPinRect(s, header.panel);
            header.body.x = header.panel.x + pad;
        }
        return header;
    };

    int bodyH = 0, modeFooter = 0;
    bool paged = false;
    switch (panel) {
    case DesktopStatsPanel::CpuMemory: {
        layout.expanded = expanded;
        modeFooter = footer;
        const int viewport = budget - modeFooter;
        if (viewport < row) return collapse();
        const uint32_t taskLimit = expanded ? DetailedTopTasks : CompactTopTasks;
        layout.taskRows = taskRows > taskLimit ? taskLimit : taskRows ? taskRows : 1;
        const int tasksHeight = gap + caption + int(layout.taskRows) * row;
        const int divider = 2 * gap + Px(s, 1);
        if (expanded) {
            const int cpuFixed = caption + tasksHeight;
            const int memoryFixed = 7 * row + Px(s, 8) + 3 * caption;
            const int fixed = cpuFixed + memoryFixed + divider;
            const uint32_t total = cores ? (cores + 1) / 2 : 1;
            layout.coreRows = total < 6 ? total : 6;
            if (fixed + int(layout.coreRows) * row + (layout.coreRows < total ? footer : 0) > viewport) {
                const int fit = (viewport - fixed - footer) / row;
                if (fit < int(layout.coreRows)) layout.coreRows = fit > 1 ? unsigned(fit) : 1;
            }
            paged = layout.coreRows < total;
            layout.cpuHeight = cpuFixed + int(layout.coreRows) * row + (paged ? footer : 0);
            bodyH = layout.cpuHeight + divider + memoryFixed;
        } else {
            bodyH = 2 * row + tasksHeight;
        }
        if (bodyH <= viewport) break;
        const int minimumLast = bodyH - viewport;
        bodyH = viewport;
        // Stop at full rows below the fixed header. Round the end up so the
        // last row is visible without cutting the first drawn row.
        const auto stop = [&](int y) {
            if (layout.scrollCount == 0 || layout.scrollStops[layout.scrollCount - 1] < minimumLast)
                layout.scrollStops[layout.scrollCount++] = y;
        };
        stop(0);
        if (expanded) {
            for (uint32_t i = 0; i < layout.coreRows; ++i) stop(caption + int(i) * row);
            const int coreEnd = caption + int(layout.coreRows) * row;
            if (paged) stop(coreEnd);
            const int tasks = coreEnd + (paged ? footer : 0) + gap;
            stop(tasks);
            for (uint32_t i = 0; i < layout.taskRows; ++i) stop(tasks + caption + int(i) * row);
            const int memory = layout.cpuHeight + divider;
            stop(memory);
            for (unsigned i = 0; i < 3; ++i) stop(memory + caption + int(i) * row);
            const int bar = memory + caption + 3 * row;
            stop(bar);
            const int remaining = bar + Px(s, 8) + 2 * caption;
            for (unsigned i = 0; i < 4; ++i) stop(remaining + int(i) * row);
        } else {
            stop(row);
            const int tasks = 2 * row + gap;
            stop(tasks);
            for (uint32_t i = 0; i < layout.taskRows; ++i) stop(tasks + caption + int(i) * row);
        }
        layout.scrollLimit = layout.scrollStops[layout.scrollCount - 1];
        while (layout.scrollIndex + 1 < layout.scrollCount &&
               layout.scrollStops[layout.scrollIndex + 1] <= contentOffset) ++layout.scrollIndex;
        layout.contentOffset = layout.scrollStops[layout.scrollIndex];
        break;
    }
    case DesktopStatsPanel::Compositor:
    case DesktopStatsPanel::App: {
        const int fixed = 2 * caption + 2 * gap + 3 * row;
        int plot = budget - fixed;
        if (plot > Px(s, 108)) plot = Px(s, 108);
        if (plot < Px(s, 32)) return collapse();
        bodyH = fixed + plot;
        break;
    }
    case DesktopStatsPanel::None: return layout;
    }
    if (bodyH > budget) return collapse();
    layout.panel = TaskbarTooltipBox(anchor, w, head + bodyH + modeFooter, taskbarY, margin, screenW, margin);
    const auto& p = layout.panel;
    layout.pin = ChromeTrayFlyoutPinRect(s, p);
    layout.body = {p.x + pad, p.y + head - pad, w - 2 * pad, bodyH};
    layout.rowHeight = row;
    const int button = Px(s, 24), right = p.x + w - pad - button;
    if (paged) {
        const int top = layout.body.y - layout.contentOffset + caption + int(layout.coreRows) * row + Px(s, 2);
        layout.next = {right, top, button, button};
        layout.previous = {right - button - Px(s, 4), top, button, button};
    }
    if (modeFooter) {
        const int top = layout.body.y + layout.body.h + Px(s, 2);
        layout.modeToggle = {layout.body.x, top, s.TextWidth("Details", CF::Label) + Px(s, 16), button};
        if (layout.scrollLimit) {
            layout.scrollDown = {right, top, button, button};
            layout.scrollUp = {right - button - Px(s, 4), top, button, button};
        }
    }
    return layout;
}

static void DetailedValue(ChromeDisplayList& dl, const ChromeStyle& s, int x, int y, int w,
                          const char* label, const char* value)
{
    const int valueWidth = s.TextWidth(value, CF::Label), gap = Px(s, 8);
    if (valueWidth > w) return;
    ChromeElidedText(dl, s, CF::Label, x, y, label, s.P().secondaryText, w - valueWidth - gap);
    TextRight(dl, s, CF::Label, x + w, y, value, s.P().text);
}

static void DetailedPercent(char* out, uint8_t percent)
{
    if (percent == DetailedNoPercent) { CopyText(out, "Unknown", 8); return; }
    DesktopNumber(out, percent);
    while (*out) ++out;
    CopyText(out, "%", 2);
}

static void DetailedStatsButton(ChromeDisplayList& dl, const ChromeStyle& s, DesktopRect rect,
                                ChromeGlyph glyph, bool enabled, int32_t mx, int32_t my)
{
    const auto& p = s.P();
    if (enabled && rect.contains(mx, my)) ChromeMaterialRect(dl, s, rect, p.taskHover);
    const int g = Px(s, 16);
    dl.Glyph(glyph, rect.x + (rect.w - g) / 2, rect.y + (rect.h - g) / 2, enabled ? p.text : p.mutedText);
}

static void DetailedUsageBar(ChromeDisplayList& dl, const ChromeStyle& s, DesktopRect bounds,
                             unsigned percent, bool warning)
{
    if (percent > 100) return;
    const auto& p = s.P();
    const uint32_t color = warning ? p.hot : percent < 80 ? p.accent : p.secondaryText;
    dl.Fill(bounds.x, bounds.y, bounds.w, bounds.h, 0xff000000u | ChromeBlendColor(p.launcher, p.mutedText, 66));
    const int filled = bounds.w * int(percent) / 100;
    if (filled > 0) dl.Fill(bounds.x, bounds.y, filled, bounds.h, 0xff000000u | color);
}

static void DetailedTasks(ChromeDisplayList& dl, const ChromeStyle& s, DesktopRect b, int y, int row,
                          const DesktopDetailedStats& stats, uint32_t taskRows, bool compact)
{
    const auto& p = s.P();
    const int caption = s.Line(CF::Small);
    const char* basis = compact ? "% of CPU" : "% of one CPU";
    dl.Text(CF::Small, b.x, y, "Top tasks", p.mutedText, b.w - s.TextWidth(basis, CF::Small) - Px(s, 4));
    TextRight(dl, s, CF::Small, b.x + b.w, y, basis, p.mutedText);
    y += caption;
    if (!stats.tasksMeasured || !stats.tasks[0].ticks) {
        dl.Text(CF::Label, b.x, y, stats.tasksMeasured ? "No active tasks" : "Sampling tasks...",
                p.secondaryText, b.w);
        return;
    }
    for (uint32_t i = 0; i < taskRows; ++i) {
        const auto& task = stats.tasks[i];
        if (!task.ticks) break;
        char value[8]{};
        DetailedPercent(value, compact ? DesktopTaskTotalCpuPercent(task.percent, stats.coreCount) : task.percent);
        int infoWidth = 0;
        if (!compact) {
            char info[16] = "#";
            DesktopNumber(info + 1, task.tid);
            infoWidth = s.TextWidth(info, CF::Small) + Px(s, 6);
            dl.Text(CF::Small, b.x, y + s.Font(CF::Label).ascent - s.Font(CF::Small).ascent, info, p.mutedText);
        }
        DetailedValue(dl, s, b.x + infoWidth, y, b.w - infoWidth, task.name[0] ? task.name : "(unnamed)", value);
        y += row;
    }
}

static void DetailedCpu(const ChromeStatsPopupLayout& l, DesktopRect b,
                        const DesktopDetailedStats& stats, uint32_t first,
                        int32_t mx, int32_t my, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const auto& p = s.P();
    const int caption = s.Line(CF::Small), row = l.rowHeight;
    dl.Text(CF::Small, b.x, b.y, "Per-core usage", p.mutedText, b.w);
    const int gutter = Px(s, 16), column = (b.w - gutter) / 2;
    for (uint32_t i = 0; i < l.coreRows * 2 && 2 * first + i < stats.coreCount; ++i) {
        const unsigned core = 2 * first + i;
        const int x = b.x + int(i % 2) * (column + gutter);
        const int y = b.y + caption + int(i / 2) * row;
        char label[20] = "CPU ", value[8]{};
        DesktopNumber(label + 4, core);
        const uint8_t percent = stats.cpuMeasured ? stats.cores[core] : DetailedNoPercent;
        if (!stats.cpuMeasured) CopyText(value, "—", sizeof(value));
        else DetailedPercent(value, percent);
        DetailedValue(dl, s, x, y, column, label, value);
        const int height = Px(s, 2);
        DetailedUsageBar(dl, s, {x, y + row - height, column, height}, percent, percent > 90);
    }
    int y = b.y + caption + int(l.coreRows) * row;
    if (!stats.coreCount)
        dl.Text(CF::Label, b.x, b.y + caption, "Sampling CPU...", p.secondaryText, b.w);
    if (l.next.w) {
        char range[24] = "CPU ";
        DesktopNumber(range + 4, 2 * first);
        unsigned used = 4; while (range[used]) ++used;
        range[used++] = '-';
        const unsigned end = 2 * (first + l.coreRows);
        DesktopNumber(range + used, (end < stats.coreCount ? end : stats.coreCount) - 1);
        dl.Text(CF::Small, b.x, l.next.y + (l.next.h - caption) / 2, range, p.secondaryText,
                l.previous.x - b.x);
        DetailedStatsButton(dl, s, l.previous, ChromeGlyph::ChevronUp, first != 0, mx, my);
        DetailedStatsButton(dl, s, l.next, ChromeGlyph::ChevronDown, end < stats.coreCount, mx, my);
        y += Px(s, 28);
    }
    y += Px(s, FlyoutGap);
    DetailedTasks(dl, s, b, y, row, stats, l.taskRows, false);
}

static void DetailedMemoryBar(ChromeDisplayList& dl, const ChromeStyle& s, DesktopRect bounds,
                              const DesktopDetailedStats& stats)
{
    if (!stats.memoryMeasured || stats.total < 4096) return;
    const auto& p = s.P();
    const auto regions = DesktopMemoryUsageRegions(stats);
    const uint64_t warningFree = stats.total / 10 + (stats.total % 10 != 0);
    const uint64_t accentFree = stats.total / 5;
    const uint32_t usedColor = regions.available < warningFree ? p.hot :
                               regions.available > accentFree ? p.accent : p.secondaryText;
    const struct Segment { const char* name; uint64_t bytes; uint32_t color; } segments[] = {
        {"Other in use", regions.other, usedColor}, {"Cache retained", regions.cache, p.mutedText},
        {"Tracked kernel", regions.kernel, p.text}, {"Available", regions.available, p.ok},
    };
    // PMM values are page counts converted to bytes. Scaling pages keeps
    // the multiplication in range even at the maximum physical screen width.
    const uint64_t pages = stats.total / 4096;
    uint64_t cumulative = 0;
    int offset = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto& segment = segments[i];
        cumulative += segment.bytes;
        const int end = int(uint64_t(bounds.w) * (cumulative / 4096) / pages);
        if (end > offset)
            dl.Fill(bounds.x + offset, bounds.y, end - offset, Px(s, 3), 0xff000000u | segment.color);
        offset = end;
        const int column = bounds.w / 2;
        const int x = bounds.x + int(i % 2) * column;
        const int legendY = bounds.y + Px(s, 8) + int(i / 2) * s.Line(CF::Small);
        const int dot = Px(s, 5);
        dl.Fill(x, legendY + (s.Line(CF::Small) - dot) / 2, dot, dot, 0xff000000u | segment.color);
        dl.Text(CF::Small, x + dot + Px(s, 4), legendY, segment.name, p.secondaryText,
                column - dot - Px(s, 8));
    }
}

static void DetailedMemory(DesktopRect b, int rowHeight, const DesktopDetailedStats& stats,
                           const ChromeStyle& s, ChromeDisplayList& dl)
{
    dl.Text(CF::Small, b.x, b.y, "Memory", s.P().mutedText, b.w);
    int y = b.y + s.Line(CF::Small);
    const auto value = [&](const char* label, uint64_t bytes) {
        char text[24] = "Unknown";
        if (stats.memoryMeasured) StorageSize(text, bytes, true);
        DetailedValue(dl, s, b.x, y, b.w, label, text);
        y += rowHeight;
    };
    value("Total RAM", stats.total);
    value("In use", stats.used);
    value("Available", stats.available);
    DetailedMemoryBar(dl, s, {b.x, y, b.w, 0}, stats);
    y += Px(s, 8) + 2 * s.Line(CF::Small);
    value("Page cache", stats.cached);
    value("Tracked kernel", stats.kernel);
    if (stats.gpuMeasured) value("Tracked GPU RAM", stats.gpu);
    else {
        DetailedValue(dl, s, b.x, y, b.w, "Tracked GPU RAM", "Unknown");
        y += rowHeight;
    }
    DetailedValue(dl, s, b.x, y, b.w, "Swap", "Not configured");
}

static void CompactCpuMemory(const ChromeStatsPopupLayout& l, DesktopRect b, const DesktopDetailedStats& stats,
                             const ChromeStyle& s, ChromeDisplayList& dl)
{
    const int row = l.rowHeight, height = Px(s, 2);
    const uint8_t cpu = stats.cpuMeasured ? stats.cpuPercent : DetailedNoPercent;
    char cpuText[8]{};
    DetailedPercent(cpuText, cpu);
    DetailedValue(dl, s, b.x, b.y, b.w, "CPU", cpuText);
    DetailedUsageBar(dl, s, {b.x, b.y + row - height, b.w, height}, cpu, cpu > 90);

    char ramText[56] = "Unknown";
    if (stats.memoryMeasured && stats.total >= 4096) {
        const uint64_t used = stats.used < stats.total ? stats.used : stats.total;
        StorageSize(ramText, used, true);
        unsigned n = 0; while (ramText[n]) ++n;
        CopyText(ramText + n, " of ", sizeof(ramText) - n);
        StorageSize(ramText + n + 4, stats.total, true);
        const auto percent = unsigned((used / 4096) * 100 / (stats.total / 4096));
        const uint64_t warningFree = stats.total / 10 + (stats.total % 10 != 0);
        DetailedUsageBar(dl, s, {b.x, b.y + 2 * row - height, b.w, height},
                         percent, stats.total - used < warningFree);
    }
    DetailedValue(dl, s, b.x, b.y + row, b.w, "Memory in use", ramText);
    DetailedTasks(dl, s, b, b.y + 2 * row + Px(s, FlyoutGap), row, stats, l.taskRows, true);
}

static void DetailedCadence(const ChromeStatsPopupLayout& l, bool app, const DesktopIntervals<>* history,
                            uint64_t tick, const ChromeStyle& s, ChromeDisplayList& dl)
{
    const auto& b = l.body;
    const auto& p = s.P();
    const int caption = s.Line(CF::Small), gap = Px(s, FlyoutGap);
    dl.Text(CF::Small, b.x, b.y, "Solid p80 " BROOK_CHROME_DOT " cap max " BROOK_CHROME_DOT " top mark clipped", p.mutedText, b.w);
    const int chartH = b.h - 2 * caption - 2 * gap - 3 * l.rowHeight;
    const auto plot = GraphBox(dl, s, {b.x, b.y + caption + gap, b.w, chartH});
    const auto summary = history ? history->bins.Read(tick) : DesktopFrameBins::Summary{};
    if (summary.count) {
        const uint32_t scale = summary.Scale();
        const int budget = int(uint64_t(plot.h) * 167 / (uint64_t(scale) * 10));
        dl.Fill(plot.x, plot.y + plot.h - (budget ? budget : 1), plot.w, 1, HairlineColor(s, p.launcher));
        CadenceBars(dl, s, plot, *history, tick, scale, app ? p.accent : p.ok, 2);
    } else {
        dl.Text(CF::Label, plot.x + Px(s, 6), plot.y + Px(s, 6), "No recent frames", p.secondaryText,
                plot.w - Px(s, 12));
    }
    const int foot = b.y + caption + gap + chartH;
    constexpr char oldest[] = "10 s ago", newest[] = "Now", legend[] = "16.7 ms budget";
    const int leftW = s.TextWidth(oldest, CF::Small), rightW = s.TextWidth(newest, CF::Small);
    const int legendW = s.TextWidth(legend, CF::Small);
    const int legendX = b.x + (b.w - legendW) / 2;
    if (legendX >= b.x + leftW + gap && legendX + legendW + gap <= b.x + b.w - rightW) {
        dl.Text(CF::Small, b.x, foot, oldest, p.mutedText);
        dl.Text(CF::Small, legendX, foot, legend, p.mutedText);
        dl.Text(CF::Small, b.x + b.w - rightW, foot, newest, p.mutedText);
    } else {
        dl.Text(CF::Small, b.x, foot, "Last 10 s " BROOK_CHROME_DOT " 16.7 ms budget", p.mutedText, b.w);
    }
    int y = foot + caption + gap;
    const auto value = [&](const char* label, uint32_t ms) {
        char text[24] = "Unknown";
        if (summary.count) {
            DesktopNumber(text, ms);
            unsigned len = 0; while (text[len]) ++len;
            CopyText(text + len, " ms", sizeof(text) - len);
        }
        DetailedValue(dl, s, b.x, y, b.w, label, text);
        y += l.rowHeight;
    };
    value("p80", summary.p80);
    value("p95", summary.p95);
    value("Max", summary.max);
}

void ChromeBuildStatsPopup(const ChromeStatsPopupLayout& l, DesktopStatsPanel panel, const DesktopDetailedStats& stats,
                           uint32_t first, const DesktopIntervals<>* history, uint64_t tick, bool pinned,
                           int32_t mx, int32_t my, const ChromeStyle& s, ChromeDisplayList& dl)
{
    if (l.panel.w <= 0 || panel == DesktopStatsPanel::None) return;
    const bool system = panel == DesktopStatsPanel::CpuMemory;
    const bool app = panel == DesktopStatsPanel::App;
    const char* title = system ? "CPU and memory" : app ? "App frames" : "Compositor";
    const auto glyph = system ? ChromeGlyph::Bolt : ChromeGlyph::Play;
    const int x = l.body.x, y = l.panel.y + Px(s, FlyoutPad);
    PanelFrame(dl, s, l.panel);
    PanelHeader(dl, s, x, y, l.pin.x - x - Px(s, 8), glyph, title, nullptr, 0);
    PopupPin(dl, s, l.pin, pinned, mx, my);
    if (!l.body.h) return;
    if (!system) {
        DetailedCadence(l, app, history, tick, s, dl);
        return;
    }
    const int top = l.body.y - l.contentOffset, gap = Px(s, FlyoutGap), divider = Px(s, 1);
    if (l.scrollLimit) dl.Clip(l.body);
    if (l.expanded) {
        DetailedCpu(l, {l.body.x, top, l.body.w, l.cpuHeight}, stats, first, mx, my, s, dl);
        const int split = top + l.cpuHeight + gap;
        dl.Fill(l.body.x, split, l.body.w, divider, HairlineColor(s, s.P().launcher));
        DetailedMemory({l.body.x, split + divider + gap, l.body.w, 0}, l.rowHeight, stats, s, dl);
    } else {
        CompactCpuMemory(l, {l.body.x, top, l.body.w, l.body.h}, stats, s, dl);
    }
    if (l.scrollLimit) dl.Unclip();
    const auto& toggle = l.modeToggle;
    const auto& p = s.P();
    dl.MaterialRect(toggle, toggle.contains(mx, my) ? s.MaterialColor(p.taskHover) : WellColor(s, p.launcher),
                    Px(s, 6));
    const char* action = l.expanded ? "Less" : "Details";
    dl.Text(CF::Label, toggle.x + (toggle.w - s.TextWidth(action, CF::Label)) / 2,
            toggle.y + (toggle.h - s.Line(CF::Label)) / 2, action, p.text);
    if (l.scrollLimit) {
        DetailedStatsButton(dl, s, l.scrollUp, ChromeGlyph::ChevronUp, l.contentOffset > 0, mx, my);
        DetailedStatsButton(dl, s, l.scrollDown, ChromeGlyph::ChevronDown,
                            l.contentOffset < l.scrollLimit, mx, my);
    }
}

ChromeCalendarLayout ChromeCalendarLayoutFor(const ChromeStyle& s, DesktopRect anchor, int screenW,
                                             int taskbarY, bool valid, bool keepPinReachable)
{
    ChromeCalendarLayout out{};
    const int pad = Px(s, FlyoutPad), gap = Px(s, FlyoutGap), margin = Px(s, 8);
    const int maxW = screenW - 2 * margin, maxH = taskbarY - 2 * margin;
    const int w = maxW < Px(s, 304) ? maxW : Px(s, 304);
    const int headerH = PanelHeaderHeight(s);
    if (!anchor.w || w < Px(s, 124) || maxH < 2 * pad + headerH) return out;
    const int bodyWidth = w - 2 * pad;
    const int caption = s.Line(CF::Small), nav = Px(s, 26);
    const int top = 2 * pad + headerH + gap;
    const int fixed = top + nav + gap + caption;
    int row = (maxH - fixed) / 6;
    if (row > Px(s, 30)) row = Px(s, 30);
    const bool grid = valid && w >= Px(s, 180) && row >= s.Line(CF::Label) + Px(s, 3);
    const bool noClock = !valid && maxH >= top + s.Line(CF::Label);
    if (!grid && !noClock && !keepPinReachable) return out;
    const int h = grid ? fixed + 6 * row : noClock ? top + s.Line(CF::Label) : 2 * pad + headerH;
    out.panel = TaskbarTooltipBox(anchor, w, h, taskbarY, margin, screenW, margin);
    const auto& p = out.panel;
    out.pin = ChromeTrayFlyoutPinRect(s, p);
    const int x = p.x + pad, bodyY = p.y + pad + headerH + gap;
    if (noClock) out.unavailable = {x, bodyY, bodyWidth, s.Line(CF::Label)};
    if (!grid) return out;
    out.next = {p.x + p.w - pad - nav, bodyY, nav, nav};
    out.previous = {out.next.x - nav - Px(s, 4), bodyY, nav, nav};
    out.monthTitle = {x, bodyY, out.previous.x - x - Px(s, 4), nav};
    out.grid = {x, bodyY + nav + gap, bodyWidth, caption + 6 * row};
    out.rowHeight = row;
    return out;
}

void ChromeBuildCalendar(const ChromeCalendarLayout& l, CalendarMonth shown, CalendarDate today, bool pinned,
                         int32_t mx, int32_t my, const ChromeStyle& s, ChromeDisplayList& dl)
{
    if (l.panel.w <= 0) return;
    const auto& p = s.P();
    const int pad = Px(s, FlyoutPad), x = l.panel.x + pad;
    PanelFrame(dl, s, l.panel);
    PanelHeader(dl, s, x, l.panel.y + pad, l.pin.x - x - Px(s, 4), ChromeGlyph::Grid, "Calendar", nullptr, 0);
    PopupPin(dl, s, l.pin, pinned, mx, my);
    if (l.unavailable.w > 0)
        ChromeElidedText(dl, s, CF::Label, l.unavailable.x, l.unavailable.y,
                         "Date and time unknown", p.secondaryText, l.unavailable.w);
    const auto month = CalendarMonthGrid(shown, today);
    if (!l.rowHeight || !month.days) return;

    char heading[24]{};
    const char* name = CalendarMonths[shown.month - 1];
    unsigned end = 0;
    for (; name[end]; ++end) heading[end] = name[end];
    heading[end++] = ' ';
    DesktopNumber(heading + end, shown.year);
    ChromeElidedText(dl, s, CF::Strong, l.monthTitle.x,
                     l.monthTitle.y + (l.monthTitle.h - s.Line(CF::Strong)) / 2, heading, p.text, l.monthTitle.w);
    const auto centered = [&](DesktopRect r, CF font, const char* str, uint32_t ink) {
        dl.Text(font, r.x + (r.w - s.TextWidth(str, font)) / 2, r.y + (r.h - s.Line(font)) / 2, str, ink, r.w);
    };
    const auto arrow = [&](DesktopRect r, int direction, const char* label) {
        const bool enabled = !(CalendarStepMonth(shown, direction) == shown);
        dl.MaterialRect(r, enabled && r.contains(mx, my) ? s.MaterialColor(p.taskHover) : WellColor(s, p.launcher),
                        Px(s, 6));
        centered(r, CF::Strong, label, enabled ? p.text : p.mutedText);
    };
    arrow(l.previous, -1, "<");
    arrow(l.next, 1, ">");

    const auto column = [&](unsigned col, int y, int h) {
        const int offset = l.grid.w * int(col) / 7;
        return DesktopRect{l.grid.x + offset, y, l.grid.w * int(col + 1) / 7 - offset, h};
    };
    const int caption = s.Line(CF::Small);
    for (unsigned i = 0; i < 7; ++i) {
        const auto cell = column(i, l.grid.y, caption);
        const auto* day = CalendarWeekdays[i];
        const char narrow[] = {day[0], day[1], 0};
        centered(cell, CF::Small, s.TextWidth(day, CF::Small) + Px(s, 3) <= cell.w ? day : narrow, p.mutedText);
    }
    for (unsigned day = 1; day <= month.days; ++day) {
        const unsigned pos = month.first + day - 1;
        const int top = l.grid.y + caption + int(pos / 7) * l.rowHeight;
        const auto cell = column(pos % 7, top, l.rowHeight);
        const bool highlight = day == month.highlighted;
        if (highlight) {
            const int size = cell.w < cell.h ? cell.w : cell.h;
            const int inset = Px(s, 2), dot = size - 2 * inset;
            dl.MaterialRect({cell.x + (cell.w - dot) / 2, cell.y + (cell.h - dot) / 2, dot, dot},
                            0xff000000u | p.accent, dot / 2);
        }
        char number[11];
        DesktopNumber(number, day);
        centered(cell, highlight ? CF::Strong : CF::Label, number, highlight ? p.onAccent : p.text);
    }
}

static char* BuildInfoNumber(char* out, uint64_t value)
{
    char reversed[20];
    unsigned digits = 0;
    do {
        reversed[digits++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (digits) *out++ = reversed[--digits];
    *out = 0;
    return out;
}

template<class Field> static void BuildInfoFields(const DesktopBuildInfo& info, Field emit)
{
    char generation[21]{}, uptime[32]{};
    if (info.generation) BuildInfoNumber(generation, info.generation);
    char* clock = uptime;
    const uint64_t seconds = info.uptimeSeconds, days = seconds / 86400;
    if (days) {
        clock = BuildInfoNumber(clock, days);
        *clock++ = 'd';
        *clock++ = ' ';
    }
    TwoDigits(clock, unsigned(seconds / 3600 % 24));
    clock[2] = ':';
    TwoDigits(clock + 3, unsigned(seconds / 60 % 60));
    clock[5] = ':';
    TwoDigits(clock + 6, unsigned(seconds % 60));
    clock[8] = 0;
    const auto unknown = [](const char* value) { return value[0] ? value : "Unknown"; };
    emit("Payload / build ID", unknown(info.id));
    emit(info.kernelDirty ? "Kernel Git commit (dirty)" : "Kernel Git commit", unknown(info.kernelCommit));
    emit(info.initrd.dirty ? "Initrd assembly (dirty)" : "Initrd assembly commit", unknown(info.initrd.assemblyCommit));
    char assembled[32]{};
    CopyText(assembled, info.initrd.assembledUtc, sizeof(assembled));
    if (assembled[0] && info.initrd.timestampSource == BuildTimestampSource::SourceDateEpoch) {
        unsigned n = 0;
        while (assembled[n]) ++n;
        CopyText(assembled + n, " (supplied)", sizeof(assembled) - n);
    }
    emit("Assembly time (UTC)", unknown(assembled));
    emit("Boot generation", unknown(generation));
    emit("Uptime", uptime);
}

template<class Emit> static void BuildCatalogRows(const DesktopBuildCatalog& catalog, Emit emit)
{
    using Catalog = DesktopBuildCatalog;
    if (!catalog.supported) return;
    if (catalog.page == Catalog::Page::Confirm) {
        emit(catalog.approving ? "Approve this build?" :
             catalog.accepting ? "Accept this build?" : "Switch boot generation?", CF::Strong);
        emit(catalog.target, CF::Mono);
        emit(catalog.approving ? "Prefer this build during fallback." :
             catalog.accepting ? "This build becomes eligible for fallback." :
                                "Brook saves the selection and restarts.", CF::Small);
        emit("Enter on this device to confirm. Esc to cancel.", CF::Small);
        return;
    }

    if (catalog.page == Catalog::Page::List) {
        emit("Boot generations", CF::Strong);
        emit("[Back to build]", CF::Small);
        for (unsigned i = 0; i < catalog.count && i < Catalog::Limit; ++i) {
            const auto& row = catalog.rows[i];
            char label[BuildIdCapacity]{};
            const char* prefix = row.running ? "Running: " : row.selected ? "Next boot: " :
                                 row.approved ? "Approved: " : row.verified ? "Verified: " : "Trial: ";
            CopyText(label, prefix, sizeof(label));
            unsigned length = 0;
            while (label[length]) ++length;
            CopyText(label + length, row.name, sizeof(label) - length);
            emit(label, CF::Mono);
        }
        if (catalog.message[0]) emit(catalog.message, CF::Small);
        return;
    }

    const char* state = "";
    switch (catalog.state) {
    case Catalog::State::Loading: state = "Reading boot catalog..."; break;
    case Catalog::State::Unavailable: state = "Boot catalog unavailable"; break;
    case Catalog::State::Trial: state = "Build status: trial"; break;
    case Catalog::State::Confirmed: state = "Build status: confirmed"; break;
    case Catalog::State::Previous: state = "Running a previous build"; break;
    case Catalog::State::Saving: state = "Saving boot selection..."; break;
    }
    emit(state, CF::Small);
    if (catalog.canAccept || catalog.canApprove || catalog.canSwitch)
        emit(catalog.canAccept ? "[Accept this build]" :
             catalog.canApprove ? "[Approve this build]" : "[Boot generations]", CF::Small);
    if (catalog.approvedDate[0]) {
        char label[32] = "Approved ";
        CopyText(label + 9, catalog.approvedDate, sizeof(label) - 9);
        emit(label, CF::Small);
    }
    if (catalog.message[0]) emit(catalog.message, CF::Small);
}

template<class Emit> static void BuildFeatureRows(const DesktopBuildFeatures& view, unsigned columns, Emit emit)
{
    if (!view.shown) return;
    if (view.archive.open) {
        emit("Feature history", CF::Strong);
        emit("[Back to features]", CF::Small);
        emit(view.archive.Older() ? "[Older trial]" : "Older trial unavailable", CF::Small);
        emit(view.archive.Newer() ? "[Newer trial]" : "Newer trial unavailable", CF::Small);
        for (const char* part = view.archive.text; *part && columns;) {
            char row[BuildIdCapacity]{};
            unsigned used = 0;
            while (*part && *part != '\n' && used < columns && used + 1 < sizeof(row))
                row[used++] = *part++;
            if (*part == '\n') ++part;
            emit(row, CF::Mono);
        }
        return;
    }
    emit("Features", CF::Strong);
    emit(view.state, CF::Small);
    emit(view.history, CF::Small);
    if (view.editing) {
        char editing[DesktopBuildFeatures::NameSize];
        CopyText(editing, view.editingName, sizeof(editing));
        emit(editing, CF::Small);
        const char* value = view.proposed;
        if (!*value) emit("(empty)", CF::Mono);
        while (*value && columns) {
            char row[BuildIdCapacity]{};
            unsigned n = 0;
            while (n < columns && n+1 < sizeof(row) && *value) row[n++] = *value++;
            emit(row, CF::Mono);
        }
        emit("Enter to confirm. Esc to cancel.", CF::Small);
        return;
    }
    emit("[Feature history]", CF::Small);
    const unsigned rows = view.rowCount < DesktopBuildFeatures::RowCapacity ?
        view.rowCount : DesktopBuildFeatures::RowCapacity;
    for (unsigned i = 0; i < rows; ++i) {
        const auto& value = view.values[i];
        if (!value.available || !value.name[0]) continue;
        char name[DesktopBuildFeatures::NameSize];
        CopyText(name, value.name, sizeof(name));
        emit(name, CF::Small);
        char row[BuildIdCapacity];
        char text[sizeof(value.text)];
        CopyText(text, value.text, sizeof(text));
        const char* display = value.present ? text :
            value.runtime ? "Live value unavailable" : "Image default";
        unsigned len = 0;
        while (*display && len < sizeof(row) - 24) row[len++] = *display++;
        if (!len) row[len++] = '-';
        if (value.truncated || *display) { row[len++] = '.'; row[len++] = '.'; row[len++] = '.'; }
        CopyText(row + len, value.editable ? "  [Edit]" : "",
                 sizeof(row) - len);
        emit(row, CF::Mono);
    }
}

template<class Emit> static void BuildNotesRows(const char* notes, unsigned columns, Emit emit)
{
    if (!notes || columns < 3) return;
    bool title = true;
    while (*notes) {
        const char* end = notes;
        while (*end && *end != '\n') ++end;
        const char* part = notes;
        notes = *end ? end + 1 : end;
        while (part < end && *part == ' ') ++part;
        while (end > part && end[-1] == ' ') --end;
        if (part == end) continue;
        if (title) {
            // Treat a Markdown heading as the title, with plain text accepted.
            const char* heading = part;
            while (heading < end && *heading == '#') ++heading;
            if (heading > part && heading < end && *heading == ' ') part = heading + 1;
            emit("What's in this build", CF::Small);
        } else if (end - part >= 2 && part[1] == ' ' &&
                   (*part == '-' || *part == '+' || *part == '*')) {
            part += 2;
        }
        bool first = true;
        while (part < end) {
            while (part < end && *part == ' ') ++part;
            if (part == end) break;
            char row[BuildIdCapacity];
            unsigned used = 0, word = 0;
            const char* afterWord = nullptr;
            const unsigned limit = columns < sizeof(row) ? columns : sizeof(row) - 1;
            if (!title) { row[used++] = first ? '-' : ' '; row[used++] = ' '; }
            while (part < end && used < limit) {
                const auto ch = static_cast<unsigned char>(*part++);
                if (ch == ' ') { word = used; afterWord = part; }
                row[used++] = ch >= 32 && ch <= 126 ? char(ch) : '?';
                // The chrome font has a small fixed glyph set. Replace one
                // unsupported UTF-8 code point with one glyph.
                if (ch >= 0xc0)
                    while (part < end && (static_cast<unsigned char>(*part) & 0xc0) == 0x80) ++part;
            }
            if (part < end && *part != ' ' && afterWord) { used = word; part = afterWord; }
            while (used && row[used - 1] == ' ') --used;
            row[used] = 0;
            emit(row, CF::Mono);
            first = false;
        }
        title = false;
    }
}

ChromeBuildPopupLayout ChromeBuildPopupLayoutFor(const ChromeStyle& s, DesktopRect anchor, int screenW,
                                                 int taskbarY, const DesktopBuildInfo& info, bool keepPinReachable,
                                                 const char* notes)
{
    ChromeBuildPopupLayout out{};
    const int pad = Px(s, FlyoutPad), margin = Px(s, 8), footer = Px(s, 28);
    const int w = screenW - 2 * margin < Px(s, 408) ? screenW - 2 * margin : Px(s, 408);
    const int header = 2 * pad + PanelHeaderHeight(s) + Px(s, FlyoutGap);
    const int available = taskbarY - 2 * margin - header;
    if (!anchor.w || w < Px(s, 156)) return out;
    // The shell's mono atlas uses one advance for every printable ASCII glyph.
    const int mono = s.TextWidth("0", CF::Mono);
    out.columns = uint32_t((w - 2 * pad) / (mono > 0 ? mono : 1));
    if (!out.columns) return {};
    const int caption = s.Line(CF::Small), valueLine = s.Line(CF::Mono);
    out.rowHeight = (caption > valueLine ? caption : valueLine) + Px(s, 4);
    BuildCatalogRows(info.catalog, [&](const char*, CF) { ++out.totalRows; });
    const bool catalogPage = info.catalog.page != DesktopBuildCatalog::Page::Summary;
    bool hasNotes = info.catalog.supported || info.features.shown;
    if (!catalogPage) {
        BuildInfoFields(info, [&](const char*, const char* value) {
            unsigned count = 0;
            while (value[count]) ++count;
            out.totalRows += 1 + (count + out.columns - 1) / out.columns;
        });
        BuildFeatureRows(info.features, out.columns, [&](const char*, CF) { ++out.totalRows; });
        BuildNotesRows(notes, out.columns, [&](const char*, CF) {
            ++out.totalRows;
            hasNotes = true;
        });
    }
    // Keep a note page below the shell's fixed text budget on tall outputs.
    constexpr unsigned kMaxNotesPageRows = 24;
    const bool paged = available < int(out.totalRows) * out.rowHeight ||
                       (hasNotes && out.totalRows > kMaxNotesPageRows);
    const int fit = (available - (paged ? footer : 0)) / out.rowHeight;
    if (fit < 1) {
        if (keepPinReachable && available >= 0) {
            out.panel = TaskbarTooltipBox(anchor, w, header, taskbarY, margin, screenW, margin);
            out.pin = ChromeTrayFlyoutPinRect(s, out.panel);
        }
        return out;
    }
    out.pageRows = unsigned(fit) < out.totalRows ? unsigned(fit) : out.totalRows;
    if (hasNotes && out.pageRows > kMaxNotesPageRows) out.pageRows = kMaxNotesPageRows;
    const int h = header + int(out.pageRows) * out.rowHeight + (paged ? footer : 0);
    out.panel = TaskbarTooltipBox(anchor, w, h, taskbarY, margin, screenW, margin);
    const auto& p = out.panel;
    out.pin = ChromeTrayFlyoutPinRect(s, p);
    out.body = {p.x + pad, p.y + header - pad, p.w - 2 * pad, int(out.pageRows) * out.rowHeight};
    if (paged) {
        const int button = Px(s, 24), top = out.body.y + out.body.h + Px(s, 2);
        out.next = {p.x + p.w - pad - button, top, button, button};
        out.previous = {out.next.x - button - Px(s, 4), top, button, button};
    }
    return out;
}

void ChromeBuildBuildPopup(const ChromeBuildPopupLayout& l, const DesktopBuildInfo& info, uint32_t first,
                           bool pinned, int32_t mx, int32_t my, const ChromeStyle& s, ChromeDisplayList& dl,
                           const char* notes)
{
    if (l.panel.w <= 0) return;
    const int pad = Px(s, FlyoutPad), x = l.panel.x + pad;
    const auto& p = s.P();
    PanelFrame(dl, s, l.panel);
    char title[BuildIdCapacity]{};
    DesktopBuildPopupTitle(info, title);
    PanelHeader(dl, s, x, l.panel.y + pad, l.pin.x - x - Px(s, 8), ChromeGlyph::Doc,
                info.catalog.page == DesktopBuildCatalog::Page::List ? "Boot generations" : title, nullptr, 0);
    PopupPin(dl, s, l.pin, pinned, mx, my);
    if (!l.pageRows) return;
    first = DesktopDiskPageFirst(first, l.totalRows, l.pageRows);
    uint32_t row = 0;
    const auto line = [&](const char* text, CF font, uint32_t color) {
        const uint32_t at = row++;
        if (at < first || at - first >= l.pageRows) return;
        const int y = l.body.y + int(at - first) * l.rowHeight;
        ChromeElidedText(dl, s, font, x, y, text, color, l.body.w);
    };
    BuildCatalogRows(info.catalog, [&](const char* text, CF font) {
        line(text, font, font == CF::Small ? p.mutedText : p.text);
    });
    if (info.catalog.page == DesktopBuildCatalog::Page::Summary) {
        BuildFeatureRows(info.features, l.columns, [&](const char* text, CF font) {
            line(text, font, font == CF::Small ? p.mutedText : p.text);
        });
        BuildNotesRows(notes, l.columns, [&](const char* text, CF font) {
            line(text, font, font == CF::Small ? p.mutedText : p.text);
        });
        BuildInfoFields(info, [&](const char* label, const char* value) {
            line(label, CF::Small, p.mutedText);
            while (*value) {
                char text[BuildIdCapacity];
                unsigned n = 0;
                while (n < l.columns && value[n] && n + 1 < sizeof(text)) { text[n] = value[n]; ++n; }
                text[n] = 0;
                line(text, CF::Mono, p.text);
                value += n;
            }
        });
    }
    if (l.next.w) {
        const auto button = [&](DesktopRect r, ChromeGlyph glyph, bool enabled) {
            if (enabled && r.contains(mx, my)) ChromeMaterialRect(dl, s, r, p.taskHover);
            const int size = Px(s, 16);
            dl.Glyph(glyph, r.x + (r.w - size) / 2, r.y + (r.h - size) / 2, enabled ? p.text : p.mutedText);
        };
        button(l.previous, ChromeGlyph::ChevronUp, first != 0);
        button(l.next, ChromeGlyph::ChevronDown, first + l.pageRows < l.totalRows);
    }
}

void ChromeBuildNoticeStack(const ChromeTrayState& tray, const DesktopRect* rects, DesktopRect bounds,
                            int32_t mx, int32_t my, const ChromeStyle& s, ChromeDisplayList& list)
{
    if (tray.noticeCount > 1) PanelFrame(list, s, bounds);
    for (uint32_t i = 0; i < tray.noticeCount && i < NoticeStackLimit; ++i) {
        const auto& card = tray.notices[i];
        ChromeBuildNotice(card.content, rects[i], mx, my, s, list, card.severity);
    }
}

void ChromeBuildNoticeHistory(const ChromeTrayState& tray, DesktopRect rect, int32_t mx, int32_t my,
                              const ChromeStyle& s, ChromeDisplayList& list)
{
    const auto& palette = s.P();
    PanelFrame(list, s, rect);
    const auto close = ChromeNoticeCloseRect(s, rect);
    if (close.contains(mx, my)) list.MaterialRect(close, s.MaterialColor(palette.taskHover), s.M(6));
    list.Glyph(ChromeGlyph::Close, close.x+(close.w-s.M(16))/2, close.y+(close.h-s.M(16))/2, palette.taskText);
    const int x=rect.x+s.M(16), textWidth=rect.w-s.M(32);
    ChromeElidedText(list, s, CF::Strong, x, rect.y+s.M(14), "Notifications", palette.text, textWidth);
    if (!tray.historyCount) {
        ChromeElidedText(list, s, CF::Label, x, rect.y+s.M(50), "No recent notifications", palette.mutedText, textWidth);
        return;
    }
    for (uint32_t i=0; i<tray.historyCount && i<NoticeHistoryLimit; ++i) {
        const int y=rect.y+s.M(44)+int(i)*s.M(40);
        if (y+int(s.M(40))>rect.y+rect.h) break;
        const auto& item=tray.history[i];
        ChromeElidedText(list, s, CF::Strong, x, y, item.title, palette.text, textWidth);
        ChromeElidedText(list, s, CF::Small, x, y+s.M(19), item.app, palette.mutedText, textWidth);
    }
}

} // namespace brook
