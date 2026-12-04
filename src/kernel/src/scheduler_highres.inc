// Included in scheduler.cpp with ready-lock, clock-event and dispatch helpers
// available. The ready lock serializes queue membership with task state; IRQs
// never retain a detached timer pointer across the lock or a context switch.
namespace {
constexpr unsigned HighresLocalCapacity = 128;
constexpr unsigned HighresExpiryBatch = 16;
struct HighresLocalQueue {
    HighresDeadlineQueue<Process::HighresWait, HighresLocalCapacity> timers;
    uint64_t earliest = 0; // published for local LAPIC programming, 0 means empty
};
HighresLocalQueue g_highres[MAX_CPUS];

void PublishHighresEarliest(HighresLocalQueue& queue)
{
    const uint64_t deadline = queue.timers.Earliest();
    __atomic_store_n(&queue.earliest, deadline == HighresNoDeadline ? 0 : deadline, __ATOMIC_RELEASE);
}
}

uint64_t SchedulerHighresEarliest(uint32_t cpu)
{
    const uint64_t first = __atomic_load_n(&g_highres[cpu].earliest, __ATOMIC_ACQUIRE);
    return first ? first : HighresNoDeadline;
}

#if defined(BROOK_HIGHRES_TRANSIENT)
HighresModeResult SchedulerRequestHighresMode(bool on, const uint64_t* expectedEpoch,
                                             uint64_t* admittedEpoch)
{
    // The admission check and heap insert below also hold this lock.
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    const auto result = ApicRequestHighresModeLocked(on, expectedEpoch, admittedEpoch);
    SchedLockRelease(g_readyLock, flags);
    return result;
}

HighresModeStatus SchedulerHighresModeStatus()
{
    // Serialize epochs with local and bridge requests. Independent LAPIC
    // acknowledgements can still arrive while the snapshot is being read.
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    const auto status = ApicHighresModeStatus();
    SchedLockRelease(g_readyLock, flags);
    return status;
}
#endif

static bool SchedulerArmHighresBlockLocked(Process* proc, uint64_t deadline, uint64_t fallbackTick)
{
    uint64_t now;
    if (!ApicReadHighresLocalClock(now)) {
        proc->wakeupTick = fallbackTick;
        return true;
    }
    if (now >= deadline) return false;

    const uint32_t cpu = ThisCpu();
    auto& queue = g_highres[cpu];
#if defined(BROOK_GPU_SUBMISSION_TIMING)
    proc->highresWait.irqNs = proc->highresWait.readyNs = 0;
#endif
    proc->highresWait.task = proc;
    proc->highresWait.cpu = static_cast<uint8_t>(cpu);
    if (!queue.timers.Insert(&proc->highresWait, deadline)) {
        proc->wakeupTick = fallbackTick;
        return true;
    }

    ProcessRef(proc);
    proc->wakeupTick = 0;
    if (deadline < SchedulerHighresEarliest(cpu)) {
        PublishHighresEarliest(queue);
        ApicAdvanceHighresDeadline(deadline);
    }
    return true;
}

static void SchedulerCancelHighresBlockLocked(Process* proc)
{
    auto& wait = proc->highresWait;
    if (!wait.position) return;
    auto& queue = g_highres[wait.cpu];
    const bool first = wait.position == 1;
    queue.timers.Remove(&wait);
    if (first) PublishHighresEarliest(queue);
    ProcessUnref(proc);
    // A remote cancellation can only move the head later. The already armed
    // IRQ on its owning CPU revalidates the current heap, including any new arm.
}

static bool SchedulerHighresWakeThrough(uint32_t cpu, uint64_t cutoff, [[maybe_unused]] uint64_t irqNs)
{
    const uint64_t earliest = SchedulerHighresEarliest(cpu);
    if (earliest == HighresNoDeadline || earliest > cutoff) return false;
    auto& queue = g_highres[cpu];
    unsigned ready = 0;
    WakeHint hints[HighresExpiryBatch];
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    for (unsigned i = 0; i < HighresExpiryBatch; ++i) {
        const uint64_t head = queue.timers.Earliest();
        if (head == HighresNoDeadline || head > cutoff) break;
        Process* proc = queue.timers.First().handle->task;
        if (proc->state != ProcessState::Blocked) {
            SchedulerCancelHighresBlockLocked(proc);
            continue;
        }
#if defined(BROOK_GPU_SUBMISSION_TIMING)
        if (irqNs && ProfilerFrameTraceActive()) proc->highresWait.irqNs = irqNs;
#endif
        if (__atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) != -1) {
            // Its stack is still live. The post-switch path consumes this
            // latch before another block generation on the same task exists.
            __atomic_store_n(&proc->pendingWakeup, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&proc->wakeAfterSwitch, true, __ATOMIC_RELEASE);
            SchedulerCancelHighresBlockLocked(proc);
            continue;
        }
        hints[ready++] = SchedulerWakeHint(proc);
        SchedulerMakeReadyLocked(proc); // cancels the head and drops its ref
    }
    SchedLockRelease(g_readyLock, flags);
    for (unsigned i = 0; i < ready; ++i) KickIdleCpu(hints[i]);
    return ready != 0;
}

bool SchedulerHighresExpire(uint32_t cpu, uint64_t now)
{
    return SchedulerHighresWakeThrough(cpu, now, now);
}

bool SchedulerHighresClockFallback(uint32_t cpu)
{
    // No valid clock for reporting expiry. Wake existing wait generations so
    // each syscall can recheck its condition and retry using its coarse hint.
    // The regular LAPIC interrupts drain further batches if still unstable.
    return SchedulerHighresWakeThrough(cpu, HighresNoDeadline, 0);
}

void SchedulerHighresDispatchIdle(uint32_t cpu)
{
    Process* cur = g_perCpu[cpu].currentProcess;
    if (!cur || cur != g_perCpu[cpu].idleProcess || ReadyHintEmpty()) return;
    const uint64_t flags = SchedLockAcquire(g_readyLock, "irq-highres-idle-dispatch");
    if (Process* next = PickNextLocked(cpu)) {
        DoSwitch(cur, next, /* requeueOld */ false, /* holdingReadyLock */ true);
    } else {
        SchedLockRelease(g_readyLock, flags);
    }
}
