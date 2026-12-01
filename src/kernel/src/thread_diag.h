#pragma once

// thread_diag.h -- per-thread diagnostics shared by the syscall entry path,
// procfs and strace: the in-syscall stamp, the per-task syscall histogram,
// comm (thread name) normalisation and the strace-to-klog rate limiter.
// Freestanding and allocation-free so host tests include it directly.

#include <stdint.h>

namespace brook {

// Process::syscallEntryMs holds the ms tick at syscall entry with this bit
// set while the task is inside a syscall, and 0 once it has returned.
inline constexpr uint64_t ThreadDiagInSyscall = uint64_t{1} << 63;

inline constexpr bool ThreadDiagIsInSyscall(uint64_t stamp) { return (stamp & ThreadDiagInSyscall) != 0; }

inline constexpr uint64_t ThreadDiagElapsedMs(uint64_t stamp, uint64_t nowMs)
{
    const uint64_t since = stamp & ~ThreadDiagInSyscall;
    return ThreadDiagIsInSyscall(stamp) && nowMs > since ? nowMs - since : 0;
}

// Histogram slots: Linux numbers 0..511 map directly, Brook's 0xB00
// extension block maps to 512..767. Others are not counted.
inline constexpr uint32_t ThreadDiagLinuxSlots = 512;
inline constexpr uint64_t ThreadDiagBrookBase = 0xB00;
inline constexpr uint32_t ThreadDiagBrookSlots = 256;
inline constexpr uint32_t ThreadDiagSyscallSlots = ThreadDiagLinuxSlots + ThreadDiagBrookSlots;

inline constexpr uint32_t ThreadDiagSlot(uint64_t nr)
{
    if (nr < ThreadDiagLinuxSlots) return static_cast<uint32_t>(nr);
    if (nr - ThreadDiagBrookBase < ThreadDiagBrookSlots)
        return ThreadDiagLinuxSlots + static_cast<uint32_t>(nr - ThreadDiagBrookBase);
    return ThreadDiagSyscallSlots;
}

inline constexpr uint64_t ThreadDiagSlotNr(uint32_t slot)
{
    return slot < ThreadDiagLinuxSlots ? slot : ThreadDiagBrookBase + (slot - ThreadDiagLinuxSlots);
}

// Linux TASK_COMM_LEN: 15 characters and a terminator.
inline constexpr uint32_t ThreadDiagCommLen = 16;

// Normalise bytes written to /proc/<pid>/task/<tid>/comm: at most 15 bytes,
// stopping at NUL, one trailing newline dropped (shell `echo name > comm`).
inline void ThreadDiagCommFromWrite(const char* data, uint64_t length, char out[ThreadDiagCommLen])
{
    uint32_t n = 0;
    while (n < length && n + 1 < ThreadDiagCommLen && data[n]) { out[n] = data[n]; ++n; }
    if (n && out[n - 1] == '\n') --n;
    for (uint32_t i = n; i < ThreadDiagCommLen; ++i) out[i] = 0;
}

// /proc comm view: the set comm, else the kernel name cut to 15 characters.
inline void ThreadDiagComm(const char* comm, const char* name, char out[ThreadDiagCommLen])
{
    const char* source = comm && comm[0] ? comm : name;
    uint32_t n = 0;
    while (source && n + 1 < ThreadDiagCommLen && source[n]) { out[n] = source[n]; ++n; }
    for (uint32_t i = n; i < ThreadDiagCommLen; ++i) out[i] = 0;
}

// "nr count name" lines, highest count first (ties by number), nonzero only,
// after one '#' summary line. nameOf may return null. Returns bytes written
// (excluding the terminator); output is truncated at whole lines.
template <typename NameFn>
inline uint32_t ThreadDiagFormatHistogram(const uint32_t* counts, uint64_t sinceResetMs,
                                          uint64_t currentNr, uint64_t currentMs,
                                          NameFn nameOf, char* buf, uint32_t capacity)
{
    if (!capacity) return 0;
    uint32_t n = 0;
    bool full = false;
    char line[96];
    auto emit = [&](const char* text, uint32_t length) {
        if (full || n + length + 1 > capacity) { full = true; return; }
        for (uint32_t i = 0; i < length; ++i) buf[n++] = text[i];
    };
    uint32_t len = 0;
    auto put = [&](char c) { if (len + 1 < sizeof(line)) line[len++] = c; };
    auto text = [&](const char* s) { while (*s) put(*s++); };
    auto dec = [&](uint64_t v) {
        char d[24]; int k = 0; do { d[k++] = char('0' + v % 10); v /= 10; } while (v);
        while (k) put(d[--k]);
    };
    uint64_t total = 0;
    for (uint32_t i = 0; i < ThreadDiagSyscallSlots; ++i) total += counts[i];
    text("# total "); dec(total); text(" window_ms "); dec(sinceResetMs);
    text(" current ");
    if (currentNr == ~uint64_t{0}) text("-1"); else { dec(currentNr); text(" for_ms "); dec(currentMs); }
    put('\n');
    emit(line, len);
    // Selection by repeated maximum: the table is small and this runs only
    // on a procfs read. Each pass picks the largest count below the previous
    // (count, slot) pair, so equal counts list in slot order.
    uint32_t lastCount = ~0u, lastSlot = 0;
    bool first = true;
    while (!full) {
        uint32_t best = ThreadDiagSyscallSlots, bestCount = 0;
        for (uint32_t i = 0; i < ThreadDiagSyscallSlots; ++i) {
            const uint32_t c = counts[i];
            if (!c) continue;
            const bool after = first || c < lastCount || (c == lastCount && i > lastSlot);
            if (!after) continue;
            if (best == ThreadDiagSyscallSlots || c > bestCount) { best = i; bestCount = c; }
        }
        if (best == ThreadDiagSyscallSlots) break;
        first = false; lastCount = bestCount; lastSlot = best;
        len = 0;
        dec(ThreadDiagSlotNr(best)); put(' '); dec(bestCount);
        if (const char* name = nameOf(ThreadDiagSlotNr(best))) { put(' '); text(name); }
        put('\n');
        emit(line, len);
    }
    buf[n] = 0;
    return n;
}

// Strace-to-klog rate limit: at most `limit` lines per one-second window.
// A window that suppressed lines reports the count once the next window
// opens (*reportSuppressed), before that window's first line.
struct StraceKlogLimiter {
    uint64_t windowStartMs;
    uint32_t emitted;
    uint32_t suppressed;
};

inline bool StraceKlogAdmit(StraceKlogLimiter& state, uint64_t nowMs, uint32_t limit,
                            uint32_t* reportSuppressed)
{
    *reportSuppressed = 0;
    if (nowMs < state.windowStartMs || nowMs - state.windowStartMs >= 1000 ||
        (!state.emitted && !state.suppressed)) {
        *reportSuppressed = state.suppressed;
        state.windowStartMs = nowMs; state.emitted = 0; state.suppressed = 0;
    }
    if (state.emitted < limit) { ++state.emitted; return true; }
    ++state.suppressed;
    return false;
}

} // namespace brook
