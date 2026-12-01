#pragma once

#include <stdint.h>
#include "memory/heap.h"
#include "spinlock.h"
#include "sync/kmutex.h"
#if defined(__BROOK_KERNEL__)
#include "string.h"
#else
#include <cstring>
#endif

namespace brook {

struct Process;  // forward declaration for waiter
struct PipePollNode;
struct PipeBuffer;
// Wake poll subscriptions whose events intersect `events`; first advances
// the pipe's edge generations for those directions (1 = in, 4 = out).
void PipePollNotify(PipeBuffer* pipe, uint32_t events);
// The same wake, advancing only the `edges` generations (a write wakes both
// directions' subscribers but is only an "in" edge).
void PipePollNotifyEdges(PipeBuffer* pipe, uint32_t events, uint32_t edges);

// Kernel pipe buffer — ring buffer with reader/writer reference counts.
// Blocking read/write via SchedulerBlock() when buffer is empty/full.
static constexpr uint32_t PIPE_BUF_DEFAULT_SIZE = 65536;
// Largest AF_UNIX SOCK_SEQPACKET record (EMSGSIZE at or above it).
static constexpr uint32_t PIPE_BUF_UNIX_SIZE    = 65536;

// AF_UNIX directions queue bytes in a list of heap chunks (as Linux queues
// skbs) instead of a fixed ring: memory follows the queued bytes, so idle
// sockets hold nothing and a busy one may queue up to its send limit.
// Bytes are copied between user memory and a chunk outside the pipe lock;
// writeGate/readGate serialise each side (see unix_stream_queue.h).
struct PipeChunk {
    PipeChunk* next;
    uint32_t size;            // bytes of data[]
    volatile uint32_t used;   // published bytes; grows under the pipe lock
    uint32_t read;            // consumed bytes; reader-owned, under the lock
    uint32_t pad;
    char data[];
};

enum class PipeReadWait { Retry, Eof, WouldBlock, Registered };

struct PipeReadWaiter {
    Process* process;
    PipeReadWaiter* next = nullptr;
};

// Live/dead markers. A pipe or poll subscription reached through a stale
// pointer traps at the first touch instead of corrupting a reused block, so
// the panic RIP names the stale user (crash decoder) rather than a later victim.
static constexpr uint32_t PipeBufferLive = 0x45504950u; // "PIPE"
static constexpr uint32_t PipeBufferDead = 0x44414544u; // "DEAD"

struct PipeBuffer
{
    uint32_t magic = PipeBufferLive;
    char*    data = nullptr;
    uint32_t capacity = 0;
    // Optional packet length at each ring offset. Zero means stream data.
    uint16_t* packets = nullptr;
    volatile uint32_t head = 0;
    volatile uint32_t tail = 0;
    SpinLock lock = {};

    volatile uint32_t readers = 0;   // Number of FDs open for reading
    volatile uint32_t writers = 0;   // Number of FDs open for writing
    volatile uint64_t fullWriteWaits = 0; // Confirmed-full blocking attempts

    // AF_UNIX direction shutdown, independent of endpoint ownership. Protected
    // by lock for mutation; readiness paths take atomic snapshots. Ordinary
    // pipes leave these false. Shutdown must never release a live pipe's refs.
    bool unixReadShutdown = false;
    bool unixWriteShutdown = false;

    // Poll subscriptions own storage-only holds; these do not keep an endpoint
    // open or suppress EOF. The list and destruction state use lock.
    PipePollNode* pollWaiters = nullptr;
    uint64_t pollHolds = 0;
    uint64_t pollSequence = 0;
    bool destroyPending = false;

    // Waiter processes (set before blocking, cleared on wake)
    // Stack registrations owned by the blocked reads. Insertion, notification
    // and removal all take lock so a waker never references a returned stack.
    PipeReadWaiter* readWaiters = nullptr;
    Process* volatile writerWaiter = nullptr;
    // Dedicated kernel terminal reader. Registration/removal and wake execute
    // under lock, with the terminal thread retaining itself until removal.
    Process* terminalReader = nullptr;

    // Process currently blocked inside epoll_wait watching this pipe for
    // readability. Set by epoll_wait_impl before it blocks, cleared on wake.
    // Writers check this after appending data and SchedulerUnblock() it.
    Process* volatile epollWaiter = nullptr;

    // Edge generations for EPOLLET (epoll_edge.h), bumped by PipePollNotify
    // before it wakes anyone: in = data written or an end closed/shut down
    // (readers' events), out = space freed or an end closed/shut down
    // (writers' events). Monotonic; read with acquire by epoll scans.
    volatile uint64_t inGeneration = 0;
    volatile uint64_t outGeneration = 0;

    // AF_UNIX chunk queue (chunked == true; data and capacity stay empty).
    // Fields are protected by lock; streamQueued is also read racily for
    // readiness and diagnostics.
    bool chunked = false;
    bool tailAppending = false;   // the writer is filling chunkTail unlocked
    bool limitLocked = false;     // SO_SNDBUF was set: no autotuning
    PipeChunk* chunkHead = nullptr;
    PipeChunk* chunkTail = nullptr;
    PipeChunk* chunkSpare = nullptr; // one reusable chunk while a transfer runs
    volatile uint64_t streamQueued = 0;
    volatile uint32_t streamLimit = 0; // writer's effective send limit
    uint64_t streamExcess = 0;    // queued bytes charged to the global budget
    KMutex writeGate = {};
    KMutex readGate = {};

    uint32_t count() const
    {
        if (chunked) {
            const uint64_t queued = __atomic_load_n(&streamQueued, __ATOMIC_RELAXED);
            return queued > 0xffffffffULL ? 0xffffffffu : static_cast<uint32_t>(queued);
        }
        if (capacity == 0) return 0;
        return (head - tail + capacity) % capacity;
    }

    uint32_t space() const
    {
        if (chunked) {
            const uint64_t queued = __atomic_load_n(&streamQueued, __ATOMIC_RELAXED);
            const uint32_t limit = __atomic_load_n(&streamLimit, __ATOMIC_RELAXED);
            return queued < limit ? static_cast<uint32_t>(limit - queued) : 0;
        }
        if (capacity == 0) return 0;
        return capacity - 1 - count();
    }

    // AF_UNIX POLLOUT: like Linux's unix_writable, report writable only once
    // the queue has drained to half the limit, so a writer that filled it
    // wakes once per half-limit instead of once per read.
    bool unixWritable() const
    {
        const uint64_t queued = __atomic_load_n(&streamQueued, __ATOMIC_RELAXED);
        return queued * 2 <= __atomic_load_n(&streamLimit, __ATOMIC_RELAXED);
    }

    bool empty() const { return chunked ? streamQueued == 0 : head == tail; }

    // Recheck after an empty read while excluding writes and endpoint close.
    // Buffered bytes take precedence over EOF and nonblocking EAGAIN. This
    // closes the arrival-before-registration race; the scheduler's pending
    // wake flag handles a notification after registration but before block.
    PipeReadWait prepareReadWait(PipeReadWaiter& waiter, bool nonblocking)
    {
        SpinLockAcquire(&lock);
        PipeReadWait result;
        if (!empty()) result = PipeReadWait::Retry;
        else if (__atomic_load_n(&writers, __ATOMIC_ACQUIRE) == 0)
            result = PipeReadWait::Eof;
        else if (nonblocking) result = PipeReadWait::WouldBlock;
        else { addReadWaitLocked(waiter); result = PipeReadWait::Registered; }
        SpinLockRelease(&lock);
        return result;
    }

    void addReadWaitLocked(PipeReadWaiter& waiter)
    {
        waiter.next = readWaiters;
        readWaiters = &waiter;
    }

    void removeReadWait(PipeReadWaiter& waiter)
    {
        SpinLockAcquire(&lock);
        auto** link = &readWaiters;
        while (*link && *link != &waiter) link = &(*link)->next;
        if (*link) *link = waiter.next;
        waiter.next = nullptr;
        SpinLockRelease(&lock);
    }

    void wakeReadersLocked(void (*wake)(Process*))
    {
        while (readWaiters) {
            auto* waiter = readWaiters;
            readWaiters = waiter->next;
            waiter->next = nullptr;
            wake(waiter->process);
        }
    }

    // Allocate before taking the spinlock. Only packet-enabled pipes pay for
    // metadata; keeping it after disabling O_DIRECT preserves queued packets.
    bool enablePackets()
    {
        SpinLockAcquire(&lock);
        bool ready = packets != nullptr;
        SpinLockRelease(&lock);
        if (ready) return true;
        auto* fresh = static_cast<uint16_t*>(kmalloc(uint64_t(capacity) * sizeof(uint16_t)));
        if (!fresh) return false;
        memset(fresh, 0, uint64_t(capacity) * sizeof(uint16_t));
        SpinLockAcquire(&lock);
        if (!packets) { __atomic_store_n(&packets,fresh,__ATOMIC_RELEASE); fresh = nullptr; }
        SpinLockRelease(&lock);
        if (fresh) kfree(fresh);
        return true;
    }

    // Non-blocking write. Returns bytes written (may be partial).
    uint32_t write(const char* src, uint32_t len, bool atomicRecord=false, bool packet=false)
    {
        SpinLockAcquire(&lock);

        if (!data || capacity == 0)
        {
            SpinLockRelease(&lock);
            return 0;
        }

        uint32_t avail = capacity - 1 - ((head - tail + capacity) % capacity);
        if(packet && (!packets || len>4096)) {SpinLockRelease(&lock);return 0;}
        if((atomicRecord || packet) && len>avail) {SpinLockRelease(&lock);return 0;}
        if (len > avail) len = avail;

        // Copy in up to two contiguous chunks (ring buffer wrap)
        uint32_t firstChunk = capacity - head;
        if (firstChunk > len) firstChunk = len;
        memcpy(data + head, src, firstChunk);

        if (len > firstChunk)
            memcpy(data, src + firstChunk, len - firstChunk);

        if (packets && len) {
            for (uint32_t i=0;i<len;++i) packets[(head+i)%capacity]=0;
            if (packet) packets[head]=static_cast<uint16_t>(len);
        }
        head = (head + len) % capacity;

        SpinLockRelease(&lock);
        if (len) PipePollNotify(this, 1);
        return len;
    }

    // Non-blocking read. Returns bytes read (may be 0).
    uint32_t read(char* dst, uint32_t len)
    {
        SpinLockAcquire(&lock);

        if (!data || capacity == 0)
        {
            SpinLockRelease(&lock);
            return 0;
        }

        uint32_t available = (head - tail + capacity) % capacity;
        uint32_t copied = 0;
        while (available && copied < len) {
            const uint32_t packet = packets ? packets[tail] : 0;
            uint32_t consume = packet ? packet : available;
            if (!packet && packets) {
                for (uint32_t i=1;i<consume;++i)
                    if (packets[(tail+i)%capacity]) { consume=i; break; }
            }
            uint32_t take = consume < len-copied ? consume : len-copied;
            uint32_t first = capacity-tail;
            if (first>take) first=take;
            memcpy(dst+copied,data+tail,first);
            if(take>first)memcpy(dst+copied+first,data,take-first);
            // A short packet read discards its unread suffix. Zero-size reads
            // never enter this loop and therefore never consume a packet.
            if(!packet)consume=take;
            if(packets)for(uint32_t i=0;i<consume;++i)packets[(tail+i)%capacity]=0;
            tail=(tail+consume)%capacity;
            available-=consume;copied+=take;
            if(packet)break;
        }
        SpinLockRelease(&lock);
        if (copied) PipePollNotify(this, 4);
        return copied;
    }
};

static inline PipeBuffer* PipeBufferCreate(uint32_t capacity)
{
    if (capacity < 2) return nullptr;

    auto* pipe = static_cast<PipeBuffer*>(kmalloc(sizeof(PipeBuffer)));
    if (!pipe) return nullptr;
    memset(pipe, 0, sizeof(PipeBuffer));
    pipe->magic = PipeBufferLive;

    pipe->data = static_cast<char*>(kmalloc(capacity));
    if (!pipe->data)
    {
        kfree(pipe);
        return nullptr;
    }
    memset(pipe->data, 0, capacity);

    pipe->capacity = capacity;
    return pipe;
}

// AF_UNIX direction: no ring, an empty chunk queue with this send limit.
static inline PipeBuffer* PipeBufferCreateUnix(uint32_t limit)
{
    auto* pipe = static_cast<PipeBuffer*>(kmalloc(sizeof(PipeBuffer)));
    if (!pipe) return nullptr;
    memset(pipe, 0, sizeof(PipeBuffer));
    pipe->magic = PipeBufferLive;
    pipe->chunked = true;
    pipe->streamLimit = limit;
    return pipe;
}

// Any use of a pipe after its storage was released is a lifetime bug.
static inline void PipeBufferCheck(const PipeBuffer* pipe)
{
    if (__atomic_load_n(&pipe->magic, __ATOMIC_RELAXED) != PipeBufferLive) __builtin_trap();
}

static inline void PipeBufferFree(PipeBuffer* pipe)
{
    if (!pipe) return;
    PipeBufferCheck(pipe);
    __atomic_store_n(&pipe->magic, PipeBufferDead, __ATOMIC_RELAXED);
    if (pipe->data)
        kfree(pipe->data);
    if (pipe->packets) kfree(pipe->packets);
    // Endpoint release drains AF_UNIX queues; this catches any remainder.
    for (PipeChunk* chunk = pipe->chunkHead; chunk;) {
        PipeChunk* next = chunk->next;
        kfree(chunk);
        chunk = next;
    }
    if (pipe->chunkSpare) kfree(pipe->chunkSpare);
    kfree(pipe);
}

// Callers must own a live endpoint or storage hold when acquiring another hold.
static inline void PipeBufferHold(PipeBuffer* pipe)
{
    PipeBufferCheck(pipe);
    SpinLockAcquire(&pipe->lock);
    // Corrupted/wrapped ownership must never make live storage reclaimable.
    if (pipe->pollHolds == ~0ULL) __builtin_trap();
    ++pipe->pollHolds;
    SpinLockRelease(&pipe->lock);
}

static inline void PipeBufferDrop(PipeBuffer* pipe, bool destroy = false)
{
    PipeBufferCheck(pipe);
    SpinLockAcquire(&pipe->lock);
    if (!pipe->pollHolds) __builtin_trap();
    --pipe->pollHolds;
    if (destroy) pipe->destroyPending = true;
    const bool release = pipe->destroyPending && !pipe->pollHolds;
    SpinLockRelease(&pipe->lock);
    if (release) PipeBufferFree(pipe);
}

static inline void PipeBufferDestroy(PipeBuffer* pipe)
{
    if (!pipe) return;
    PipeBufferCheck(pipe);
    SpinLockAcquire(&pipe->lock);
    pipe->destroyPending = true;
    const bool release = !pipe->pollHolds;
    SpinLockRelease(&pipe->lock);
    if (release) PipeBufferFree(pipe);
}

void PipeReleaseEnd(PipeBuffer* pipe,bool writer);

namespace pipe_poll_bits {
constexpr uint32_t In = 0x001, Out = 0x004, Err = 0x008, Hup = 0x010;
}

// Anonymous pipe endpoints report peer closure regardless of requested events.
// The last writer can disappear while unread bytes still remain.
inline uint32_t PipeEndpointReady(const PipeBuffer& pipe, bool writer, uint32_t events)
{
    using namespace pipe_poll_bits;
    if (writer) {
        const bool noReaders = __atomic_load_n(&pipe.readers, __ATOMIC_ACQUIRE) == 0;
        return (noReaders ? Err : 0u) | ((events & Out) && pipe.space() > 0 ? Out : 0u);
    }
    const bool noWriters = __atomic_load_n(&pipe.writers, __ATOMIC_ACQUIRE) == 0;
    return (noWriters ? Hup : 0u) | ((events & In) && pipe.count() > 0 ? In : 0u);
}

} // namespace brook
