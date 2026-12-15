// Lost-wakeup regression test for KMutex, KRwLock (task #90) and KSemaphore
// (task #91) waiters.
//
// A task that has already published itself on another wait queue (futex, poll,
// pipe) may take a contended kernel lock before it blocks for that outer wait.
// Its outer wake can then land while it waits for the lock. The lock grant and
// the outer wake must both survive: the grant ends the lock wait, and the outer
// wake must still be latched when the lock call returns, or the outer
// SchedulerBlock sleeps forever (the outer waker has already dequeued it).
//
// Deterministic and single-threaded: the real scheduler block/unblock bodies
// (scheduler_block.inc, scheduler_unblock.inc) and the real kmutex.cpp and
// krwlock.cpp run unchanged. The test drives the wakes from three points of a
// wait: just before admission (the task is still Running), while it is Blocked
// but its CPU has not finished switching it out (wakes are deferred), and
// after it has left the CPU (wakes make it Ready). Every order of "outer wake"
// and "grant" at those points is checked, and so is "grant only", which must
// leave no latch behind. A wait must also never return before its grant: a
// semaphore waiter that returned on an unrelated wake stayed queued, so the
// next Signal went to a task no longer waiting and its next Wait linked it
// behind itself.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <string>

#include "process.h"
#include "scheduler.h"
#include "sync/kmutex.h"
#include "sync/krwlock.h"
#include "sync/ksemaphore.h"

namespace brook {

// ---- Stubs the real block/unblock bodies need (one CPU) --------------------
struct SchedLock {};
static SchedLock g_readyLock, g_allProcLock;
static uint64_t SchedLockAcquire(SchedLock&) { return 0; }
static void SchedLockRelease(SchedLock&, uint64_t) {}
static struct { Process* currentProcess = nullptr; } g_perCpu[1];
static unsigned ThisCpu() { return 0; }
static uint64_t BlockHostSaveIrq() { return 0; }
static void BlockHostRestoreIrq(uint64_t) {}
static void BlockHostBeforeReadyLock(Process* p);
static void ReadyQueueRemoveLocked(Process*) {}
static void ReadyQueueInsertLocked(Process*) {}
static void SchedTrace(Process*, unsigned) {}
enum : unsigned { STR_BLOCK, STR_BLOCK_SKIP, STR_READY_UNBLOCK, STR_UNBLOCK_DEFER_RR, STR_UNBLOCK_DEFER_CPU };
static void YieldPolicy(void*, uint16_t) {}
static struct { void (*VoluntaryYield)(void*, uint16_t) = YieldPolicy; } ops;
static auto* g_schedOps = &ops;
static void* g_schedState = nullptr;
static void SchedulerYield();
[[noreturn]] static void KernelPanic(const char* format, ...) {
    std::fprintf(stderr, "panic: %s\n", format);
    std::abort();
}
[[maybe_unused]] static uint64_t ProcessPendingSignals(Process*) { return 0; }
[[maybe_unused]] static uint64_t PosixTimerPending(Process*) { return 0; }
static bool SchedulerArmHighresBlockLocked(Process*, uint64_t, uint64_t) { return true; }
static void SchedulerCancelHighresBlockLocked(Process*) {}
static void NotifyParentGroupLocked(Process*) {}
struct WakeHint {};
static WakeHint SchedulerWakeHint(Process*) { return {}; }
static void KickIdleCpu(WakeHint) {}
static uint64_t ApicTickCount() { return 1; }
static struct {
    bool Watching(uint32_t, uint64_t) { return false; }
    void Deadline(uint32_t, uint64_t, uint64_t, uint64_t) {}
} g_readyLatency;
static void SchedulerKernelRegionEnterStub(Process* p) { ++p->depth; }
static void SchedulerKernelRegionLeaveStub(Process* p) { --p->depth; }
#define SchedulerKernelRegionEnter SchedulerKernelRegionEnterStub
#define SchedulerKernelRegionLeave SchedulerKernelRegionLeaveStub
#define BROOK_SCHED_BLOCK_HOST_TEST
#include "scheduler_block.inc"
#include "scheduler_unblock.inc"
#undef SchedulerKernelRegionEnter
#undef SchedulerKernelRegionLeave

// The lock code's view of the scheduler.
static Process* g_current = nullptr;
Process* SchedulerCurrentProcess() { return g_current; }
void SchedulerKernelRegionEnter(Process* p) { ++p->depth; }
void SchedulerKernelRegionLeave(Process* p) { --p->depth; }

}  // namespace brook

using namespace brook;

namespace {

// ---- Scenario driver --------------------------------------------------------
// Where in the waiter's SchedulerBlock an action runs.
enum class Point { BeforeAdmission, OnCpu, OffCpu };
struct Step {
    Point point;
    std::function<void()> action;
};
std::deque<Step> g_steps;
Process* g_waiter = nullptr;
bool g_failed = false;

void RunSteps(Point point) {
    while (!g_steps.empty() && g_steps.front().point == point) {
        auto action = g_steps.front().action;
        g_steps.pop_front();
        action();
    }
}

}  // namespace

namespace brook {
static void BlockHostBeforeReadyLock(Process*) { RunSteps(Point::BeforeAdmission); }

// The waiter's CPU switches away: first the window in which the task is Blocked
// but still on its CPU, then the switch-out completes, the dispatcher consumes
// a deferred wake, and finally wakes that find the task off its CPU.
static void SchedulerYield() {
    Process* p = g_perCpu[0].currentProcess;
    RunSteps(Point::OnCpu);
    p->runningOnCpu = -1;
    SchedulerConsumeDeferredWake(p, ApicTickCount(), true);
    RunSteps(Point::OffCpu);
    if (p->state != ProcessState::Ready) {
        std::fprintf(stderr, "  waiter left Blocked with no wake: it would sleep forever\n");
        std::exit(1);
    }
    p->state = ProcessState::Running;
    p->runningOnCpu = 0;
}
}  // namespace brook

namespace {

// RwWriteAfterReader: the owner holds a read lock, the waiter is a writer, and the grant is
// KRwLockReadUnlock handing the lock to it (the other writer grant path).
enum class LockKind { Mutex, RwRead, RwWrite, RwWriteAfterReader, Semaphore };
const char* Name(LockKind kind) {
    switch (kind) {
    case LockKind::Mutex: return "KMutex";
    case LockKind::RwRead: return "KRwLock read";
    case LockKind::RwWrite: return "KRwLock write";
    case LockKind::RwWriteAfterReader: return "KRwLock wr/rd";
    case LockKind::Semaphore: return "KSemaphore";
    }
    return "?";
}

struct Fixture {
    KMutex mutex{};
    KRwLock rw{};
    KSemaphore semaphore{};
    Process owner{}, waiter{};
    LockKind kind;

    explicit Fixture(LockKind lockKind) : kind(lockKind) {
        KMutexInit(&mutex);
        KRwLockInit(&rw);
        KSemaphoreInit(&semaphore, 0);  // no permits: the waiter must wait for a Signal
        owner.pid = 10; owner.incarnation = 100;
        waiter.pid = 11; waiter.incarnation = 101;
        waiter.runningOnCpu = 0;
        g_perCpu[0].currentProcess = &waiter;
        g_waiter = &waiter;
        g_current = &owner;
        if (kind == LockKind::Mutex) KMutexLock(&mutex);
        else if (kind == LockKind::RwWriteAfterReader) KRwLockReadLock(&rw);
        else if (kind != LockKind::Semaphore) KRwLockWriteLock(&rw);
        g_current = &waiter;
    }
    // The owner releases from "another CPU" while the waiter is inside SchedulerBlock.
    void Grant() {
        Process* previous = g_current;
        g_current = &owner;
        if (kind == LockKind::Mutex) KMutexUnlock(&mutex);
        else if (kind == LockKind::Semaphore) KSemaphoreSignal(&semaphore);
        else if (kind == LockKind::RwWriteAfterReader) KRwLockReadUnlock(&rw);
        else KRwLockWriteUnlock(&rw);
        g_current = previous;
    }
    // An outer waker (futex/poll/pipe) wakes the waiter the usual way: latch, then unblock.
    void OuterWake() {
        __atomic_store_n(&waiter.pendingWakeup, 1, __ATOMIC_RELEASE);
        SchedulerUnblock(&waiter);
    }
    void Lock() {
        if (kind == LockKind::Mutex) KMutexLock(&mutex);
        else if (kind == LockKind::RwRead) KRwLockReadLock(&rw);
        else if (kind == LockKind::Semaphore) KSemaphoreWait(&semaphore);
        else KRwLockWriteLock(&rw);   // RwWrite and RwWriteAfterReader
    }
    void Unlock() {
        if (kind == LockKind::Mutex) KMutexUnlock(&mutex);
        else if (kind == LockKind::RwRead) KRwLockReadUnlock(&rw);
        else if (kind == LockKind::Semaphore) KSemaphoreSignal(&semaphore);
        else KRwLockWriteUnlock(&rw);   // RwWrite and RwWriteAfterReader
    }
    bool Holds() const {
        if (kind == LockKind::Mutex) return mutex.owner == &waiter && mutex.ownerIncarnation == waiter.incarnation;
        if (kind == LockKind::RwRead) return rw.readerCount == 1 && !rw.writerActive;
        // The Signal's permit was handed to the waiter: none left over, and the
        // waiter is off the queue (a waiter returning while still queued would be
        // linked behind itself by its next wait).
        if (kind == LockKind::Semaphore)
            return semaphore.count == 0 && !semaphore.waitHead && !semaphore.waitTail;
        // RwWrite and RwWriteAfterReader: the waiter ended up the exclusive writer.
        return rw.writerActive == 1 && rw.readerCount == 0;
    }
};

// One scenario: steps run at their points; `outer` says whether an outer wake
// happened, so the latch must be set (true) or clear (false) when Lock returns.
void Scenario(LockKind kind, const std::string& name, bool outerBeforeLock, bool outer,
              std::function<void(Fixture&)> plan) {
    Fixture fixture(kind);
    g_steps.clear();
    plan(fixture);
    if (outerBeforeLock) __atomic_store_n(&fixture.waiter.pendingWakeup, 1, __ATOMIC_RELEASE);
    fixture.Lock();
    const bool held = fixture.Holds();
    const uint32_t latch = __atomic_load_n(&fixture.waiter.pendingWakeup, __ATOMIC_ACQUIRE);
    const uint32_t grantLatch = __atomic_load_n(&fixture.waiter.syncGrantWakeup, __ATOMIC_ACQUIRE);
    const bool ok = held && g_steps.empty() && latch == (outer ? 1u : 0u) && grantLatch == 0;
    std::printf("%s %-13s %-44s latch=%u grantLatch=%u%s\n", ok ? "ok  " : "FAIL", Name(kind), name.c_str(), latch,
                grantLatch, held ? "" : " (not granted: returned without the lock/permit, or still queued)");
    if (!ok) {
        g_failed = true;
        if (outer && latch == 0)
            std::printf("     lost wakeup: the outer wake was consumed by the lock wait\n");
        if (!outer && latch != 0)
            std::printf("     stray latch: a grant-only wait left the wake latch set\n");
    }
    fixture.Unlock();
}

}  // namespace

int main() {
    for (LockKind kind : {LockKind::Mutex, LockKind::RwRead, LockKind::RwWrite, LockKind::RwWriteAfterReader,
                          LockKind::Semaphore}) {
        auto grant = [](Fixture& f) { return [&f] { f.Grant(); }; };
        auto outer = [](Fixture& f) { return [&f] { f.OuterWake(); }; };

        Scenario(kind, "outer latch set before the lock call", true, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grant(f)});
        });
        Scenario(kind, "outer then grant, before admission", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::BeforeAdmission, outer(f)});
            g_steps.push_back({Point::BeforeAdmission, grant(f)});
        });
        Scenario(kind, "grant then outer, before admission", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::BeforeAdmission, grant(f)});
            g_steps.push_back({Point::BeforeAdmission, outer(f)});
        });
        Scenario(kind, "outer then grant, still on CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, outer(f)});
            g_steps.push_back({Point::OnCpu, grant(f)});
        });
        Scenario(kind, "grant then outer, still on CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, grant(f)});
            g_steps.push_back({Point::OnCpu, outer(f)});
        });
        Scenario(kind, "outer then grant, off CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, outer(f)});
            g_steps.push_back({Point::OffCpu, grant(f)});
        });
        Scenario(kind, "grant then outer, off CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grant(f)});
            g_steps.push_back({Point::OffCpu, outer(f)});
        });
        Scenario(kind, "outer alone (re-block), then grant", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, outer(f)});
            // The first wait ends without a grant; the waiter re-blocks. The marker
            // stops the first yield's steps, so the grant lands in the second wait.
            g_steps.push_back({Point::BeforeAdmission, [] {}});
            g_steps.push_back({Point::OffCpu, grant(f)});
        });
        Scenario(kind, "grant only, before admission", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::BeforeAdmission, grant(f)});
        });
        Scenario(kind, "grant only, still on CPU", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, grant(f)});
        });
        Scenario(kind, "grant only, off CPU", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grant(f)});
        });

        // Scenarios that separate the two latches: a raw pendingWakeup with no unblock, a grant
        // latched without delivery, a deferred or scanned wake, a due timer. They fail a lock
        // or scheduler that lets a grant clear the outer latch, or treats any wake as a grant
        // just because the grant latch is set.
        auto rawLatch = [](Fixture& f) { return [&f] { __atomic_store_n(&f.waiter.pendingWakeup, 1, __ATOMIC_RELEASE); }; };
        auto scan = [](Fixture& f) { return [&f] { SchedulerConsumeDeferredWake(&f.waiter, ApicTickCount(), false); }; };
        auto grantNoUnblock = [](Fixture& f) { return [&f] { auto m=f.waiter.magic; f.waiter.magic=0; f.Grant(); f.waiter.magic=m; }; };
        Scenario(kind, "outer on CPU, grant off CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, outer(f)}); g_steps.push_back({Point::OffCpu, grant(f)}); });
        Scenario(kind, "grant on CPU, outer off CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, grant(f)}); g_steps.push_back({Point::OffCpu, outer(f)}); });
        Scenario(kind, "outer before adm, reblock, grant on CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::BeforeAdmission, outer(f)}); g_steps.push_back({Point::OnCpu, grant(f)}); });
        Scenario(kind, "raw latch off CPU then grant off CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, rawLatch(f)}); g_steps.push_back({Point::OffCpu, grant(f)}); });
        Scenario(kind, "raw latch on CPU then grant on CPU", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OnCpu, rawLatch(f)}); g_steps.push_back({Point::OnCpu, grant(f)}); });
        Scenario(kind, "grant latch only, scan delivers", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grantNoUnblock(f)}); g_steps.push_back({Point::OffCpu, scan(f)}); });
        Scenario(kind, "grant latch + raw latch, scan delivers", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grantNoUnblock(f)}); g_steps.push_back({Point::OffCpu, rawLatch(f)}); g_steps.push_back({Point::OffCpu, scan(f)}); });
        Scenario(kind, "raw latch, scan, then grant (Ready)", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, rawLatch(f)}); g_steps.push_back({Point::OffCpu, scan(f)}); g_steps.push_back({Point::OffCpu, grant(f)}); });
        Scenario(kind, "grant latch, timer due, scan", false, true, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grantNoUnblock(f)}); g_steps.push_back({Point::OffCpu, [&f]{ f.waiter.wakeupTick=1; }}); g_steps.push_back({Point::OffCpu, scan(f)}); });
        Scenario(kind, "grant twice-delivered (unblock after scan)", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grantNoUnblock(f)}); g_steps.push_back({Point::OffCpu, scan(f)}); g_steps.push_back({Point::OffCpu, [&f]{ SchedulerUnblockGrant(&f.waiter); }}); });
        Scenario(kind, "grant only, off CPU", false, false, [&](Fixture& f) {
            g_steps.push_back({Point::OffCpu, grant(f)});
        });
    }
    if (g_failed) {
        std::puts("LOCK WAKE LATCH FAIL");
        return 1;
    }
    std::puts("LOCK WAKE LATCH PASS outer wakes survive a contended KMutex/KRwLock/KSemaphore wait; grants leave no latch");
    return 0;
}
