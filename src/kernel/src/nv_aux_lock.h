#pragma once
#include "spinlock.h"
#include "tsc_clock.h"

namespace brook {

// A static record per acquisition site, linked only when diagnostics are enabled.
struct NvAuxLockSite {
    const char* file;
    const char* function;
    unsigned line;
    bool listed = false;
    NvAuxLockSite* next = nullptr;
    uint64_t contended = 0;
    uint64_t observedOwner = 0;
    uint64_t maxNs = 0;
    uint64_t hold[32]{};

    void RecordHold(uint64_t ns)
    {
        const unsigned log = ns ? 64u - unsigned(__builtin_clzll(ns)) : 0;
        __atomic_add_fetch(&hold[log < 32 ? log : 31], uint64_t{1}, __ATOMIC_RELAXED);
        // The shared AUX lock serializes hold updates.
        if (ns > __atomic_load_n(&maxNs, __ATOMIC_RELAXED))
            __atomic_store_n(&maxNs, ns, __ATOMIC_RELAXED);
    }
};

struct NvAuxLock {
    SpinLock gate;
    bool measuring = false;
    bool frameUnlock = false;
    bool importCache = false;
    bool imageImportCache = false;
    NvAuxLockSite* sites = nullptr;
    NvAuxLockSite* owner = nullptr;
    uint64_t acquiredNs = 0;

    bool FrameUnlocked() const { return __atomic_load_n(&frameUnlock, __ATOMIC_RELAXED); }
    void SetFrameUnlocked(bool on) { __atomic_store_n(&frameUnlock, on, __ATOMIC_RELAXED); }
    bool ImportCacheEnabled() const { return __atomic_load_n(&importCache, __ATOMIC_RELAXED); }
    void SetImportCache(bool on) { __atomic_store_n(&importCache, on, __ATOMIC_RELAXED); }
    // Set before display startup. Reset uses the image marker independently
    // of saved overrides and transient diagnostic changes.
    void SetImageImportCache(bool enabled) { __atomic_store_n(&imageImportCache, enabled, __ATOMIC_RELAXED); }
    bool ImageImportCache() const { return __atomic_load_n(&imageImportCache, __ATOMIC_RELAXED); }
    bool Measuring() const { return __atomic_load_n(&measuring, __ATOMIC_RELAXED); }
    void SetMeasuring(bool on) { __atomic_store_n(&measuring, on, __ATOMIC_RELAXED); }
    NvAuxLockSite* Sites() const { return __atomic_load_n(&sites, __ATOMIC_ACQUIRE); }

    void Register(NvAuxLockSite& site)
    {
        if (__atomic_exchange_n(&site.listed, true, __ATOMIC_RELAXED)) return;
        auto* head = Sites();
        do {
            site.next = head;
        } while (!__atomic_compare_exchange_n(&sites, &head, &site, true, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
    }

    void Acquired(NvAuxLockSite& site)
    {
        acquiredNs = ElapsedClockNs();
        __atomic_store_n(&owner, &site, __ATOMIC_RELEASE);
    }

    void Contended(NvAuxLockSite& site)
    {
        __atomic_add_fetch(&site.contended, uint64_t{1}, __ATOMIC_RELAXED);
        // Only the owner observed at contention. A handoff can occur during
        // this observation, so these counts do not measure wait duration.
        if (auto* observed = __atomic_load_n(&owner, __ATOMIC_ACQUIRE))
            __atomic_add_fetch(&observed->observedOwner, uint64_t{1}, __ATOMIC_RELAXED);
    }
};

template<class Wait>
inline void NvAuxAcquireWithWaitAt(NvAuxLock* lock, NvAuxLockSite& site, Wait wait)
{
    const bool measuring = lock->Measuring();
    if (measuring) lock->Register(site);
    auto& gate = lock->gate;
    const uint32_t ticket = __atomic_fetch_add(&gate.next, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&gate.serving, __ATOMIC_ACQUIRE) != ticket) {
        if (measuring) lock->Contended(site);
        wait(gate, ticket);
    }
    LockWatchAcquire(&gate, LockWatchKind::Spin);
    if (measuring) lock->Acquired(site);
}

inline void NvAuxAcquireAt(NvAuxLock* lock, NvAuxLockSite& site)
{
    NvAuxAcquireWithWaitAt(lock, site, [](SpinLock& gate, uint32_t ticket) {
        while (__atomic_load_n(&gate.serving, __ATOMIC_ACQUIRE) != ticket)
            __asm__ volatile("pause" ::: "memory");
    });
}

// A wait overrun reports while the caller still owns its unfinished work.
// Ticket locks require the waiter to acquire and release even after this report.
template<class Clock, class Report>
inline void NvAuxAcquireWatchAt(NvAuxLock* lock, NvAuxLockSite& site, uint64_t limit,
                                Clock now, Report report)
{
    NvAuxAcquireWithWaitAt(lock, site, [&](SpinLock& gate, uint32_t ticket) {
        const uint64_t start = now();
        bool reported = false;
        unsigned polls = 0;
        while (__atomic_load_n(&gate.serving, __ATOMIC_ACQUIRE) != ticket) {
            if (!reported && (++polls & 255u) == 0) {
                const uint64_t current = now();
                if (current >= start && current - start >= limit) {
                    reported = true;
                    report(current - start);
                }
            }
            __asm__ volatile("pause" ::: "memory");
        }
    });
}

inline bool NvAuxTryAcquireAt(NvAuxLock* lock, NvAuxLockSite& site)
{
    const bool measuring = lock->Measuring();
    if (measuring) lock->Register(site);
    const bool acquired = SpinLockTryAcquire(&lock->gate);
    if (measuring) {
        if (acquired) lock->Acquired(site);
        else lock->Contended(site);
    }
    return acquired;
}

inline void NvAuxRelease(NvAuxLock* lock)
{
    if (auto* owner = __atomic_load_n(&lock->owner, __ATOMIC_RELAXED)) {
        const uint64_t now = ElapsedClockNs();
        owner->RecordHold(now >= lock->acquiredNs ? now - lock->acquiredNs : 0);
        __atomic_store_n(&lock->owner, static_cast<NvAuxLockSite*>(nullptr), __ATOMIC_RELEASE);
    }
    SpinLockRelease(&lock->gate);
}

struct NvAuxHoldStats {
    uint64_t count, contended, observedOwner, maxNs, p99UpperNs;
};

inline NvAuxHoldStats NvAuxReadHoldStats(const NvAuxLockSite& site)
{
    NvAuxHoldStats result{};
    uint64_t hold[32];
    for (unsigned i = 0; i < 32; ++i) {
        hold[i] = __atomic_load_n(&site.hold[i], __ATOMIC_RELAXED);
        result.count += hold[i];
    }
    result.contended = __atomic_load_n(&site.contended, __ATOMIC_RELAXED);
    result.observedOwner = __atomic_load_n(&site.observedOwner, __ATOMIC_RELAXED);
    result.maxNs = __atomic_load_n(&site.maxNs, __ATOMIC_RELAXED);
    if (result.count) {
        const uint64_t rank = result.count - result.count / 100;
        uint64_t cumulative = 0;
        for (unsigned i = 0; i < 32; ++i) {
            cumulative += hold[i];
            if (cumulative < rank) continue;
            const uint64_t upper = (uint64_t{1} << i) - 1;
            result.p99UpperNs = i == 31 || result.maxNs < upper ? result.maxNs : upper;
            break;
        }
    }
    return result;
}
} // namespace brook

#define NvAuxAcquire(lock) do { \
    static ::brook::NvAuxLockSite site{__FILE__, __func__, __LINE__}; \
    ::brook::NvAuxAcquireAt(lock, site); \
} while (false)
#define NvAuxTryAcquire(lock) ({ \
    static ::brook::NvAuxLockSite site{__FILE__, __func__, __LINE__}; \
    ::brook::NvAuxTryAcquireAt(lock, site); \
})
