// Actual kernel KMutex/KRwLock implementation, with a cooperative scheduler mock.
// Scheduling and death publication are modeled under one ready lock; lock queues,
// grants, spurious wake handling and all acquisition/wake reference counts are real.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#include <unistd.h>
#include "process.h"
#include "scheduler.h"
#include "sync/kmutex.h"
#include "sync/krwlock.h"
using namespace brook;
static std::mutex ready;
static std::condition_variable changed;
static thread_local Process* current;
static bool holdWake = false, wakeEntered = false, allowWake = false;
// Counts returns from SchedulerBlock, so a test can wait until a sleeper has actually
// consumed a wake instead of guessing how long that takes.
static unsigned blockReturns = 0;
namespace brook {
Process* SchedulerCurrentProcess() { return current; }
void SchedulerKernelRegionEnter(Process* p) {
    std::lock_guard<std::mutex> lock(ready);
    assert(!p->terminal);
    ++p->depth; p->protectedOperation = true; ProcessRef(p);
}
void SchedulerKernelRegionLeave(Process* p) {
    std::lock_guard<std::mutex> lock(ready);
    assert(p->depth); --p->depth; ProcessUnref(p); changed.notify_all();
}
void SchedulerBlock(Process* p) {
    std::unique_lock<std::mutex> lock(ready);
    p->blocked = true; changed.notify_all();
    changed.wait(lock, [&] { return __atomic_load_n(&p->syncGrantWakeup, __ATOMIC_ACQUIRE) ||
                                    __atomic_load_n(&p->pendingWakeup, __ATOMIC_ACQUIRE); });
    // Like the real scheduler, a wake (or a latch seen on entry) is consumed: a
    // lock grant's own latch first, leaving any outer wake latched.
    if (__atomic_load_n(&p->syncGrantWakeup, __ATOMIC_ACQUIRE))
        __atomic_store_n(&p->syncGrantWakeup, 0, __ATOMIC_RELEASE);
    else
        __atomic_store_n(&p->pendingWakeup, 0, __ATOMIC_RELEASE);
    p->blocked = false; ++blockReturns;
}
void SchedulerUnblock(Process* p) {
    std::unique_lock<std::mutex> lock(ready);
    assert(p->refCount > 0);
    changed.notify_all();
    if (holdWake) {
        wakeEntered = true; changed.notify_all();
        changed.wait(lock, [] { return allowWake; });
        assert(p->refCount > 0); // Recipient may already be terminal.
    }
}
void SchedulerUnblockGrant(Process* p) { SchedulerUnblock(p); }
}
static void kill(Process& p) {
    std::lock_guard<std::mutex> lock(ready);
    if (p.depth || p.protectedOperation) p.pending = true;
    else p.terminal = true;
}
static void boundary(Process& p) {
    std::lock_guard<std::mutex> lock(ready);
    assert(!p.depth); p.protectedOperation = false;
    if (p.pending) p.terminal = true;
    changed.notify_all();
}
template<class Predicate> static void waitFor(Predicate f) {
    std::unique_lock<std::mutex> lock(ready);
    assert(changed.wait_for(lock, std::chrono::seconds(5), f));
}
static void testMutex(bool delayedWake) {
    KMutex mutex{}, nested{}; KMutexInit(&mutex); KMutexInit(&nested);
    Process owner{1, 101}, waiter{2, 102};
    current = &owner; KMutexLock(&mutex); KMutexLock(&nested);
    kill(owner); assert(!owner.terminal && owner.depth == 2);
    KMutexUnlock(&nested); assert(owner.depth == 1);
    std::thread thread([&] {
        current = &waiter; KMutexLock(&mutex);
        assert(mutex.owner == &waiter && mutex.ownerIncarnation == waiter.incarnation);
        KMutexUnlock(&mutex);
        // A gap between two backend locks must not deliver cancellation.
        assert(waiter.protectedOperation && !waiter.terminal);
        KMutexLock(&nested); KMutexUnlock(&nested);
        boundary(waiter);
        { std::lock_guard<std::mutex> lock(ready); waiter.released = true; changed.notify_all(); }
    });
    waitFor([&] { return waiter.blocked; });
    kill(waiter); assert(!waiter.terminal);
    // Unrelated wake must never grant the mutex or enqueue the waiter twice.
    __atomic_store_n(&waiter.pendingWakeup, 1, __ATOMIC_RELEASE); changed.notify_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    { std::lock_guard<std::mutex> lock(ready); holdWake = delayedWake; wakeEntered = allowWake = false; }
    std::thread unlocker([&] { current = &owner; KMutexUnlock(&mutex); boundary(owner); });
    if (delayedWake) {
        waitFor([] { return wakeEntered; });
        waitFor([&] { return waiter.released; });
        assert(waiter.refCount == 1); // Only outstanding Unblock call owns it.
        { std::lock_guard<std::mutex> lock(ready); allowWake = true; changed.notify_all(); }
    }
    unlocker.join(); thread.join();
    assert(owner.terminal && waiter.terminal && !owner.refCount && !waiter.refCount);
    assert(!mutex.locked && !mutex.waitHead && !mutex.owner);
    holdWake = false;
    // Reuse PID with a new lifetime must get a fresh identity.
    Process recycled{2, 103}; current = &recycled;
    assert(KMutexTryLock(&mutex)); assert(mutex.ownerIncarnation == 103);
    assert(!KMutexTryLock(&mutex)); KMutexUnlock(&mutex); boundary(recycled);
    assert(!recycled.refCount);
}
// The ECM dispatcher uses TryLock across NetReceive. Reentrant polls must
// return without releasing the outer ownership; a pending kill must wait
// until the owner has unlocked and reached its operation boundary.
static void testTryDispatchCancellation() {
    KMutex mutex{};KMutexInit(&mutex);
    Process dispatcher{4,104}, contender{5,105}, next{6,106};
    current=&dispatcher;assert(KMutexTryLock(&mutex));
    assert(dispatcher.depth==1 && mutex.owner==&dispatcher);
    kill(dispatcher);assert(dispatcher.pending && !dispatcher.terminal);
    assert(!KMutexTryLock(&mutex)); // recursive poll does not block
    assert(dispatcher.depth==1 && mutex.owner==&dispatcher);
    current=&contender;assert(!KMutexTryLock(&mutex));
    assert(!contender.depth && mutex.owner==&dispatcher);
    boundary(contender);
    current=&dispatcher;KMutexUnlock(&mutex);
    assert(!mutex.locked && !dispatcher.depth && !dispatcher.terminal);
    boundary(dispatcher);assert(dispatcher.terminal && !dispatcher.refCount);
    current=&next;assert(KMutexTryLock(&mutex));KMutexUnlock(&mutex);boundary(next);
    assert(!mutex.locked && !next.depth && !next.refCount);
}
static void testRw(bool writerOwner) {
    KRwLock rw{}; KRwLockInit(&rw);
    Process owner{3, 104}, waiter{4, 105}; current = &owner;
    if (writerOwner) KRwLockWriteLock(&rw); else KRwLockReadLock(&rw);
    std::thread t([&] {
        current = &waiter;
        if (writerOwner) KRwLockReadLock(&rw); else KRwLockWriteLock(&rw);
        if (writerOwner) KRwLockReadUnlock(&rw); else KRwLockWriteUnlock(&rw);
        boundary(waiter);
    });
    waitFor([&] { return waiter.blocked; }); kill(owner); kill(waiter);
    assert(!owner.terminal && !waiter.terminal);
    if (writerOwner) KRwLockWriteUnlock(&rw); else KRwLockReadUnlock(&rw);
    boundary(owner); t.join();
    assert(!rw.readerCount && !rw.writerActive && !rw.writersWaiting);
    assert(owner.terminal && waiter.terminal && !owner.refCount && !waiter.refCount);
    KRwLockCleanupOnExit(&owner); KRwLockCleanupOnExit(&waiter);
}
static void testLargeReaderQueue(unsigned count,bool mixedWriter,bool delayedWake) {
    KRwLock rw{};KRwLockInit(&rw);Process owner{10,200};current=&owner;
    KRwLockWriteLock(&rw);
    std::vector<Process> readers;readers.reserve(count);
    for(unsigned i=0;i<count;++i)readers.push_back(Process{100+i,300+i});
    std::vector<std::thread> threads;threads.reserve(count);
    for(unsigned i=0;i<count;++i)threads.emplace_back([&,i] {
        current=&readers[i];KRwLockReadLock(&rw);KRwLockReadUnlock(&rw);boundary(readers[i]);
        std::lock_guard<std::mutex> lock(ready);readers[i].released=true;changed.notify_all();
    });
    waitFor([&] { for(const auto& reader:readers)if(!reader.blocked)return false;return true; });
    Process writer{20,250};std::thread writerThread;
    if(mixedWriter) {
        writerThread=std::thread([&] {
            current=&writer;KRwLockWriteLock(&rw);KRwLockWriteUnlock(&rw);boundary(writer);
            std::lock_guard<std::mutex> lock(ready);writer.released=true;changed.notify_all();
        });
        waitFor([&] {return writer.blocked;});
    }
    // Pending cancellation cannot abandon a granted reader or the remainder
    // of a wake batch when its first recipient has already unlocked/exited.
    for(unsigned i=0;i<count;i+=128)kill(readers[i]);
    if(delayedWake) {
        { std::lock_guard<std::mutex> lock(ready);holdWake=true;wakeEntered=allowWake=false; }
        std::thread unlocker([&] {current=&owner;KRwLockWriteUnlock(&rw);boundary(owner);});
        waitFor([&] {
            if(!wakeEntered)return false;
            for(const auto& reader:readers)if(reader.released)return true;
            return false;
        });
        kill(owner);assert(owner.depth && !owner.terminal);
        { std::lock_guard<std::mutex> lock(ready);allowWake=true;changed.notify_all(); }
        unlocker.join();assert(owner.terminal && !owner.depth && !owner.refCount);
        { std::lock_guard<std::mutex> lock(ready);holdWake=false; }
    } else { KRwLockWriteUnlock(&rw);boundary(owner); }
    waitFor([&] {
        for(const auto& reader:readers)if(!reader.released)return false;
        return !mixedWriter || writer.released;
    });
    if(writerThread.joinable())writerThread.join();
    assert(!writer.depth && !writer.refCount && !writer.heldWriteLock && !writer.blockedOnRwLock);
    for(auto& thread:threads)thread.join();
    assert(!rw.readerCount && !rw.writerActive && !rw.readWaitHead && !rw.writeWaitHead);
    for(auto& reader:readers) {
        assert(!reader.depth && !reader.refCount && !reader.heldReadLock && !reader.blockedOnRwLock);
        KRwLockCleanupOnExit(&reader);
    }
    KRwLockCleanupOnExit(&owner);
    std::printf("RW LARGE QUEUE PASS readers=%u mixed-writer=%u delayed-wake=%u no stranded waiters/references\n",count,mixedWriter,delayedWake);
}
static void testDeferredReaderAdmission() {
    constexpr unsigned count=129;
    KRwLock rw{};KRwLockInit(&rw);Process owner{30,500},arrival{31,501};current=&owner;
    KRwLockWriteLock(&rw);
    std::vector<Process> readers;readers.reserve(count);
    for(unsigned i=0;i<count;++i)readers.push_back(Process{100+i,600+i});
    unsigned acquired=0,released=0;bool allowUnlock=false,arrivalAcquired=false;
    auto reader=[&](Process& process,bool newcomer) {
        current=&process;KRwLockReadLock(&rw);
        {
            std::unique_lock<std::mutex> lock(ready);
            ++acquired;if(newcomer)arrivalAcquired=true;changed.notify_all();
            changed.wait(lock,[&]{return allowUnlock;});
        }
        KRwLockReadUnlock(&rw);boundary(process);
        std::lock_guard<std::mutex> lock(ready);++released;changed.notify_all();
    };
    std::vector<std::thread> threads;threads.reserve(count);
    for(auto& process:readers)threads.emplace_back([&reader,&process]{reader(process,false);});
    waitFor([&]{for(const auto& process:readers)if(!process.blocked)return false;return true;});
    KRwLockWriteUnlock(&rw);boundary(owner);
    waitFor([&]{return acquired==128;});
    std::thread newcomer([&]{reader(arrival,true);});
    waitFor([&]{return arrival.blocked || arrivalAcquired;});
    {
        std::lock_guard<std::mutex> lock(ready);
        assert(arrival.blocked && !arrivalAcquired && acquired==128);
        allowUnlock=true;changed.notify_all();
    }
    waitFor([&]{return released==count+1;});
    for(auto& thread:threads)thread.join();newcomer.join();
    assert(!rw.readerCount && !rw.writerActive && !rw.readWaitHead && !rw.writeWaitHead);
    std::puts("RW DEFERRED ADMISSION PASS new reader cannot bypass a deferred cohort");
}
// A task already published on another wait queue (futex, poll) may take a
// contended kernel lock before it blocks. Its real wakeup can arrive as a
// latch set before the lock is reached, or as a non-grant wake while it waits
// for the lock; either must survive to the outer SchedulerBlock.
static void testOuterLatch(bool rw, bool whileBlocked) {
    KMutex mutex{}; KMutexInit(&mutex); KRwLock lock{}; KRwLockInit(&lock);
    Process owner{40, 700}, waiter{41, 701};
    current = &owner; if (rw) KRwLockWriteLock(&lock); else KMutexLock(&mutex);
    std::thread t([&] {
        current = &waiter;
        if (!whileBlocked) __atomic_store_n(&waiter.pendingWakeup, 1, __ATOMIC_RELEASE);
        if (rw) KRwLockReadLock(&lock); else KMutexLock(&mutex);
        assert(__atomic_load_n(&waiter.pendingWakeup, __ATOMIC_ACQUIRE) == 1);
        if (rw) KRwLockReadUnlock(&lock); else KMutexUnlock(&mutex);
        boundary(waiter);
    });
    waitFor([&] { return waiter.blocked; });
    if (whileBlocked) {
        unsigned returnsBefore;
        { std::lock_guard<std::mutex> g(ready); returnsBefore = blockReturns;
          __atomic_store_n(&waiter.pendingWakeup, 1, __ATOMIC_RELEASE); changed.notify_all(); }
        // Let the waiter consume the stray wake and go back to sleep before the
        // grant, so this case tests a wake while blocked. Merged stray/grant
        // orders are covered deterministically by test_lock_wake_latch (#90).
        waitFor([&] { return blockReturns > returnsBefore && waiter.blocked; });
    }
    current = &owner; if (rw) KRwLockWriteUnlock(&lock); else KMutexUnlock(&mutex);
    boundary(owner); t.join();
    KRwLockCleanupOnExit(&owner); KRwLockCleanupOnExit(&waiter);
}
static void testTryReaderAdmission() {
    KRwLock rw{};
    KRwLockInit(&rw);
    Process owner{11, 101}, writer{12, 102}, reader{13, 103};
    current = &owner;
    KRwLockWriteLock(&rw);
    current = &reader;
    assert(!KRwLockTryReadLock(&rw));
    assert(!reader.depth && !reader.refCount && !reader.blockedOnRwLock);
    current = &owner;
    KRwLockWriteUnlock(&rw);
    KRwLockReadLock(&rw);
    current = &reader;
    assert(KRwLockTryReadLock(&rw));
    assert(rw.readerCount == 2 && reader.depth == 1 && reader.heldReadLock == &rw);
    KRwLockReadUnlock(&rw);

    std::thread queuedWriter([&] {
        current = &writer;
        KRwLockWriteLock(&rw);
        KRwLockWriteUnlock(&rw);
        boundary(writer);
    });
    waitFor([&] { return writer.blocked; });
    assert(!KRwLockTryReadLock(&rw));
    assert(!reader.depth && !reader.refCount && !reader.blockedOnRwLock);
    current = &owner;
    KRwLockReadUnlock(&rw);
    queuedWriter.join();
    assert(!rw.readerCount && !rw.writerActive && !rw.writersWaiting);
}
int main() {
    alarm(30);
    for (int i = 0; i < 4; ++i) testOuterLatch(i & 1, i & 2);
    std::puts("OUTER LATCH PASS a contended KMutex/KRwLock keeps the caller's wake latch");
    testTryDispatchCancellation();
    testTryReaderAdmission();
    testDeferredReaderAdmission();
    testLargeReaderQueue(128,false,false);
    testLargeReaderQueue(129,false,false);
    testLargeReaderQueue(257,false,true);
    testLargeReaderQueue(257,true,true);
    for (int i = 0; i < 64; ++i) { testMutex(i % 2); testRw(i % 2); }
    std::puts("test_krwlock_cleanup: actual KMutex/KRwLock cooperative lifetime PASS (64 rounds)");
}
