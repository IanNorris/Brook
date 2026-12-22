#pragma once
#include <stdint.h>
#include "desktop_metrics.h"
#include "chrome_utf8.h"

namespace brook {
constexpr uint32_t MediaPanelVersion = 1;
constexpr unsigned MediaArtSide = 24;
constexpr unsigned MediaArtPixels = MediaArtSide * MediaArtSide;
enum MediaPanelFlags : uint32_t {
    MediaPlaying = 1, MediaPrevious = 2, MediaToggle = 4, MediaNext = 8,
    MediaRaise = 16, MediaArtwork = 32,
};
enum class MediaPanelAction : int32_t { Previous = 1, Toggle, Next, Raise };
struct MediaPanelSnapshot {
    uint32_t version, generation, flags, reserved;
    char title[128];
    uint32_t art[MediaArtPixels];
};
static_assert(sizeof(MediaPanelSnapshot) == 2448);
struct ChromeMediaPanelLayout {
    DesktopRect bounds, previous, toggle, next, artwork, title;
};
struct ChromeMediaPanel {
    MediaPanelSnapshot snapshot;
    ChromeMediaPanelLayout layout;
};

// The title is canonical zero-padded UTF-8.
inline unsigned MediaTitleScalar(const char* text, unsigned remaining)
{
    uint32_t scalar;
    return ChromeTextScalar(text, remaining, scalar);
}
inline bool ValidMediaPanel(const MediaPanelSnapshot& panel)
{
    if (panel.version != MediaPanelVersion || !panel.generation || panel.reserved ||
        panel.flags & ~(MediaPlaying | MediaPrevious | MediaToggle | MediaNext | MediaRaise | MediaArtwork)) return false;
    unsigned i = 0;
    while (i < sizeof(panel.title) && panel.title[i]) {
        const unsigned count = MediaTitleScalar(panel.title + i, sizeof(panel.title) - i);
        if (!count) return false;
        i += count;
    }
    if (i == sizeof(panel.title)) return false;
    while (i < sizeof(panel.title)) if (panel.title[i++]) return false;
    for (uint32_t pixel : panel.art)
        if (panel.flags & MediaArtwork ? (pixel >> 24) != 255 : pixel != 0) return false;
    return true;
}
inline bool MediaActionAllowed(const MediaPanelSnapshot& panel, MediaPanelAction action)
{
    if (!panel.generation) return false;
    switch (action) {
    case MediaPanelAction::Previous: return panel.flags & MediaPrevious;
    case MediaPanelAction::Toggle: return panel.flags & MediaToggle;
    case MediaPanelAction::Next: return panel.flags & MediaNext;
    case MediaPanelAction::Raise: return panel.flags & MediaRaise;
    }
    return false;
}
inline MediaPanelAction MediaPanelActionAt(const ChromeMediaPanelLayout& panel, int x, int y)
{
    if (panel.previous.contains(x, y)) return MediaPanelAction::Previous;
    if (panel.toggle.contains(x, y)) return MediaPanelAction::Toggle;
    if (panel.next.contains(x, y)) return MediaPanelAction::Next;
    if (panel.artwork.contains(x, y) || panel.title.contains(x, y)) return MediaPanelAction::Raise;
    return static_cast<MediaPanelAction>(0);
}
// The transport queue reserves eight entries for the existing media-key and
// general tray route. A panel click may be dropped under pressure.
inline bool MediaPanelQueueRoom(unsigned count) { return count < 24; }

// Monotonic milliseconds, two initial tokens, four refills per second.
struct MediaPanelRate {
    uint64_t refill = 0;
    unsigned tokens = 2;
    bool Take(uint64_t now) {
        if (now >= refill && now - refill >= 250) {
            const uint64_t elapsed = (now - refill) / 250;
            tokens = elapsed >= 2 || tokens + elapsed >= 2 ? 2 : tokens + unsigned(elapsed);
            refill += elapsed * 250;
        }
        if (!tokens) return false;
        --tokens;
        return true;
    }
};
// Stage the newest publication immediately, but adopt visible generations at
// most four times a second. Clearing is immediate, including on lock/disable.
struct MediaPanelAdoption {
    uint64_t last = 0;
    bool changed = false;
    bool Ready(uint64_t now, uint32_t generation) const {
        return !generation || !changed || (now >= last && now - last >= 250);
    }
    void Changed(uint64_t now) {
        last = now;
        changed = true;
    }
};

// Keep the kernel-built, current taskbar available during the media-to-plain
// shell transition. A detached plain frame does not mean the shell is ready.
struct MediaTaskbarTransition {
    bool awaitingPlainShell = false;
    bool NeedsSubstitute(bool multi, uint32_t generation) const {
        return multi || generation || awaitingPlainShell;
    }
    void Presented(bool detached, uint32_t generation) {
        if (generation) awaitingPlainShell = true;
        else if (!detached) awaitingPlainShell = false;
    }
};
} // namespace brook
