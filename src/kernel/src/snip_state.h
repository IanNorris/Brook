#pragma once
// Screenshot overlay ("snip") state: pure, freestanding logic the compositor
// feeds with pointer and key events while the overlay is open, plus the
// timing of its flash, fade and toast. The kernel runtime (snip.cpp) owns the
// frozen frame, drawing and saving; host tests drive this header directly.
//
// Coordinates are desktop pixels. The frozen frame covers the whole desktop;
// a region selection stays on the head where its drag started (v1).
#include <stdint.h>
#include "desktop_metrics.h"

namespace brook {

enum class SnipMode : uint8_t { Region, Window, Full };
enum class SnipButton : uint8_t { None, Region, Window, Full, Close };

// What the caller does after an event.
enum class SnipAction : uint8_t {
    None,    // nothing, or a redraw (see SnipResult::redraw)
    Capture, // crop SnipResult::rect from the frozen frame and save it
    Cancel,  // close the overlay without saving
};
struct SnipResult {
    SnipAction action = SnipAction::None;
    DesktopRect rect{};
    bool redraw = false;
};

// One capturable surface under the pointer: a window frame (title bar
// included), a flyout, the taskbar or a popup. Front to back.
struct SnipTarget {
    DesktopRect rect;
    uint64_t identity;
};

// The toolbar's hit rectangles, laid out by the chrome builder
// (ChromeSnipToolbarLayoutFor) so hit testing matches what is drawn.
struct SnipToolbarHits {
    DesktopRect pill{};
    DesktopRect buttons[4]{}; // Region, Window, Full, Close
};

inline DesktopRect SnipIntersect(const DesktopRect& a, const DesktopRect& b) {
    const int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
    const int64_t ax1 = int64_t(a.x) + a.w, bx1 = int64_t(b.x) + b.w;
    const int64_t ay1 = int64_t(a.y) + a.h, by1 = int64_t(b.y) + b.h;
    const int64_t x1 = ax1 < bx1 ? ax1 : bx1, y1 = ay1 < by1 ? ay1 : by1;
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, int(x1 - x0), int(y1 - y0)};
}
inline bool SnipRectEmpty(const DesktopRect& r) { return r.w <= 0 || r.h <= 0; }
inline bool SnipRectEqual(const DesktopRect& a, const DesktopRect& b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

class SnipSession {
public:
    static constexpr uint32_t MaxTargets = 48, MaxHeads = 4;
    // A press moving less than this (either axis) stays a click.
    static constexpr int DragSlop = 4;
    static constexpr uint64_t DoubleClickMs = 400;
    // Set 1 make codes.
    static constexpr uint8_t ScEscape = 0x01, ScEnter = 0x1C, ScR = 0x13, ScW = 0x11, ScF = 0x21;

    // Opens over a frame of screen (the desktop) with the given heads (empty:
    // one head, the screen). Region mode, no selection.
    void Begin(const DesktopRect& screen, const DesktopRect* heads, uint32_t headCount, int32_t mx, int32_t my) {
        *this = SnipSession{};
        m_open = true;
        m_screen = screen;
        for (uint32_t i = 0; i < headCount && m_headCount < MaxHeads; ++i)
            if (!SnipRectEmpty(heads[i])) m_heads[m_headCount++] = heads[i];
        if (!m_headCount) m_heads[m_headCount++] = screen;
        m_mx = mx; m_my = my;
    }
    void End() { m_open = false; m_dragging = m_pressed = false; }
    bool Open() const { return m_open; }

    void SetTargets(const SnipTarget* targets, uint32_t count) {
        m_targetCount = 0;
        for (uint32_t i = 0; i < count && m_targetCount < MaxTargets; ++i)
            if (!SnipRectEmpty(targets[i].rect)) m_targets[m_targetCount++] = targets[i];
        UpdateHover();
    }
    void SetToolbar(const SnipToolbarHits& hits) { m_toolbar = hits; m_toolbarHover = ButtonAt(m_mx, m_my); }

    SnipMode Mode() const { return m_mode; }
    int32_t PointerX() const { return m_mx; }
    int32_t PointerY() const { return m_my; }
    bool Dragging() const { return m_dragging; }
    // The live region (Region mode, while dragging); empty otherwise.
    DesktopRect Selection() const { return m_dragging ? DragRect() : DesktopRect{}; }
    // The highlighted surface: Window mode's hover target.
    DesktopRect Highlight() const {
        return m_mode == SnipMode::Window && m_hover >= 0 ? ClipToHead(m_targets[m_hover].rect, HeadAt(m_mx, m_my)) : DesktopRect{};
    }
    SnipButton ToolbarHover() const { return m_toolbarHover; }
    bool OverToolbar() const { return m_toolbar.pill.contains(m_mx, m_my); }
    // Region mode shows a crosshair away from the toolbar.
    bool Crosshair() const { return m_mode == SnipMode::Region && (m_dragging || !OverToolbar()); }
    DesktopRect HeadRect(int32_t x, int32_t y) const { return m_heads[HeadAt(x, y)]; }
    const DesktopRect& Screen() const { return m_screen; }
    uint32_t HeadCount() const { return m_headCount; }
    const DesktopRect& Head(uint32_t i) const { return m_heads[i]; }

    SnipResult PointerMove(int32_t x, int32_t y) {
        SnipResult r{};
        if (!m_open) return r;
        const int32_t oldX = m_mx, oldY = m_my;
        const int oldHover = m_hover;
        const SnipButton oldButton = m_toolbarHover;
        m_mx = x; m_my = y;
        if (m_pressed && !m_dragging && m_mode == SnipMode::Region && !m_pressOnToolbar &&
            (Distance(x, m_pressX) >= DragSlop || Distance(y, m_pressY) >= DragSlop)) {
            m_dragging = true;
            m_clickArmed = false;
        }
        UpdateHover();
        m_toolbarHover = ButtonAt(x, y);
        r.redraw = oldX != x || oldY != y || oldHover != m_hover || oldButton != m_toolbarHover;
        return r;
    }

    // button: 0 primary, 1 secondary.
    SnipResult PointerDown(uint32_t button, int32_t x, int32_t y, uint64_t nowMs) {
        SnipResult r = PointerMove(x, y);
        if (!m_open) return r;
        r.redraw = true;
        if (button == 1) {
            // Secondary: abandon a drag in progress, else close the overlay.
            if (m_dragging || m_pressed) { m_dragging = m_pressed = false; return r; }
            r.action = SnipAction::Cancel;
            return r;
        }
        if (button != 0) return r;
        const SnipButton hit = ButtonAt(x, y);
        if (hit != SnipButton::None) { m_pressOnToolbar = true; m_pressed = true; m_pressButton = hit; return r; }
        if (OverToolbar()) { m_pressOnToolbar = true; m_pressed = true; m_pressButton = SnipButton::None; return r; }
        m_pressOnToolbar = false;
        m_pressed = true;
        m_pressX = x; m_pressY = y;
        m_pressHead = HeadAt(x, y);
        // A second press close in time and place to a click: a double-click.
        const bool twice = m_clickArmed && nowMs >= m_clickTick && nowMs - m_clickTick <= DoubleClickMs &&
                           Distance(x, m_clickX) < DragSlop && Distance(y, m_clickY) < DragSlop;
        if (twice) {
            m_clickArmed = false;
            m_pressed = false;
            const int target = TargetAt(x, y);
            if (target >= 0) {
                r.action = SnipAction::Capture;
                r.rect = ClipToHead(m_targets[target].rect, m_pressHead);
            }
            return r;
        }
        return r;
    }

    SnipResult PointerUp(uint32_t button, int32_t x, int32_t y, uint64_t nowMs) {
        SnipResult r = PointerMove(x, y);
        if (!m_open || button != 0 || !m_pressed) return r;
        r.redraw = true;
        m_pressed = false;
        if (m_pressOnToolbar) {
            m_pressOnToolbar = false;
            const SnipButton hit = ButtonAt(x, y);
            if (hit != SnipButton::None && hit == m_pressButton) return Press(hit);
            return r;
        }
        if (m_dragging) {
            m_dragging = false;
            const DesktopRect rect = DragRect();
            if (!SnipRectEmpty(rect)) { r.action = SnipAction::Capture; r.rect = rect; }
            return r;
        }
        if (m_mode == SnipMode::Window) {
            const int target = TargetAt(x, y);
            if (target >= 0) {
                r.action = SnipAction::Capture;
                r.rect = ClipToHead(m_targets[target].rect, HeadAt(x, y));
            }
            return r;
        }
        // A click without a drag arms the double-click.
        m_clickArmed = true;
        m_clickTick = nowMs;
        m_clickX = x; m_clickY = y;
        return r;
    }

    // Returns Capture/Cancel or a redraw for the overlay's keys; every key is
    // the overlay's while it is open.
    SnipResult Key(uint8_t scan) {
        SnipResult r{};
        if (!m_open) return r;
        switch (scan) {
        case ScEscape:
            if (m_dragging || m_pressed) { m_dragging = m_pressed = false; r.redraw = true; return r; }
            r.action = SnipAction::Cancel; return r;
        case ScEnter: case ScF: return Press(SnipButton::Full);
        case ScR: return Press(SnipButton::Region);
        case ScW: return Press(SnipButton::Window);
        default: return r;
        }
    }

    SnipResult Press(SnipButton button) {
        SnipResult r{};
        r.redraw = true;
        switch (button) {
        case SnipButton::Region: SetMode(SnipMode::Region); break;
        case SnipButton::Window: SetMode(SnipMode::Window); break;
        // Full screen: the head under the pointer (a capture never spans heads).
        case SnipButton::Full: r.action = SnipAction::Capture; r.rect = ClipToHead(m_screen, HeadAt(m_mx, m_my)); break;
        case SnipButton::Close: r.action = SnipAction::Cancel; break;
        case SnipButton::None: r.redraw = false; break;
        }
        return r;
    }

    void SetMode(SnipMode mode) {
        m_mode = mode == SnipMode::Full ? SnipMode::Region : mode;
        m_dragging = m_pressed = m_clickArmed = false;
        UpdateHover();
    }

    // A selection the debug command or a test sets directly.
    void SetDrag(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
        SetMode(SnipMode::Region);
        m_pressHead = HeadAt(x0, y0);
        m_pressX = x0; m_pressY = y0;
        m_pressed = m_dragging = true;
        m_pressOnToolbar = false;
        m_mx = x1; m_my = y1;
        m_toolbarHover = ButtonAt(x1, y1);
    }

private:
    static int32_t Distance(int32_t a, int32_t b) { return a > b ? a - b : b - a; }
    uint32_t HeadAt(int32_t x, int32_t y) const {
        for (uint32_t i = 0; i < m_headCount; ++i) if (m_heads[i].contains(x, y)) return i;
        // Off every head (the pointer between heads): the nearest by centre.
        uint32_t best = 0; int64_t bestD = -1;
        for (uint32_t i = 0; i < m_headCount; ++i) {
            const int64_t dx = int64_t(m_heads[i].x) + m_heads[i].w / 2 - x, dy = int64_t(m_heads[i].y) + m_heads[i].h / 2 - y;
            const int64_t d = dx * dx + dy * dy;
            if (bestD < 0 || d < bestD) { bestD = d; best = i; }
        }
        return best;
    }
    DesktopRect ClipToHead(const DesktopRect& r, uint32_t head) const {
        return SnipIntersect(SnipIntersect(r, m_heads[head]), m_screen);
    }
    // The drag rectangle, both corners inclusive of the pointer pixel and
    // clamped to the head where the drag started.
    DesktopRect DragRect() const {
        const DesktopRect& h = m_heads[m_pressHead];
        auto clampX = [&](int32_t v) { return v < h.x ? h.x : v > h.x + h.w - 1 ? h.x + h.w - 1 : v; };
        auto clampY = [&](int32_t v) { return v < h.y ? h.y : v > h.y + h.h - 1 ? h.y + h.h - 1 : v; };
        const int32_t ax = clampX(m_pressX), ay = clampY(m_pressY), bx = clampX(m_mx), by = clampY(m_my);
        const int32_t x0 = ax < bx ? ax : bx, y0 = ay < by ? ay : by;
        const int32_t x1 = ax < bx ? bx : ax, y1 = ay < by ? by : ay;
        return SnipIntersect({x0, y0, x1 - x0 + 1, y1 - y0 + 1}, m_screen);
    }
    int TargetAt(int32_t x, int32_t y) const {
        for (uint32_t i = 0; i < m_targetCount; ++i) if (m_targets[i].rect.contains(x, y)) return int(i);
        return -1;
    }
    void UpdateHover() {
        m_hover = m_mode == SnipMode::Window && !OverToolbar() ? TargetAt(m_mx, m_my) : -1;
    }
    SnipButton ButtonAt(int32_t x, int32_t y) const {
        for (uint32_t i = 0; i < 4; ++i)
            if (m_toolbar.buttons[i].contains(x, y)) return SnipButton(i + 1);
        return SnipButton::None;
    }

    bool m_open = false;
    DesktopRect m_screen{};
    DesktopRect m_heads[MaxHeads]{};
    uint32_t m_headCount = 0;
    SnipTarget m_targets[MaxTargets]{};
    uint32_t m_targetCount = 0;
    SnipToolbarHits m_toolbar{};
    SnipMode m_mode = SnipMode::Region;
    SnipButton m_toolbarHover = SnipButton::None, m_pressButton = SnipButton::None;
    int m_hover = -1;
    int32_t m_mx = 0, m_my = 0, m_pressX = 0, m_pressY = 0, m_clickX = 0, m_clickY = 0;
    uint32_t m_pressHead = 0;
    uint64_t m_clickTick = 0;
    bool m_pressed = false, m_dragging = false, m_pressOnToolbar = false, m_clickArmed = false;
};

// ---------------------------------------------------------------------------
// Motion: short and calm, ease-out, nothing bounces.
// ---------------------------------------------------------------------------
struct SnipMotion {
    // The screenshot toast stays 10 s (its countdown pauses while hovered).
    static constexpr uint32_t FlashMs = 150, FadeMs = 150, ToastMs = 10000, ToastFadeMs = 160;
    static constexpr uint32_t DimAlpha = 115;   // black at 45%
    static constexpr uint32_t FlashAlpha = 89;  // white at 35%
    // Cubic ease-out of t/duration, as 0..256.
    static uint32_t EaseOut256(uint64_t t, uint32_t duration) {
        if (!duration || t >= duration) return 256;
        const uint64_t u = 256 - t * 256 / duration;   // 1 - t, 0..256
        return uint32_t(256 - u * u * u / (256 * 256));
    }
};

// After a capture: the white flash over the captured rectangle, then the
// overlay's dim fades out. Alphas are 0..255.
// flashOnly (PrtScn): a gentler flash over the live screen and no overlay to fade.
struct SnipOutro {
    static constexpr uint32_t QuickFlashAlpha = 51; // white at 20%
    uint64_t start = 0;
    uint32_t peak = SnipMotion::FlashAlpha;
    bool active = false, flashOnly = false;
    void Begin(uint64_t now, bool quick = false) {
        start = now; active = true; flashOnly = quick;
        peak = quick ? QuickFlashAlpha : SnipMotion::FlashAlpha;
    }
    uint32_t FlashAlpha(uint64_t now) const {
        if (!active || now >= start + SnipMotion::FlashMs) return 0;
        const uint32_t e = SnipMotion::EaseOut256(now - start, SnipMotion::FlashMs);
        return peak * (256 - e) / 256;
    }
    // The overlay (dim and toolbar) opacity, 255 until the flash ends.
    uint32_t OverlayAlpha(uint64_t now) const {
        if (!active || now < start + SnipMotion::FlashMs) return 255;
        const uint32_t e = SnipMotion::EaseOut256(now - start - SnipMotion::FlashMs, SnipMotion::FadeMs);
        return 255 * (256 - e) / 256;
    }
    bool Done(uint64_t now) const {
        return active && now >= start + SnipMotion::FlashMs + (flashOnly ? 0 : SnipMotion::FadeMs);
    }
};

// The "Screenshot saved" toast: 5 s, paused while hovered, with a fade in
// and out.
struct SnipToastTimer {
    uint64_t shown = 0, hoverSince = 0, paused = 0;
    bool visible = false, hovered = false;
    void Show(uint64_t now) { shown = now; paused = 0; hovered = false; visible = true; }
    void Hide() { visible = false; hovered = false; }
    void Hover(bool on, uint64_t now) {
        if (!visible || on == hovered) return;
        if (on) hoverSince = now;
        else paused += now - hoverSince;
        hovered = on;
    }
    // Time the toast has counted towards its dismissal.
    uint64_t Elapsed(uint64_t now) const {
        if (!visible) return 0;
        const uint64_t held = paused + (hovered ? now - hoverSince : 0);
        const uint64_t total = now - shown;
        return total > held ? total - held : 0;
    }
    bool Expired(uint64_t now) const { return visible && !hovered && Elapsed(now) >= SnipMotion::ToastMs; }
    // Opacity, 0..255: fades in over the first ToastFadeMs and out over the last.
    uint32_t Alpha(uint64_t now) const {
        if (!visible) return 0;
        const uint64_t in = now - shown;
        if (in < SnipMotion::ToastFadeMs) return 255 * SnipMotion::EaseOut256(in, SnipMotion::ToastFadeMs) / 256;
        const uint64_t e = Elapsed(now);
        const uint64_t fadeStart = SnipMotion::ToastMs - SnipMotion::ToastFadeMs;
        if (hovered || e < fadeStart) return 255;
        if (e >= SnipMotion::ToastMs) return 0;
        return 255 * (256 - SnipMotion::EaseOut256(e - fadeStart, SnipMotion::ToastFadeMs)) / 256;
    }
};

// The toast's parts and what a click on each launches. Edit (and the
// thumbnail) opens the file in Photos' markup mode, Open views it; without
// Photos both open the Screenshots folder in Files. A failed save has no
// actions (the caller passes actionable = false).
enum class SnipToastPart : uint8_t { None, Thumb, Open, Edit };
enum class SnipToastLaunch : uint8_t { None, ViewFile, EditFile, OpenFolder };
// Laid out by the chrome builder (ChromeSnipToastLayoutFor), in the same
// coordinates as the pointer.
struct SnipToastHits {
    DesktopRect panel{}, thumb{}, open{}, edit{};
};
inline SnipToastPart SnipToastHit(const SnipToastHits& h, int32_t x, int32_t y, bool actionable) {
    if (!actionable || !h.panel.contains(x, y)) return SnipToastPart::None;
    if (h.edit.contains(x, y)) return SnipToastPart::Edit;
    if (h.open.contains(x, y)) return SnipToastPart::Open;
    if (h.thumb.contains(x, y)) return SnipToastPart::Thumb;
    return SnipToastPart::None;
}
inline SnipToastLaunch SnipToastLaunchFor(SnipToastPart part, bool photos, bool files) {
    if (part == SnipToastPart::None) return SnipToastLaunch::None;
    if (photos) return part == SnipToastPart::Open ? SnipToastLaunch::ViewFile : SnipToastLaunch::EditFile;
    return files ? SnipToastLaunch::OpenFolder : SnipToastLaunch::None;
}
// The button drawn hot for a hovered part: the thumbnail lights Edit.
inline SnipToastPart SnipToastHotButton(SnipToastPart hover) {
    return hover == SnipToastPart::Thumb ? SnipToastPart::Edit : hover;
}

// Broken-down time of seconds since 1970-01-01 (civil-from-days).
struct SnipCivilTime { unsigned year, month, day, hour, minute, second; };
inline SnipCivilTime SnipCivil(uint64_t seconds) {
    SnipCivilTime t{};
    const uint64_t days = seconds / 86400, rem = seconds % 86400;
    t.hour = unsigned(rem / 3600); t.minute = unsigned(rem / 60 % 60); t.second = unsigned(rem % 60);
    const int64_t z = int64_t(days) + 719468;
    const int64_t era = z / 146097;
    const uint64_t doe = uint64_t(z - era * 146097);
    const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint64_t mp = (5 * doy + 2) / 153;
    t.day = unsigned(doy - (153 * mp + 2) / 5 + 1);
    t.month = unsigned(mp < 10 ? mp + 3 : mp - 9);
    t.year = unsigned(int64_t(yoe) + era * 400 + (t.month <= 2 ? 1 : 0));
    return t;
}

// "Screenshot YYYY-MM-DD HH-MM-SS.png" (no directory). out holds 40 bytes.
inline void SnipFileName(char* out, unsigned year, unsigned month, unsigned day,
                         unsigned hour, unsigned minute, unsigned second, unsigned suffix = 0) {
    const char* prefix = "Screenshot ";
    unsigned n = 0;
    while (*prefix) out[n++] = *prefix++;
    auto two = [&](unsigned v) { out[n++] = char('0' + v / 10 % 10); out[n++] = char('0' + v % 10); };
    out[n++] = char('0' + year / 1000 % 10); out[n++] = char('0' + year / 100 % 10); two(year);
    out[n++] = '-'; two(month); out[n++] = '-'; two(day);
    out[n++] = ' '; two(hour); out[n++] = '-'; two(minute); out[n++] = '-'; two(second);
    if (suffix) { out[n++] = ' '; out[n++] = '('; if (suffix >= 10) out[n++] = char('0' + suffix / 10 % 10); out[n++] = char('0' + suffix % 10); out[n++] = ')'; }
    out[n++] = '.'; out[n++] = 'p'; out[n++] = 'n'; out[n++] = 'g'; out[n] = 0;
}

} // namespace brook
