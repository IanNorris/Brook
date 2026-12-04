#include <cassert>
#include <cstdint>
#include "../../kernel/src/highres_runtime.h"

namespace brook {
namespace {
constexpr unsigned MAX_CPUS = 2;
enum class ProcessState { Running, Blocked, Stopped, Ready };
struct Process {
    struct HighresWait { Process* task; uint16_t position; uint8_t cpu; } highresWait{};
    ProcessState state = ProcessState::Running;
    uint64_t wakeupTick = 0;
    int runningOnCpu = -1;
    unsigned refs = 0;
    bool pendingWakeup = false;
    bool wakeAfterSwitch = false;
};
struct Cpu { Process* currentProcess; Process* idleProcess; } g_perCpu[MAX_CPUS];
struct WakeHint {};
unsigned g_readyLock, cpu, kicks, switches;
uint64_t clockNow, programmed;
bool precise = true;
Process* readyTask;

uint64_t SchedLockAcquire(unsigned& lock, const char* = nullptr) { assert(lock == 0); ++lock; return 512; }
void SchedLockRelease(unsigned& lock, uint64_t flags) { assert(lock == 1 && flags == 512); --lock; }
uint32_t ThisCpu() { return cpu; }
bool ApicReadHighresLocalClock(uint64_t& now) { now = clockNow; return precise; }
void ApicAdvanceHighresDeadline(uint64_t deadline) { programmed = deadline; }
void ProcessRef(Process* proc) { ++proc->refs; }
void ProcessUnref(Process* proc) { assert(proc->refs); --proc->refs; }
WakeHint SchedulerWakeHint(Process*) { return {}; }
void KickIdleCpu(WakeHint) { assert(!g_readyLock); ++kicks; }
bool ReadyHintEmpty() { return readyTask == nullptr; }
Process* PickNextLocked(uint32_t) { assert(g_readyLock); return readyTask; }
void DoSwitch(Process*, Process*, bool requeue, bool holding) {
    assert(!requeue && holding && g_readyLock); ++switches;
    --g_readyLock; readyTask = nullptr;
}
void SchedulerMakeReadyLocked(Process* proc);
}

#include "../../kernel/src/scheduler_highres.inc"

namespace {
void SchedulerMakeReadyLocked(Process* proc) {
    assert(g_readyLock && proc->state == ProcessState::Blocked);
    SchedulerCancelHighresBlockLocked(proc);
    proc->state = ProcessState::Ready;
    readyTask = proc;
}

bool Arm(Process& proc, uint64_t deadline, uint64_t fallbackTick = 700) {
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    const bool sleep = SchedulerArmHighresBlockLocked(&proc, deadline, fallbackTick);
    if (sleep) proc.state = ProcessState::Blocked;
    SchedLockRelease(g_readyLock, flags);
    return sleep;
}

void Cancel(Process& proc) {
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    SchedulerCancelHighresBlockLocked(&proc);
    SchedLockRelease(g_readyLock, flags);
}
}
}

int main()
{
    using namespace brook;
    // A deadline-only interrupt cannot advance housekeeping or the watchdog
    // heartbeat, including when the stable clock was lost before delivery.
    assert(HighresCoarseTickDue(0, 0));
    assert(!HighresCoarseTickDue(1000000, 300000));
    assert(!HighresCoarseTickDue(1000000, 999999));
    assert(HighresCoarseTickDue(1000000, 1000000));
    assert(HighresCoarseTickDue(1000000, 1300000));
    assert(HighresNextBoundary(1000, 999) == 1000);
    assert(HighresNextBoundary(1000, 1000) == 1001000);
    assert(HighresNextBoundary(1000, 3501000) == 4001000);
    assert(HighresLapicCount(1000, 11000, 16000) == 160);
    assert(HighresLapicCount(1000, 800, 16000) == 48);
    assert(HighresLapicCount(1000, 2000000, 16000) == 16000);

    using Action = HighresTimerAction;
    auto handover = HighresPlanIrq(1000000, 450000, false, true, 450000);
    assert(handover.action == Action::KeepOneShot && !handover.coarseTick);
    handover = HighresPlanIrq(1000000, 1000000, false, true, 1000100);
    assert(handover.action == Action::RestorePeriodic && handover.coarseTick);
    handover = HighresPlanIrq(0, HighresNoDeadline, false, true, 2000100);
    assert(handover.action == Action::KeepPeriodic && handover.coarseTick);
    handover = HighresPlanIrq(0, HighresNoDeadline, true, true, 3000100);
    assert(handover.action == Action::BeginOneShot && handover.coarseTick);
    handover = HighresPlanIrq(1000000, 450000, false, false, 0);
    assert(handover.action == Action::RestorePeriodic && !handover.coarseTick);
    assert(HighresPeriodicRemainderNs(12000, 16000) == 750000);
    assert(HighresPeriodicRemainderNs(16000, 16000) == HighresPeriodNs);

    // The timer can carry several deadline IRQs across a transition without
    // advancing the coarse scheduler phase an extra time.
    const auto enter = HighresPlanIrq(0, HighresNoDeadline, true, true, 1000000);
    const auto beforeOffDeadline = HighresPlanIrq(2000000, 1250000, true, true, 1250000);
    const auto afterOffDeadline = HighresPlanIrq(2000000, 1500000, false, true, 1500000);
    const auto leave = HighresPlanIrq(2000000, 2000000, false, true, 2000000);
    const auto next = HighresPlanIrq(0, HighresNoDeadline, false, true, 3000000);
    assert(enter.coarseTick && !beforeOffDeadline.coarseTick && !afterOffDeadline.coarseTick);
    assert(leave.coarseTick && next.coarseTick && leave.action == Action::RestorePeriodic);


    const auto on = HighresModeRequest(7, true);
    const auto off = HighresModeRequest(8, false);
    const uint64_t bootEpoch = 0, firstEpoch = 7, replacedEpoch = 8;
    assert(HighresModeMatches(HighresModeRequest(0, true), &bootEpoch));
    assert(HighresModeMatches(on, &firstEpoch));
    assert(!HighresModeMatches(off, &firstEpoch)); // bridge replaced the local intent
    assert(HighresModeMatches(off, &replacedEpoch) && HighresModeMatches(off, nullptr));
    assert(HighresModeNext(on, true) == on && HighresModeNext(off, false) == off);
    assert(HighresModeNext(on, false) == off);
    assert(HighresModeNext(off, true) == HighresModeRequest(9, true)); // no stale on ACK
    HighresModeTotals acks{};
    acks.Observe(off, HighresModeAck(on, HighresTimerMode::OneShot));
    acks.Observe(off, HighresModeAck(off, HighresTimerMode::Periodic));
    assert(acks.participants == 2 && acks.pending == 1 && acks.periodic == 1);
    acks = {};
    acks.Observe(off, HighresModeAck(off, HighresTimerMode::ClockFallback));
    acks.Observe(off, HighresModeAck(off, HighresTimerMode::Periodic));
    assert(!acks.pending && acks.periodic == 2 && acks.clockFallback == 1);
    acks = {};
    acks.Observe(on, HighresModeAck(on, HighresTimerMode::ClockFallback));
    acks.Observe(on, HighresModeAck(on, HighresTimerMode::OneShot));
    assert(acks.pending == 1 && acks.oneShot == 1 && acks.clockFallback == 1);

    Process task, idle, later, owned;
    g_perCpu[0] = {&idle, &idle};
    clockNow = 200;
    assert(!Arm(task, 199));
    assert(Arm(task, 300));
    assert(Arm(later, 420));
    assert(programmed == 300 && SchedulerHighresEarliest(0) == 300);
    assert(task.refs == 1 && !task.wakeupTick);
    assert(!SchedulerHighresExpire(0, 299));

    cpu = 1;
    Cancel(task); // e.g. stop, exit or ordinary wake from another CPU
    assert(SchedulerHighresEarliest(0) == 420 && !task.refs);
    assert(Arm(task, 310)); // later block on a different CPU
    assert(!SchedulerHighresExpire(0, 300)); // old hardware IRQ observes no old waiter
    assert(!SchedulerHighresExpire(0, 310));
    assert(SchedulerHighresExpire(1, 312));
    assert(task.state == ProcessState::Ready && !task.refs && kicks == 1);
    assert(SchedulerHighresEarliest(1) == HighresNoDeadline);
    SchedulerHighresDispatchIdle(0);
    assert(switches == 1);

    cpu = 0;
    owned.runningOnCpu = 0;
    assert(Arm(owned, 350));
    assert(!SchedulerHighresExpire(0, 350));
    assert(owned.state == ProcessState::Blocked && owned.pendingWakeup && owned.wakeAfterSwitch);
    assert(!owned.refs && SchedulerHighresEarliest(0) == 420);
    assert(SchedulerHighresExpire(0, 500));
    assert(!later.refs && SchedulerHighresEarliest(0) == HighresNoDeadline);

    Process queued[129];
    for (auto& proc : queued) assert(Arm(proc, 5000));
    assert(queued[127].refs == 1 && !queued[127].wakeupTick);
    assert(!queued[128].refs && queued[128].wakeupTick == 700);
    precise = false;
    const auto beforeCoarseBatch = programmed;
    assert(SchedulerHighresExpire(0, 5010));
    assert(programmed == beforeCoarseBatch);
    assert(SchedulerHighresEarliest(0) == 5000); // remaining work stays armed after bounded batch
    unsigned armed = 0;
    for (auto& proc : queued) {
        armed += proc.refs;
        Cancel(proc);
    }
    assert(armed == 128 - 16);
    precise = true;
    assert(Arm(task, 6000) && task.refs == 1);
    precise = false; // a CPU that was admitted loses its stable clock flag
    assert(SchedulerHighresClockFallback(0));
    assert(task.state == ProcessState::Ready && !task.refs && !task.highresWait.position);
    assert(!SchedulerHighresClockFallback(0)); // stale notices cannot wake a replacement block
    assert(Arm(task, 6000) && task.wakeupTick == 700 && !task.refs);
    assert(!SchedulerHighresExpire(0, 6000));
    precise = true;
    assert(Arm(task, 7000));
    assert(!SchedulerHighresExpire(0, 6000));
    assert(SchedulerHighresExpire(0, 7000) && !task.refs);

    // Old absolute waits survive periodic restoration without becoming coarse
    // relative waits or disabling cancellation under scheduler ownership.
    Process longWait, finiteBefore, newWait, eventWins, timerWins;
    constexpr uint64_t far = 3600ULL * 1000000000;
    assert(Arm(longWait, far));
    assert(Arm(finiteBefore, 1700000));
    assert(Arm(eventWins, 2100000));
    assert(Arm(timerWins, 2200000));
    const auto beforeOff = programmed;
    precise = false;
    assert(Arm(newWait, 1600000, 432) && !newWait.refs && newWait.wakeupTick == 432);
    const auto restores = HighresPlanIrq(1000000, 1000000, false, true, 1000000);
    assert(restores.action == Action::RestorePeriodic && restores.coarseTick);
    assert(!SchedulerHighresExpire(0, 1699999));
    assert(SchedulerHighresExpire(0, 2000000) && finiteBefore.state == ProcessState::Ready);
    const unsigned beforeRaces = kicks;
    // Deterministically exercise both lock orders for a remote event wake.
    const auto signal = [](Process& waiter) {
        const auto flags = SchedLockAcquire(g_readyLock);
        const bool blocked = waiter.state == ProcessState::Blocked;
        if (blocked) SchedulerMakeReadyLocked(&waiter);
        SchedLockRelease(g_readyLock, flags);
        if (blocked) KickIdleCpu(WakeHint{});
    };
    cpu = 1;
    signal(eventWins);
    assert(!SchedulerHighresExpire(0, 2100000) && !eventWins.refs);
    assert(eventWins.state == ProcessState::Ready);
    assert(SchedulerHighresExpire(0, 2200000));
    signal(timerWins);
    assert(kicks == beforeRaces + 2 && !timerWins.refs && programmed == beforeOff);
    assert(SchedulerHighresEarliest(0) == far && longWait.refs == 1);

    cpu = 0;
    precise = true;
    const auto restarts = HighresPlanIrq(0, HighresNoDeadline, true, true, 3000000);
    assert(restarts.action == Action::BeginOneShot && restarts.coarseTick);
    assert(SchedulerHighresEarliest(0) == far && !SchedulerHighresExpire(0, far - 1));
    assert(SchedulerHighresExpire(0, far) && !longWait.refs);
    assert(!SchedulerHighresExpire(0, far));

}
