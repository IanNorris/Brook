#pragma once
#include <stdint.h>

// Keeps a capture from reading a window's shared VFB while its owner is
// rewriting it in place (a torn frame), without starving either side.
//
// The owner brackets each rewrite: Begin ... publish (End). A capture enters
// as a reader before copying and leaves after. A writer that finds readers is
// asked to wait (-EAGAIN) and may force its way in once its own deadline has
// passed; a forced write makes every overlapping capture fail on leave, so the
// capture is retried and no mixed frame is ever accepted. A writer that never
// publishes, or a reader that never leaves, is ignored after kStaleMs so a lost
// party cannot block the other. A written-off reader that does leave later still
// fails if a rewrite began meanwhile.
namespace brook {

struct SourceWriteGate {
    static constexpr uint64_t kStaleMs = 250;
    uint32_t readers = 0;
    uint64_t readStartMs = 0;   // newest reader entry: readers older than kStaleMs are written off
    bool writing = false;
    uint64_t writeStartMs = 0;
    uint64_t writes = 0;        // completed or abandoned rewrites: a reader compares it on leave
    // A capture that found a rewrite in progress asked for the next turn. It polls, so the
    // request only counts while it is this fresh; an owner that rewrites back to back then
    // alternates with the capture instead of shutting it out.
    static constexpr uint64_t kReaderTurnMs = 5;
    bool readerWaiting = false;
    uint64_t readerWaitMs = 0;

    bool Writing(uint64_t nowMs) const { return writing && nowMs - writeStartMs < kStaleMs; }
    // 0, or -11 when a capture is reading and `force` is not set.
    int BeginWrite(uint64_t nowMs, bool force) {
        // A capture copies for a few milliseconds. A count that old is a reader that never left;
        // do not let it slow every later rewrite.
        if (readers && nowMs - readStartMs >= kStaleMs) readers = 0;
        if (!force && (readers || (!writing && readerWaiting && nowMs - readerWaitMs <= kReaderTurnMs))) return -11;
        if (!writing) ++writes;
        writing = true; writeStartMs = nowMs;
        return 0;
    }
    void EndWrite() { writing = false; }
    bool EnterRead(uint64_t nowMs, uint64_t* seen) {
        if (Writing(nowMs)) { readerWaiting = true; readerWaitMs = nowMs; return false; }
        if (writing) writing = false;   // stale
        readerWaiting = false;
        ++readers; readStartMs = nowMs; *seen = writes;
        return true;
    }
    // True when no rewrite started while this reader was inside.
    bool LeaveRead(uint64_t seen) {
        if (readers) --readers;
        return writes == seen;
    }
};

}  // namespace brook
