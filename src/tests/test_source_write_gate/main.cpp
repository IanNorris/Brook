// VFB rewrite/capture exclusion (kernel source_write_gate.h): an owner rewriting a shared
// buffer in place and a capture copying it never produce an accepted mixed copy, neither
// side starves, and a lost writer cannot block captures.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "../../kernel/src/source_write_gate.h"

using brook::SourceWriteGate;

static uint64_t NowMs() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

static void TestStates() {
    SourceWriteGate g;
    uint64_t seen = 0;
    assert(g.EnterRead(100, &seen));
    assert(g.BeginWrite(100, false) == -11);            // the owner waits for the reader
    assert(g.LeaveRead(seen));                          // clean copy
    assert(g.BeginWrite(101, false) == 0);
    assert(!g.EnterRead(102, &seen) && g.readers == 0); // no capture during a rewrite
    g.EndWrite();
    assert(g.EnterRead(103, &seen));
    assert(g.BeginWrite(104, true) == 0);               // forced in over a reader
    g.EndWrite();                                       // even a finished one spoils the copy
    assert(!g.LeaveRead(seen));
    // two readers, one forced writer: both fail
    uint64_t a = 0, b = 0;
    assert(g.EnterRead(110, &a) && g.EnterRead(110, &b) && g.readers == 2);
    assert(g.BeginWrite(111, true) == 0);
    assert(!g.LeaveRead(a) && !g.LeaveRead(b) && g.readers == 0);
    g.EndWrite();
    // a writer that never publishes stops blocking after kStaleMs
    assert(g.BeginWrite(200, false) == 0);
    assert(!g.EnterRead(200 + SourceWriteGate::kStaleMs - 1, &seen));
    assert(g.EnterRead(200 + SourceWriteGate::kStaleMs, &seen) && !g.writing);
    assert(g.LeaveRead(seen));
    // a refused capture gets the next turn, but only while it keeps asking
    assert(g.BeginWrite(700, false) == 0);
    assert(!g.EnterRead(701, &seen));
    g.EndWrite();
    assert(g.BeginWrite(702, false) == -11);
    assert(g.BeginWrite(701 + SourceWriteGate::kReaderTurnMs + 1, false) == 0);   // the capture went away
    g.EndWrite();
    g = SourceWriteGate{};
    // a reader that never leaves stops blocking rewrites; if it does leave late it is refused
    assert(g.EnterRead(900, &seen));
    assert(g.BeginWrite(900 + SourceWriteGate::kStaleMs - 1, false) == -11);
    assert(g.BeginWrite(900 + SourceWriteGate::kStaleMs, false) == 0 && g.readers == 0);
    g.EndWrite();
    assert(!g.LeaveRead(seen) && g.readers == 0);
    g = SourceWriteGate{};
    // a re-begin of the same rewrite is one rewrite
    assert(g.BeginWrite(600, false) == 0);
    const uint64_t writes = g.writes;
    assert(g.BeginWrite(601, false) == 0 && g.writes == writes);
    g.EndWrite();
}

// The owner alternates two solid frames; every accepted capture must be one of them.
static void TestNoMixedFrame(unsigned force_after_tries) {
    constexpr size_t kWords = 1 << 18;                  // 1 MiB "VFB"
    std::vector<uint32_t> vfb(kWords, 0x11111111u), copy(kWords);
    std::mutex lock;                                    // the kernel's VfbGuard
    SourceWriteGate gate;
    uint64_t generation = 1;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> frames{0}, forced{0};
    std::thread writer([&] {
        uint32_t value = 0x22222222u;
        while (!stop.load()) {
            for (unsigned tries = 0;; ++tries) {
                const bool force = tries >= force_after_tries;
                std::lock_guard<std::mutex> hold(lock);
                if (gate.BeginWrite(NowMs(), force) == 0) { if (force) ++forced; break; }
                std::this_thread::yield();
            }
            for (size_t i = 0; i < kWords; ++i) vfb[i] = value;   // in place, outside the lock
            { std::lock_guard<std::mutex> hold(lock); gate.EndWrite(); ++generation; }
            ++frames;
            value ^= 0x33333333u;
        }
    });
    uint64_t accepted = 0, refused = 0, busy = 0;
    // At least 700 ms, then until both sides have made progress: a loaded host can
    // deschedule either thread for longer than the whole nominal run.
    const auto begin = std::chrono::steady_clock::now();
    const auto end = begin + std::chrono::milliseconds(700), limit = begin + std::chrono::seconds(30);
    auto progressed = [&] {
        return frames.load() > 20 && accepted + (force_after_tries == ~0u ? 0 : refused) > 20 &&
               (force_after_tries == ~0u || forced.load() > 0);
    };
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= limit || (now >= end && progressed())) break;
        uint64_t seen = 0, before = 0;
        bool entered = false;
        { std::lock_guard<std::mutex> hold(lock); entered = gate.EnterRead(NowMs(), &seen); before = generation; }
        if (!entered) { ++busy; std::this_thread::yield(); continue; }
        std::memcpy(copy.data(), vfb.data(), kWords * 4);         // the capture, outside the lock
        bool clean = false; uint64_t after = 0;
        { std::lock_guard<std::mutex> hold(lock); clean = gate.LeaveRead(seen); after = generation; }
        if (!clean || after != before) { ++refused; continue; }
        ++accepted;
        for (size_t i = 1; i < kWords; ++i) assert(copy[i] == copy[0]);
        assert(copy[0] == 0x11111111u || copy[0] == 0x22222222u);
    }
    stop = true; writer.join();
    std::printf("gate (force after %u tries): accepted %llu, refused %llu, writer busy %llu, frames %llu, forced %llu\n",
                force_after_tries, (unsigned long long)accepted, (unsigned long long)refused, (unsigned long long)busy,
                (unsigned long long)frames.load(), (unsigned long long)forced.load());
    std::fflush(stdout);
    assert(frames.load() > 20);
    // Neither side starves. A refusal here means a thread was descheduled past the gate's
    // stale limit, which the gate answers by refusing the copy, never by mixing frames.
    if (force_after_tries == ~0u) assert(accepted > 20 && refused <= accepted / 4);
    else assert(forced.load() > 0 && accepted + refused > 20);            // refused, never mixed
    assert(gate.readers == 0);
}

int main() {
    TestStates();
    TestNoMixedFrame(~0u);   // the owner always waits
    TestNoMixedFrame(3);     // an owner that will not wait forces: captures are refused, never mixed
    std::printf("test_source_write_gate: OK\n");
    return 0;
}
