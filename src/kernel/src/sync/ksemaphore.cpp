#include "sync/ksemaphore.h"
#include "process.h"
#include "scheduler.h"

namespace brook {

// ---------------------------------------------------------------------------
// Internal guard lock (same pattern as KMutex/KRwLock)
// ---------------------------------------------------------------------------

static inline uint64_t SemGuardAcquire(KSemaphore* sem)
{
    uint64_t flags = 0;
#ifndef BROOK_HOST_TEST
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
#endif
    uint32_t ticket = __atomic_fetch_add(&sem->guardNext, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&sem->guardServing, __ATOMIC_ACQUIRE) != ticket)
        __asm__ volatile("pause" ::: "memory");
    return flags;
}

static inline void SemGuardRelease(KSemaphore* sem, uint64_t savedFlags)
{
    __atomic_fetch_add(&sem->guardServing, 1, __ATOMIC_RELEASE);
#ifndef BROOK_HOST_TEST
    if (savedFlags & 0x200)
        __asm__ volatile("sti" ::: "memory");
#else
    (void)savedFlags;
#endif
}

extern Process* SchedulerCurrentProcess();

// True while `waiter` is still on the semaphore's queue, i.e. no Signal has
// handed it a permit yet. Caller holds the guard. Queues here are a handful of
// dedicated kernel threads, so a walk is cheaper than a per-process field.
static bool SemaphoreQueued(const KSemaphore* sem, const Process* waiter)
{
    for (const Process* queued = sem->waitHead; queued; queued = queued->syncNext)
        if (queued == waiter) return true;
    return false;
}

// ---------------------------------------------------------------------------
// KSemaphore API
// ---------------------------------------------------------------------------

void KSemaphoreInit(KSemaphore* sem, int32_t initialCount)
{
    sem->count        = initialCount;
    sem->waitHead     = nullptr;
    sem->waitTail     = nullptr;
    sem->guardNext    = 0;
    sem->guardServing = 0;
}

void KSemaphoreWait(KSemaphore* sem)
{
    Process* self = SchedulerCurrentProcess();
    if (!self) return;

    uint64_t flags = SemGuardAcquire(sem);

    if (sem->count > 0)
    {
        sem->count--;
        SemGuardRelease(sem, flags);
        return;
    }

    // Enqueue once; KSemaphoreSignal dequeues us when it hands us its permit.
    self->syncNext = nullptr;
    if (sem->waitTail)
        sem->waitTail->syncNext = self;
    else
        sem->waitHead = self;
    sem->waitTail = self;

    // Block until granted (task #91, same protocol as KMutexLock). Any other
    // wake (signal delivery, SIGCONT, a stale or outer wake latch) returns from
    // SchedulerBlock while we are still queued; returning then would let the
    // caller run without a permit, the next Signal would hand its permit to a
    // task no longer waiting, and our next Wait would link us behind ourselves.
    // So re-check under the guard and stay queued across re-blocks.
    //
    // The grant has its own latch (syncGrantWakeup), and the general latch is
    // preserved rather than zeroed: a caller inside an outer wait keeps its
    // outer wake. An unconsumed grant latch next to our grant, a consumed
    // general latch, or a non-grant wake all mean another wake happened, so
    // pendingWakeup is re-asserted on return (at worst one spurious return of
    // the caller's next wait, which waits on SchedulerBlock already tolerate).
    bool outerWake = false;
    for (;;)
    {
        if (__atomic_exchange_n(&self->pendingWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;
        SemGuardRelease(sem, flags);
        SchedulerBlock(self);
        flags = SemGuardAcquire(sem);
        if (!SemaphoreQueued(sem, self)) {
            if (__atomic_exchange_n(&self->syncGrantWakeup, 0, __ATOMIC_ACQ_REL)) outerWake = true;
            break;
        }
        outerWake = true;
    }
    SemGuardRelease(sem, flags);
    if (outerWake) __atomic_store_n(&self->pendingWakeup, 1, __ATOMIC_RELEASE);
}

void KSemaphoreSignal(KSemaphore* sem)
{
    uint64_t flags = SemGuardAcquire(sem);

    Process* waiter = sem->waitHead;
    if (waiter)
    {
        // Wake the first waiter instead of incrementing count.
        sem->waitHead = waiter->syncNext;
        if (!sem->waitHead)
            sem->waitTail = nullptr;
        waiter->syncNext = nullptr;

        // Grant latch before the guard drops, as KMutexUnlock: a waiter not yet
        // in SchedulerBlock skips the block; pendingWakeup is left to outer waits.
        // The reference keeps the waiter alive from the guard release until
        // the wake lands, as in KMutexUnlock.
        ProcessRef(waiter);
        __atomic_store_n(&waiter->syncGrantWakeup, 1, __ATOMIC_RELEASE);
        SemGuardRelease(sem, flags);
        SchedulerUnblockGrant(waiter);
        ProcessUnref(waiter);
    }
    else
    {
        sem->count++;
        SemGuardRelease(sem, flags);
    }
}

bool KSemaphoreTryWait(KSemaphore* sem)
{
    Process* self = SchedulerCurrentProcess();
    if (!self) return false;

    uint64_t flags = SemGuardAcquire(sem);

    if (sem->count > 0)
    {
        sem->count--;
        SemGuardRelease(sem, flags);
        return true;
    }

    SemGuardRelease(sem, flags);
    return false;
}

} // namespace brook
