// What a wake delivers, so the two wake latches stay apart (task #90).
enum class WakeKind : uint8_t {
    General,    // any ordinary wake: delivered by clearing pendingWakeup
    LockGrant,  // a KMutex/KRwLock grant or KSemaphore permit: delivered by clearing syncGrantWakeup only
};

static void SchedulerMakeReadyLockedAs(Process* proc, WakeKind kind)
{
    __atomic_store_n(&proc->resumePending, false, __ATOMIC_RELEASE);
    __atomic_store_n(&proc->wakeAfterSwitch, false, __ATOMIC_RELEASE);
    proc->waitingForBlockIo = false;
    SchedulerCancelHighresBlockLocked(proc);
    proc->state = ProcessState::Ready;
    const uint64_t wakeDeadline=proc->wakeupTick;
    proc->wakeupTick = 0;
    // Deliver only this wake's latch. A grant leaves pendingWakeup (an outer wake
    // may be latched there, its own unblock still to come); an ordinary wake
    // leaves syncGrantWakeup, which tells the lock waiter that something other
    // than its grant woke it, so it re-asserts pendingWakeup for its outer wait.
    if (kind == WakeKind::LockGrant)
        __atomic_store_n(&proc->syncGrantWakeup, 0, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);
    SchedTrace(proc, STR_READY_UNBLOCK);
#if defined(BROOK_GPU_SUBMISSION_TIMING) && !defined(BROOK_SCHED_BLOCK_HOST_TEST)
    ProfilerTraceReady(proc);
#endif
    ReadyQueueInsertLocked(proc);
#if defined(BROOK_GPU_SUBMISSION_TIMING)
    if (proc->highresWait.irqNs) {
        uint64_t now;
        if (ApicReadHighresLocalClock(now)) proc->highresWait.readyNs = now;
    }
#endif
    if(wakeDeadline && g_readyLatency.Watching(proc->pid,proc->incarnation))
        g_readyLatency.Deadline(proc->pid,proc->incarnation,wakeDeadline,ApicTickCount());
}

[[maybe_unused]] static void SchedulerMakeReadyLocked(Process* proc) { SchedulerMakeReadyLockedAs(proc, WakeKind::General); }

// Recheck the wake reason while holding the ready lock. A timer scan can
// retain a task across dispatch and must not wake its next unrelated wait.
[[maybe_unused]] static bool SchedulerConsumeDeferredWake(Process* proc, uint64_t now, bool afterSwitch)
{
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    bool ready = false;
    if (__atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) == -1) {
        WakeKind kind = WakeKind::General;
        if (proc->state == ProcessState::Blocked) {
            // Every ordinary deferred wake also latches pendingWakeup (timers by
            // their deadline); a lock grant latches only syncGrantWakeup. When
            // the grant is the sole reason, deliver it as a grant. Otherwise
            // deliver an ordinary wake and leave the grant latch as evidence of
            // it for the lock waiter (task #90).
            const bool generalWake = __atomic_load_n(&proc->pendingWakeup, __ATOMIC_ACQUIRE);
            const bool grantWake = __atomic_load_n(&proc->syncGrantWakeup, __ATOMIC_ACQUIRE);
            const bool timerWake = !afterSwitch && proc->wakeupTick && now >= proc->wakeupTick;
            if (afterSwitch)
                ready = __atomic_load_n(&proc->wakeAfterSwitch, __ATOMIC_ACQUIRE);
            else
                ready = generalWake || grantWake || timerWake;
            if (grantWake && !generalWake && !timerWake)
                kind = WakeKind::LockGrant;
        } else if (proc->state == ProcessState::Stopped) {
            ready = __atomic_load_n(&proc->resumePending, __ATOMIC_ACQUIRE);
        }
        if (ready)
            SchedulerMakeReadyLockedAs(proc, kind);
    }
    // Copy placement hints while the ready lock still orders this wake.
    const auto wakeHint = SchedulerWakeHint(proc);
    SchedLockRelease(g_readyLock, flags);
    if (ready)
        KickIdleCpu(wakeHint);
    return ready;
}

// Production unblock/continue body shared with deterministic ownership tests.
static void SchedulerUnblockInternal(Process* proc, bool continued, WakeKind kind = WakeKind::General)
{
#ifdef BROOK_SCHED_BLOCK_HOST_TEST
    if (!proc) return;
#else
    uint64_t procAddr = reinterpret_cast<uint64_t>(proc);
    if (!proc || (procAddr >> 47) != 0x1FFFFULL)
        return;
#endif
    if (proc->magic != PROCESS_MAGIC)
        return;

    uint64_t rlf4 = SchedLockAcquire(g_readyLock);
    // Job-control resumption is separate from ordinary signal notification.
    // Decide under this lock, not via the sender's unlocked state snapshot.
    // An ignored/default SIGCONT must not wake an unrelated blocked syscall
    // or leave a wake latch on an already Running/Ready process.
    if (continued && proc->state != ProcessState::Stopped) {
        SchedLockRelease(g_readyLock, rlf4);
        return;
    }
    // Pipe/timer/lock wakeups are not SIGCONT. They must not silently resume
    // a job-control stop; terminal cancellation may resume an operation owner.
    if (proc->state == ProcessState::Stopped && !continued && !proc->terminalPending &&
        !__atomic_load_n(&proc->resumePending, __ATOMIC_ACQUIRE)) {
        SchedLockRelease(g_readyLock, rlf4);
        return;
    }
    // Accept Blocked or Stopped processes for unblocking/resuming
    if (proc->state != ProcessState::Blocked && proc->state != ProcessState::Stopped)
    {
        // If the process is still Running or Ready, it's in the window between
        // setting pollWaiter (inside the socket spinlock) and calling
        // SchedulerBlock.  Set pendingWakeup so the imminent SchedulerBlock
        // returns immediately instead of sleeping.
        //
        // Running: process on another CPU, about to call SchedulerBlock.
        // Ready:   process was preempted after releasing the socket spinlock
        //          but before reaching SchedulerBlock; when it next runs it
        //          will call SchedulerBlock and must not block.
        //
        // A grant needs no latch here: the granter set syncGrantWakeup under
        // the lock's guard, and SchedulerBlock honours it.
        if (kind == WakeKind::General &&
            (proc->state == ProcessState::Running ||
             proc->state == ProcessState::Ready))
            __atomic_store_n(&proc->pendingWakeup, 1, __ATOMIC_RELEASE);
        SchedTrace(proc, STR_UNBLOCK_DEFER_RR);
        SchedLockRelease(g_readyLock, rlf4);
        return;
    }
    if (continued && proc->state == ProcessState::Stopped &&
        !__atomic_load_n(&proc->resumePending, __ATOMIC_ACQUIRE)) {
        proc->continuedPending = true;
        proc->stopReported = true;
        uint64_t alf = SchedLockAcquire(g_allProcLock);
        NotifyParentGroupLocked(proc);
        SchedLockRelease(g_allProcLock, alf);
    }
    if (__atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) != -1)
    {
        SchedulerCancelHighresBlockLocked(proc);
        // Never enqueue a stack still owned by a CPU. Keep stopped tasks
        // Stopped so their CPU completes the stop/switch-out path. A distinct
        // token survives parent consumption of the continued event and cannot
        // be confused with an ordinary I/O wakeup or SchedulerBlock fast path.
        if (proc->state == ProcessState::Stopped)
            __atomic_store_n(&proc->resumePending, true, __ATOMIC_RELEASE);
        else {
            // A deferred grant is recognised after the switch by its latch
            // alone (see SchedulerConsumeDeferredWake).
            if (kind == WakeKind::General)
                __atomic_store_n(&proc->pendingWakeup, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&proc->wakeAfterSwitch, true, __ATOMIC_RELEASE);
        }
        SchedTrace(proc, STR_UNBLOCK_DEFER_CPU);
        SchedLockRelease(g_readyLock, rlf4);
        return;
    }
    SchedulerMakeReadyLockedAs(proc, kind);
    const auto wakeHint = SchedulerWakeHint(proc);
    SchedLockRelease(g_readyLock, rlf4);

    KickIdleCpu(wakeHint);
}

void SchedulerUnblock(Process* proc) { SchedulerUnblockInternal(proc, false); }
void SchedulerUnblockGrant(Process* proc) { SchedulerUnblockInternal(proc, false, WakeKind::LockGrant); }
void SchedulerContinue(Process* proc) { SchedulerUnblockInternal(proc, true); }
