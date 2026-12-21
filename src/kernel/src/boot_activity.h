#pragma once
// Boot splash text for long boot work (19 Dec, the RTX after an unclean reset):
// the e2fsck of BROOK_SYSTEM ran ~5 minutes under a splash that said only
// "Starting desktop". Long activities (disk checks) register here; the splash
// shows a headline (the stage text, or "Recovering after unexpected restart"
// while a recovery activity runs) and a detail line naming each activity with
// its elapsed time. A plain stage that lasts long shows its own elapsed time.
// Pure and host-tested (test_boot_status_text); no locking, no allocation.
#include <stdint.h>

namespace brook {

inline constexpr unsigned BootActivitySlots = 4;
inline constexpr unsigned BootActivityTextBytes = 48;
inline constexpr unsigned BootSplashLineBytes = 96;
// A plain stage starts showing "Elapsed m:ss" once it has run this long.
inline constexpr uint64_t BootStageElapsedAfterMs = 10000;
inline constexpr char BootRecoveryHeadline[] = "Recovering after unexpected restart";

// "m:ss" below an hour, "h:mm:ss" from an hour. Returns the length written.
inline unsigned BootFormatElapsed(uint64_t ms, char* out, unsigned capacity)
{
    if (!out || capacity < 2) return 0;
    const uint64_t total = ms / 1000;
    const uint64_t hours = total / 3600, minutes = (total / 60) % 60, seconds = total % 60;
    char text[24];
    unsigned n = 0;
    auto number = [&](uint64_t value, bool twoDigits) {
        char digits[20];
        unsigned count = 0;
        do { digits[count++] = char('0' + value % 10); value /= 10; } while (value && count < sizeof(digits));
        if (twoDigits && count < 2) digits[count++] = '0';
        while (count) text[n++] = digits[--count];
    };
    if (hours) { number(hours, false); text[n++] = ':'; number(minutes, true); }
    else number(minutes, false);
    text[n++] = ':';
    number(seconds, true);
    unsigned written = 0;
    for (; written < n && written + 1 < capacity; ++written) out[written] = text[written];
    out[written] = 0;
    return written;
}

struct BootActivity {
    bool active = false, recovery = false;
    uint64_t startMs = 0;
    char text[BootActivityTextBytes]{};
};

struct BootActivityBoard {
    BootActivity slots[BootActivitySlots]{};

    static void Copy(char* to, unsigned capacity, const char* from)
    {
        unsigned n = 0;
        if (from) for (; from[n] && n + 1 < capacity; ++n) to[n] = from[n];
        to[n] = 0;
    }
    // Returns the slot id, or -1 when every slot is busy (the activity is then
    // simply not shown; the boot itself is unaffected).
    int Begin(const char* text, bool recovery, uint64_t nowMs)
    {
        for (unsigned i = 0; i < BootActivitySlots; ++i) {
            auto& slot = slots[i];
            if (slot.active) continue;
            slot.active = true;
            slot.recovery = recovery;
            slot.startMs = nowMs;
            Copy(slot.text, sizeof(slot.text), text);
            return int(i);
        }
        return -1;
    }
    bool Valid(int id) const { return id >= 0 && unsigned(id) < BootActivitySlots && slots[id].active; }
    void Update(int id, const char* text) { if (Valid(id)) Copy(slots[id].text, sizeof(slots[id].text), text); }
    void End(int id) { if (Valid(id)) slots[id] = BootActivity{}; }
    unsigned Active() const
    {
        unsigned count = 0;
        for (const auto& slot : slots) count += slot.active;
        return count;
    }
    bool Recovering() const
    {
        for (const auto& slot : slots) if (slot.active && slot.recovery) return true;
        return false;
    }
};

struct BootSplashLines {
    char headline[BootSplashLineBytes]{};
    char detail[BootSplashLineBytes]{};
    bool ticking = false;   // the detail line shows a running time (redraw each second)
};

// The headline is the stage text unless a recovery activity runs. The detail
// line lists the running activities oldest first, each "text m:ss", separated
// by "  |  "; with none, a stage older than BootStageElapsedAfterMs shows
// "Elapsed m:ss". Text that does not fit is cut at the buffer end.
inline void BootComposeSplashLines(const BootActivityBoard& board, const char* stageText,
                                   uint64_t stageStartMs, uint64_t nowMs, BootSplashLines& out)
{
    out = BootSplashLines{};
    BootActivityBoard::Copy(out.headline, sizeof(out.headline),
                            board.Recovering() ? BootRecoveryHeadline : stageText);
    unsigned n = 0;
    auto put = [&](const char* text) {
        for (; text && *text && n + 1 < sizeof(out.detail); ++text) out.detail[n++] = *text;
        out.detail[n] = 0;
    };
    auto elapsed = [&](uint64_t startMs) {
        char time[24];
        BootFormatElapsed(nowMs > startMs ? nowMs - startMs : 0, time, sizeof(time));
        put(time);
    };
    bool order[BootActivitySlots]{};
    for (unsigned shown = 0;; ++shown) {
        int next = -1;
        for (unsigned i = 0; i < BootActivitySlots; ++i) {
            const auto& slot = board.slots[i];
            if (!slot.active || order[i]) continue;
            if (next < 0 || slot.startMs < board.slots[next].startMs) next = int(i);
        }
        if (next < 0) break;
        order[next] = true;
        if (shown) put("  |  ");
        put(board.slots[next].text);
        put(" ");
        elapsed(board.slots[next].startMs);
        out.ticking = true;
    }
    if (!out.ticking && nowMs >= stageStartMs + BootStageElapsedAfterMs) {
        put("Elapsed ");
        elapsed(stageStartMs);
        out.ticking = true;
    }
}

// Splash text rows under the progress bar: the headline, then the smaller-
// weight detail line. `barY` is BootSplashBarRect().y; `lineHeight` the font
// line height in pixels before scaling. Every row stays inside the screen.
struct BootStatusRows { uint32_t top = 0, rows = 0, headlineTop = 0, detailTop = 0, scale = 1; };
inline BootStatusRows BootStatusLayout(uint32_t width, uint32_t height, uint32_t barY, uint32_t lineHeight)
{
    BootStatusRows r{};
    r.scale = width >= 2560 ? 2 : 1;
    const uint32_t line = lineHeight * r.scale + 8;
    r.top = barY + 12 < height ? barY + 12 : height;
    r.headlineTop = r.top;
    r.detailTop = r.top + line;
    const uint32_t bottom = r.top + 2 * line;
    r.rows = (bottom < height ? bottom : height) - r.top;
    return r;
}

} // namespace brook
