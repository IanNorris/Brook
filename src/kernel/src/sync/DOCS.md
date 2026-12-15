# Synchronization Primitives Documentation

## Overview

Brook provides three sleeping synchronization primitives (built on the
scheduler's Block/Unblock mechanism) plus a low-level interrupt-disabling
spinlock. All three sleeping primitives use the same internal pattern: a
brief interrupt-disabling ticket spinlock ("guard") protects queue
manipulation, then the caller yields if contended.

---

## Files

| File | Lines | Purpose |
|------|-------|---------|
| `spinlock.h` | 41 | Ticket spinlock (interrupt-disabling) |
| `kmutex.h` | 59 | Sleeping mutex declarations |
| `kmutex.cpp` | 189 | Sleeping mutex implementation |
| `krwlock.h` | 56 | Reader-writer lock declarations |
| `krwlock.cpp` | 170 | Reader-writer lock implementation |
| `ksemaphore.h` | 47 | Counting semaphore declarations |
| `ksemaphore.cpp` | 110 | Counting semaphore implementation |

---

## SpinLock (`spinlock.h`)

### Purpose
Lowest-level synchronization. Ticket-based (FIFO-fair). Disables interrupts
while held to prevent deadlock from timer preemption into code that needs
the same lock.

### Design
```
struct SpinLock {
    volatile uint32_t next;     // next ticket to issue
    volatile uint32_t serving;  // currently serving ticket
};
```

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `SpinLockAcquire` | `(SpinLock*) → uint64_t` | Saves RFLAGS, disables interrupts (CLI), atomically takes a ticket, spins until served. Returns saved RFLAGS. |
| `SpinLockRelease` | `(SpinLock*, uint64_t savedFlags)` | Increments `serving` (RELEASE ordering), restores interrupts if they were previously enabled (bit 9 of saved RFLAGS = IF). |

### Usage Rules
- **Never hold across a sleep** — spinlocks are for brief critical sections only.
- **Always pair Acquire/Release** — the saved RFLAGS must be passed back.
- **Nesting**: Safe to nest multiple spinlocks IF a consistent lock ordering is
  maintained to prevent ABBA deadlock. No lock ordering is enforced programmatically.
- **PAUSE hint**: Uses `pause` instruction in the spin loop, which improves
  performance on hyperthreaded cores and reduces bus traffic.

### Quality Assessment
✅ Clean, correct implementation. Memory ordering is appropriate (RELAXED for
ticket fetch, ACQUIRE for spin check, RELEASE for serving increment).

---

## KMutex (`kmutex.h`, `kmutex.cpp`)

### Purpose
Sleeping mutual-exclusion lock. When contended, the calling process blocks
(yields the CPU) instead of spinning. FIFO-fair: waiters are woken in order.

### Design
```
struct KMutex {
    volatile uint32_t locked;       // 1 = held, 0 = free
    volatile uint32_t ownerPid;     // holder's PID
    Process*          owner;        // pinned Process identity
    uint64_t          ownerIncarnation;
    Process*          waitHead;     // FIFO wait queue (singly-linked via Process::syncNext)
    Process*          waitTail;
    volatile uint32_t guardNext;    // internal ticket spinlock
    volatile uint32_t guardServing;
};
```

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `KMutexInit` | `(KMutex*)` | Zero all fields. |
| `KMutexLock` | `(KMutex*)` | Fast path: if unlocked, set locked=1 + ownerPid. Slow path: enqueue on wait queue, release guard, call `SchedulerBlock` until granted; keeps any outer wake latched (see Wake latches). |
| `KMutexUnlock` | `(KMutex*)` | If waiters: transfer ownership to first waiter (locked stays 1), set `syncGrantWakeup=1`, call `SchedulerUnblockGrant`. If no waiters: set locked=0. |
| `KMutexTryLock` | `(KMutex*) → bool` | Non-blocking attempt. Returns true if acquired. |

### Wake latches (lost-wakeup prevention)
A KMutex, KRwLock or KSemaphore waiter can itself be inside an outer wait: a futex, poll
or pipe waiter that published itself on a wait queue and then takes a
contended lock before blocking. Two latches on `Process` keep the lock grant
and that outer wake apart (task #90):
1. `pendingWakeup` — the general latch. Any waker that may arrive before the
   target's `SchedulerBlock` sets it; `SchedulerBlock` consumes it instead of
   sleeping; an ordinary wake that readies the task clears it.
2. `syncGrantWakeup` — the lock-grant latch. The granter sets it under the
   lock's guard, then calls `SchedulerUnblockGrant`. `SchedulerBlock` consumes
   it first (leaving `pendingWakeup` alone); a grant wake clears only it.
3. The lock waiter, on seeing its grant under the guard, takes
   `syncGrantWakeup`. If it was still set, the grant did not end the last
   sleep, so another wake did; with any consumed `pendingWakeup` or non-grant
   wake, it re-asserts `pendingWakeup = 1` on return. At worst the outer wait
   returns once spuriously, which its callers tolerate.
4. A waiter never returns ungranted: after every wake it re-checks its grant
   under the guard (mutex owner, `blockedOnRwLock`, or semaphore queue
   membership) and re-blocks, still queued, if there is none (task #91).

With one shared latch, a grant and an outer wake landing before the waiter's
`SchedulerBlock`, or while it was Blocked but its CPU had not yet switched
away, merged and were consumed as one; the outer wait then slept until its
safety tick, or forever. `test_lock_wake_latch` drives every order of the two
wakes at each point of the wait.

### Cooperative cancellation and lifetime

KMutex and KRwLock enter a scheduler-protected region before taking their internal
guards. Entry and terminal-state publication share `readyLock`; a kill either
precedes entry or becomes pending. Each queued/held acquisition owns a Process
reference. Handoffs take an additional temporary reference through the final
`SchedulerUnblock`, because a recipient can finish before that call returns.
KMutex checks the pinned owner pointer and incarnation, not merely a reusable PID.

Unlock drops the acquisition reference but keeps the operation protected until
syscall return, completed user file fault, a user-mode timer tick, or final exit
cleanup. This covers state between locks, such as a FAT cache loading placeholder.
A terminal request must not abandon a partial filesystem mutation. There is no
force-unlock recovery; a stalled operation remains pending and group-exit timeout
reports it without marking the live operation reapable. KRwLock exit cleanup is
now an invariant check, not a way to release partially mutated filesystem state.

Timer reaping only runs at user/idle boundaries, inside its own protected region,
so filesystem closes cannot re-enter a lock on an interrupted kernel stack.
Kernel-only workers need an explicit completed-operation boundary before deferred
termination can be delivered; ordinary user return boundaries cover filesystem
syscalls. A file-backed user-buffer fault can also arm protection inside a
syscall that subsequently waits on a pipe, futex, or socket; such unrelated,
unbounded waits need explicit operation-boundary review before claiming bounded
fatal-signal latency for every syscall. KSemaphore and general VM lifecycle
synchronization are separate work. Process-directed `kill(pid, SIGKILL)` now
terminates the thread group; existing `tkill`/`tgkill` fatal-group semantics and
`kill` process-group selectors remain separate compatibility work.

The `test_krwlock_cleanup` host target compiles both real lock implementations. Its
scheduler mock checks references and delayed grants; actual scheduler cancellation
requires the guest `fsexitcheck` regression and full bootstrap acceptance.

### Callers
KMutex is the primary sleeping lock used throughout the kernel:
- FatFS VFS operations
- VirtIO block device
- Process table operations
- Various subsystem locks

---

## KRwLock (`krwlock.h`, `krwlock.cpp`)

### Purpose
Reader-writer lock. Multiple readers concurrently, exclusive writers.

### Design
```
struct KRwLock {
    volatile int32_t  readerCount;     // active readers
    volatile uint32_t writerActive;    // 1 = writer holding
    volatile uint32_t writersWaiting;  // queued writer count
    Process*          readWaitHead/Tail;   // blocked readers
    Process*          writeWaitHead/Tail;  // blocked writers
    // internal guard spinlock fields
};
```

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `KRwLockInit` | `(KRwLock*)` | Zero all fields. |
| `KRwLockReadLock` | `(KRwLock*)` | Grant if no writer active and none waiting. Blocks if writers are waiting (writer-preference). |
| `KRwLockReadUnlock` | `(KRwLock*)` | Decrement readerCount. If last reader and writers waiting, wake next writer. |
| `KRwLockWriteLock` | `(KRwLock*)` | Grant if no readers and no writer active. Otherwise enqueue and block. Increments `writersWaiting`. |
| `KRwLockWriteUnlock` | `(KRwLock*)` | Prefer waking ALL queued readers (batch, up to 128). If no readers, wake next writer. |

### Known Issues
- Read/write waiters recheck their grant after unrelated wakes; `syncGrantWakeup`
  closes the guard-release-to-block window (see Wake latches above).
- **~~BRO-078~~**: Fixed — `KRwLockReadLock` now checks both `writerActive` and
  `writersWaiting`. Writers cannot be starved by new readers.
- Batch reader wakeup caps at 128 (stack array). More than 128 queued readers
  would require multiple passes — currently not handled (excess readers stay queued).
- Cancellation is deferred until the complete filesystem operation finishes.

### Current Users
Used by the ext2 filesystem and exercised by the real-code host harness.

---

## KSemaphore (`ksemaphore.h`, `ksemaphore.cpp`)

### Purpose
Counting semaphore. Count > 0 means permits are available. Blocks when
count reaches zero.

### Design
```
struct KSemaphore {
    volatile int32_t count;      // current count (>0 = available)
    Process*         waitHead;   // FIFO wait queue
    Process*         waitTail;
    // internal guard spinlock fields
};
```

### Functions

| Function | Signature | Contract |
|----------|-----------|----------|
| `KSemaphoreInit` | `(KSemaphore*, int32_t initialCount)` | Set count, null queue. |
| `KSemaphoreWait` | `(KSemaphore*)` | Decrement if count > 0. Otherwise enqueue once and block until a Signal dequeues us; re-blocks (still queued) on any other wake; keeps any outer wake latched (see Wake latches). |
| `KSemaphoreSignal` | `(KSemaphore*)` | If waiters: dequeue the first, hand it the permit (count unchanged), set `syncGrantWakeup=1`, call `SchedulerUnblockGrant`. Otherwise: increment count. |
| `KSemaphoreTryWait` | `(KSemaphore*) → bool` | Non-blocking. Returns true if decremented. |

### Known Issues
- ~~**BRO-077**~~: Fixed — the grant latch closes the GuardRelease-to-block window.
- ~~Task #91~~: Fixed — Wait used to block once and return on any wake while
  still queued (the next Signal then went to a task no longer waiting, and its
  next Wait linked it behind itself), and zeroed `pendingWakeup` on enqueue.
  It now follows the KMutex protocol; `test_lock_wake_latch` covers it.

### Current Users
Dedicated kernel threads: Intel BDW scanout (`clientObserverWake`,
`clientPublicationWake`) and prepare (`presentWake`), core dump (`g_liveReady`),
cryptvol parallel helpers (`g_parallelWake`), and the desktop disk and stats
popups (`g_open`). `test_ksemaphore` models the API; `test_lock_wake_latch` runs
the real implementation.

---

## Cross-Cutting Issues

### Guard Lock Duplication
All three sleeping primitives (KMutex, KRwLock, KSemaphore) duplicate the same
interrupt-disabling ticket spinlock pattern inline. This is intentional (avoids
adding a SpinLock struct to each, since the guard fields are embedded) but means
a bug in the guard logic must be fixed in three places.

### Scheduler Integration
All three depend on:
- `SchedulerCurrentProcess()` — get the calling thread
- `SchedulerBlock(Process*)` — put thread to sleep
- `SchedulerUnblock(Process*)` — wake a sleeping thread
- `SchedulerUnblockGrant(Process*)` — wake a lock waiter for its grant (KMutex/KRwLock/KSemaphore)
- `Process::syncNext` — linked-list linkage for wait queues
- `Process::pendingWakeup` — general wake latch (outer waits)
- `Process::syncGrantWakeup` — KMutex/KRwLock/KSemaphore grant latch

### No Deadlock Detection
No lock ordering is enforced. No cycle detection. Deadlocks are silent hangs.
For a hobby OS this is acceptable, but worth noting for debugging complex
multi-lock scenarios.

### No Priority Inheritance
None of the sleeping locks implement priority inheritance. A high-priority
process blocked on a mutex held by a low-priority process will wait until the
low-priority process is scheduled. This can cause priority inversion under the
MLFQ scheduler.

---

## Summary of Open Bugs Found

| Bug | Severity | Component | Description |
|-----|----------|-----------|-------------|
| BRO-076 | low | Heap | g_freeBytes tracking drifts (diagnostic-only) |
| BRO-077 | high | KSemaphore/KRwLock | Missing pendingWakeup — lost wakeup race |
| ~~BRO-078~~ | ~~medium~~ | KRwLock | Fixed — ReadLock now checks writersWaiting |
| BRO-079 | low | Heap | HeapCheckIntegrity doesn't hold lock |
| BRO-080 | low | PMM | PmmSetOwner lacks lock (dead code) |
