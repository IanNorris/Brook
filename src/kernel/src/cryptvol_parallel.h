#pragma once
#include <stdint.h>

// Parallel XTS transform for cryptvol spans (13 Dec, io-write).
//
// The USB system transport is synchronous: ext2 hands cryptvol one 1 MiB
// append at a time and must see it on the device before the call returns.
// A double-buffered pipeline inside one call has nothing to overlap (the
// next MiB does not exist yet), and overlapping across calls would
// acknowledge writes before the device has them. What can shrink without
// any change to ordering or acknowledgement is the cipher time itself:
// XTS units are independent, so a run is split between the calling thread
// and up to MaxHelpers helper threads. Run() returns only after every part
// is transformed, so the lower request is issued exactly as before.
//
// No kernel dependencies (host-tested in test_cryptvol_io). The owner
// supplies wake(helper) (signal that helper's thread) and relax() (yield
// while a part is still running elsewhere). A helper thread calls Work(h)
// after each wake. Run() calls must be serialized by the owner; a part a
// helper has not started yet is claimed and run by the caller, so a slow
// or absent helper never makes a span slower than the serial path.
namespace brook {

struct CryptVolCipherJob {
    enum : uint32_t { Idle = 0, Pending = 1, Running = 2, Done = 3 };
    uint32_t state = Idle;
    void (*run)(void* ctx, uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) = nullptr;
    void* ctx = nullptr;
    uint64_t unit = 0;
    uint32_t count = 0;
    uint8_t* data = nullptr;
    bool encrypt = false;
};

struct CryptVolParallelStats {
    uint64_t spans = 0;        // runs split across threads
    uint64_t helperUnits = 0;  // units transformed by helper threads
    uint64_t claimedUnits = 0; // helper parts the caller ran itself (helper late)
    uint64_t inlineUnits = 0;  // units in runs too small to split
};

struct CryptVolParallel {
    using RunFn = void (*)(void* ctx, uint64_t unit, uint32_t count, uint8_t* data, bool encrypt);
    static constexpr uint32_t MaxHelpers = 3;
    static constexpr uint32_t Unit = 4096;
    CryptVolCipherJob jobs[MaxHelpers];
    uint32_t helpers = 0;        // helper threads running Work()
    uint32_t minPartUnits = 32;  // 128 KiB: below this a wake costs more than it saves
    void (*wake)(uint32_t helper) = nullptr;
    void (*relax)() = nullptr;
    CryptVolParallelStats stats;

    // Helper thread side: run this helper's job if it is still pending.
    void Work(uint32_t helper) {
        if (helper >= MaxHelpers) return;
        auto& job = jobs[helper];
        uint32_t expected = CryptVolCipherJob::Pending;
        if (!__atomic_compare_exchange_n(&job.state, &expected, uint32_t(CryptVolCipherJob::Running), false,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return; // stale wake, or the caller claimed it
        job.run(job.ctx, job.unit, job.count, job.data, job.encrypt);
        __atomic_store_n(&job.state, uint32_t(CryptVolCipherJob::Done), __ATOMIC_RELEASE);
    }

    // Transform [unit, unit + count) at data in place; returns when all done.
    void Run(RunFn run, void* ctx, uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) {
        uint32_t parts = (helpers < MaxHelpers ? helpers : MaxHelpers) + 1;
        while (parts > 1 && count / parts < minPartUnits) --parts;
        if (parts < 2 || !wake) {
            run(ctx, unit, count, data, encrypt);
            stats.inlineUnits += count;
            return;
        }
        ++stats.spans;
        const uint32_t per = count / parts;
        const uint32_t own = count - per * (parts - 1);
        for (uint32_t h = 0; h + 1 < parts; ++h) {
            auto& job = jobs[h];
            job.run = run;
            job.ctx = ctx;
            job.unit = unit + own + uint64_t(h) * per;
            job.count = per;
            job.data = data + (uint64_t(own) + uint64_t(h) * per) * Unit;
            job.encrypt = encrypt;
            __atomic_store_n(&job.state, uint32_t(CryptVolCipherJob::Pending), __ATOMIC_RELEASE);
            wake(h);
        }
        run(ctx, unit, own, data, encrypt);
        for (uint32_t h = 0; h + 1 < parts; ++h) {
            auto& job = jobs[h];
            uint32_t expected = CryptVolCipherJob::Pending;
            if (__atomic_compare_exchange_n(&job.state, &expected, uint32_t(CryptVolCipherJob::Running), false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                run(ctx, job.unit, job.count, job.data, encrypt);
                stats.claimedUnits += job.count;
            } else {
                for (uint32_t spins = 0; __atomic_load_n(&job.state, __ATOMIC_ACQUIRE) != CryptVolCipherJob::Done;) {
                    __builtin_ia32_pause();
                    if (++spins == 2048) { spins = 0; if (relax) relax(); }
                }
                stats.helperUnits += job.count;
            }
            __atomic_store_n(&job.state, uint32_t(CryptVolCipherJob::Idle), __ATOMIC_RELAXED);
        }
    }
};

} // namespace brook
