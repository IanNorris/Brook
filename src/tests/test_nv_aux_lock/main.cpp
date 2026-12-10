#include "nv_aux_lock.h"
#include "nv_ce_present_api.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace brook {
bool KvmClockAvailable() { return true; }
bool TscClockAvailable() { return false; }
uint64_t TscClockReadNs() { return 0; }
uint64_t ApicTickCount() { return 0; }
uint64_t KvmClockReadNs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
}

int main()
{
    using namespace brook;
    NvAuxLock lock;
    NvAuxLockSite hold{"test", "hold", 1}, submit{"test", "submit", 2}, poll{"test", "poll", 3};
    NvAuxAcquireAt(&lock, hold);
    NvAuxRelease(&lock);
    if (lock.Sites()) return 1;
    lock.SetMeasuring(true);
    NvAuxAcquireAt(&lock, hold);
    std::thread waiter([&] {
        NvAuxAcquireAt(&lock, submit);
        NvAuxRelease(&lock);
    });
    while (__atomic_load_n(&lock.gate.next, __ATOMIC_ACQUIRE) != 3) std::this_thread::yield();
    // Routine display health shares the gate but does not register a site,
    // queue a ticket or replace the active AUX owner.
    if (SpinLockTryAcquire(&lock.gate) ||
        __atomic_load_n(&lock.gate.next, __ATOMIC_RELAXED) != 3 ||
        __atomic_load_n(&lock.owner, __ATOMIC_RELAXED) != &hold) std::abort();
    if (NvAuxTryAcquireAt(&lock, poll)) std::abort();
    while (__atomic_load_n(&hold.observedOwner, __ATOMIC_RELAXED) != 2) std::this_thread::yield();
    lock.SetMeasuring(false);
    NvAuxRelease(&lock);
    waiter.join();
    if (NvAuxReadHoldStats(hold).count != 1 || NvAuxReadHoldStats(submit).count != 1 ||
        NvAuxReadHoldStats(poll).count != 0 || NvAuxReadHoldStats(poll).contended != 1 ||
        NvAuxReadHoldStats(submit).contended != 1 || NvAuxReadHoldStats(hold).observedOwner != 2) return 2;

    lock.SetMeasuring(true);
    auto* sites = lock.Sites();
    if (!SpinLockTryAcquire(&lock.gate) || lock.Sites() != sites ||
        __atomic_load_n(&lock.owner, __ATOMIC_RELAXED)) return 6;
    SpinLockRelease(&lock.gate);
    constexpr unsigned iterations = 25000;
    unsigned complete = 0;
    std::thread workers[6];
    for (auto& worker : workers) {
        worker = std::thread([&] {
            for (unsigned i = 0; i < iterations; ++i) {
                NvAuxAcquireAt(&lock, submit);
                ++complete;
                NvAuxRelease(&lock);
                if (NvAuxTryAcquireAt(&lock, poll)) NvAuxRelease(&lock);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    const auto stats = NvAuxReadHoldStats(submit);
    if (complete != 6 * iterations || stats.count != complete + 1 ||
        !stats.p99UpperNs || stats.p99UpperNs > stats.maxNs) return 3;

    // Simulate a renderer waiting for a CE ticket while submit enters the
    // same lock. The probe bookkeeping and the final result stay locked.
    std::atomic<unsigned> idle{0}, published{0};
    std::thread renderer([&] {
        for (unsigned ticket = 1; ticket <= 1000; ++ticket) {
            NvAuxAcquireAt(&lock, hold);
            const int result = NvCeWaitBetweenProbes(
                [&] {
                    if (__atomic_load_n(&lock.owner, __ATOMIC_RELAXED) != &hold) std::abort();
                    return published.load() == ticket ? 1 : 0;
                },
                [&] { NvAuxRelease(&lock); },
                [&] { NvAuxAcquireAt(&lock, hold); },
                [&] {
                    idle.store(ticket);
                    while (published.load() != ticket) std::this_thread::yield();
                });
            if (result != 1) std::abort();
            NvAuxRelease(&lock);
        }
    });
    for (unsigned ticket = 1; ticket <= 1000; ++ticket) {
        while (idle.load() != ticket) std::this_thread::yield();
        NvAuxAcquireAt(&lock, submit);
        published.store(ticket);
        NvAuxRelease(&lock);
    }
    renderer.join();

    // Contended reacquire reports before the owner releases, preserving
    // the original ticket and blocking other contenders from barging.
    NvAuxLock reacquire;
    NvAuxAcquireAt(&reacquire, hold);
    std::atomic<unsigned> reports{0};
    std::atomic<bool> acquired{false};
    std::thread present([&] {
        uint64_t now = 0;
        NvAuxAcquireWatchAt(&reacquire, submit, 100, [&] { return now += 10; },
                            [&](uint64_t waited) {
            if (waited != 100 || reports.fetch_add(1) != 0) std::abort();
        });
        acquired = true;
        NvAuxRelease(&reacquire);
    });
    while (!reports.load()) std::this_thread::yield();
    if (acquired.load() || SpinLockTryAcquire(&reacquire.gate) ||
        __atomic_load_n(&reacquire.gate.next, __ATOMIC_RELAXED) != 2) std::abort();
    NvAuxRelease(&reacquire);
    present.join();
    if (!acquired.load() || reports.load() != 1 || reacquire.Sites()) return 7;

    // The same slot address can survive a route or link recovery change.
    // Already completed DMA cannot then establish a fresh partial history.
    const NvCeFrameDestination destination{0x200000, 31, 11};
    if (!destination.Matches(0x200000, 31, 11) ||
        destination.Matches(0x400000, 31, 11) ||
        destination.Matches(0x200000, 32, 11) ||
        destination.Matches(0x200000, 31, 12)) return 8;

    NvAuxLockSite sample{"test", "histogram", 4};
    for (unsigned i = 0; i < 99; ++i) sample.RecordHold(8);
    sample.RecordHold(4096);
    const auto distribution = NvAuxReadHoldStats(sample);
    if (distribution.count != 100 || distribution.maxNs != 4096 ||
        distribution.p99UpperNs != 15) return 4;
    unsigned registered = 0;
    for (auto* site = lock.Sites(); site; site = site->next) ++registered;
    return registered == 3 ? 0 : 5;
}
