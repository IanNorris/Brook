#pragma once

// unix_stream_queue.h -- the byte queue behind one AF_UNIX direction.
//
// A direction is a list of heap chunks (PipeChunk, pipe.h), as Linux queues
// skbs, bounded by the writer's send limit (SO_SNDBUF). The point is that a
// large write (an X11 PutImage of a 4K frame is ~33 MB in one writev) moves
// in a handful of syscalls with each byte copied once in and once out:
//
//   writer: under pipe->lock pick a target (the tail chunk's free space, or a
//           fresh chunk), copy user -> chunk with the lock dropped, then
//           publish under the lock (bytes, rights and credentials together);
//   reader: under the lock size the read and snapshot the head chunk, copy
//           chunk -> user unlocked, then consume under the lock.
//
// Only the writer (holding writeGate) fills the tail; only the reader
// (holding readGate) frees chunks, and never the tail while the writer is
// filling it (tailAppending). So unlocked copies always touch memory the
// other side leaves alone: the writer [used, size) of the tail or a private
// chunk, the reader published bytes it has not consumed.
//
// Memory follows queued bytes: an idle socket holds no chunks. Each
// direction may queue up to UnixStreamBaseCharge bytes freely; bytes beyond
// that are charged to one global budget so that many stalled peers cannot
// pin unbounded kernel heap.
//
// Everything here except the copy helpers runs with pipe->lock held.

#include <stdint.h>
#include "pipe.h"

namespace brook {

// Sizes follow Linux's reporting convention: SO_SNDBUF/SO_RCVBUF store and
// report twice the requested value (the doubled value is the real limit).
static constexpr uint32_t UnixSendBufferDefault = 262144;    // > Linux wmem_default (212992)
static constexpr uint32_t UnixReceiveBufferDefault = 262144;
static constexpr uint32_t UnixBufferRequestMax = 8u << 20;    // wmem_max / rmem_max equivalent
static constexpr uint32_t UnixSendBufferMin = 4608;           // Linux SOCK_MIN_SNDBUF
static constexpr uint32_t UnixReceiveBufferMin = 2304;        // Linux SOCK_MIN_RCVBUF
// A socket that never set SO_SNDBUF grows its limit up to this when one
// write does not fit (stream sockets only; records are at most 64 KiB).
static constexpr uint32_t UnixSendAutotuneMax = 16u << 20;
static constexpr uint64_t UnixStreamBaseCharge = UnixSendBufferDefault;
static constexpr uint64_t UnixStreamExcessBudget = 256ull << 20;
static constexpr uint32_t UnixChunkMin = 16384;
// Largest chunk, and the most a writer copies before publishing: a blocked
// reader is woken at most once per this many bytes of one large write.
static constexpr uint32_t UnixChunkMax = 1u << 20;

// Bytes queued above UnixStreamBaseCharge, summed over every direction.
inline volatile uint64_t g_unixStreamExcess = 0;

// SO_SNDBUF / SO_RCVBUF: Linux clamps the request to wmem_max (as u32, so a
// negative value means "max"), doubles it and applies the minimum.
inline uint32_t UnixBufferFromRequest(int32_t requested, bool send)
{
    uint32_t value = static_cast<uint32_t>(requested);
    if (value > UnixBufferRequestMax) value = UnixBufferRequestMax;
    value *= 2;
    const uint32_t floor = send ? UnixSendBufferMin : UnixReceiveBufferMin;
    return value < floor ? floor : value;
}

inline void UnixQueueCharge(PipeBuffer* pipe)
{
    const uint64_t queued = pipe->streamQueued;
    const uint64_t excess = queued > UnixStreamBaseCharge ? queued - UnixStreamBaseCharge : 0;
    if (excess > pipe->streamExcess)
        __atomic_fetch_add(&g_unixStreamExcess, excess - pipe->streamExcess, __ATOMIC_RELAXED);
    else if (excess < pipe->streamExcess)
        __atomic_fetch_sub(&g_unixStreamExcess, pipe->streamExcess - excess, __ATOMIC_RELAXED);
    pipe->streamExcess = excess;
}

// Bytes a writer may queue now: the send limit, then the global budget for
// anything above the base charge.
inline uint64_t UnixQueueRoom(const PipeBuffer* pipe)
{
    const uint64_t queued = pipe->streamQueued, limit = pipe->streamLimit;
    if (queued >= limit) return 0;
    uint64_t room = limit - queued;
    const uint64_t base = queued < UnixStreamBaseCharge ? UnixStreamBaseCharge - queued : 0;
    if (room > base) {
        const uint64_t used = __atomic_load_n(&g_unixStreamExcess, __ATOMIC_RELAXED);
        const uint64_t available = used < UnixStreamExcessBudget ? UnixStreamExcessBudget - used : 0;
        if (room > base + available) room = base + available;
    }
    return room;
}

// Grow an untuned stream limit so that `want` more bytes fit, while the
// global budget is less than half used.
inline void UnixQueueAutotune(PipeBuffer* pipe, uint64_t want)
{
    if (pipe->limitLocked) return;
    if (__atomic_load_n(&g_unixStreamExcess, __ATOMIC_RELAXED) >= UnixStreamExcessBudget / 2) return;
    uint64_t limit = pipe->streamLimit;
    if (!limit) limit = UnixSendBufferMin;
    while (limit < UnixSendAutotuneMax && pipe->streamQueued + want > limit) limit *= 2;
    if (limit > UnixSendAutotuneMax) limit = UnixSendAutotuneMax;
    if (limit > pipe->streamLimit) __atomic_store_n(&pipe->streamLimit, static_cast<uint32_t>(limit), __ATOMIC_RELAXED);
}

struct UnixWriteSlot {
    char* target = nullptr;
    uint32_t length = 0;
    uint32_t freshSize = 0;    // nonzero: caller allocates a chunk this big (unlocked)
    PipeChunk* fresh = nullptr;
    bool append = false;
};

// Choose where the next `want` (> 0, already <= room) bytes go. A write
// that fits the tail chunk's free space is appended there; a larger one
// gets a fresh chunk (the spare when big enough) of at most UnixChunkMax.
// `whole` forbids splitting (a sequenced-packet record).
inline void UnixQueuePlanWrite(PipeBuffer* pipe, uint64_t want, bool whole, UnixWriteSlot& slot)
{
    slot = {};
    PipeChunk* tail = pipe->chunkTail;
    if (tail && !pipe->tailAppending && tail->size - tail->used >= want) {
        slot.append = true;
        slot.length = static_cast<uint32_t>(want);
        slot.target = tail->data + tail->used;
        pipe->tailAppending = true;
        return;
    }
    uint64_t length = want;
    if (!whole && length > UnixChunkMax) length = UnixChunkMax;
    slot.length = static_cast<uint32_t>(length);
    if (pipe->chunkSpare && pipe->chunkSpare->size >= length) {
        slot.fresh = pipe->chunkSpare;
        pipe->chunkSpare = nullptr;
        slot.target = slot.fresh->data;
        return;
    }
    slot.freshSize = length < UnixChunkMin ? UnixChunkMin : static_cast<uint32_t>(length);
}

// Unlocked: allocate the fresh chunk a plan asked for.
inline bool UnixQueueAllocate(UnixWriteSlot& slot)
{
    if (!slot.freshSize) return true;
    auto* chunk = static_cast<PipeChunk*>(kmalloc(sizeof(PipeChunk) + slot.freshSize));
    if (!chunk) return false;
    chunk->next = nullptr;
    chunk->size = slot.freshSize;
    chunk->used = 0;
    chunk->read = 0;
    chunk->pad = 0;
    slot.fresh = chunk;
    slot.target = chunk->data;
    return true;
}

// Publish the first n bytes of a planned slot (n may be short after a fault).
// Returns the chunk the caller must free unlocked (a fresh chunk with n == 0).
inline PipeChunk* UnixQueuePublish(PipeBuffer* pipe, UnixWriteSlot& slot, uint32_t n)
{
    PipeChunk* unused = nullptr;
    if (slot.append) {
        pipe->tailAppending = false;
        __atomic_store_n(&pipe->chunkTail->used, pipe->chunkTail->used + n, __ATOMIC_RELEASE);
    } else if (slot.fresh) {
        if (!n) unused = slot.fresh;
        else {
            slot.fresh->used = n;
            slot.fresh->next = nullptr;
            if (pipe->chunkTail) pipe->chunkTail->next = slot.fresh;
            else pipe->chunkHead = slot.fresh;
            pipe->chunkTail = slot.fresh;
        }
    }
    slot.fresh = nullptr;
    __atomic_store_n(&pipe->streamQueued, pipe->streamQueued + n, __ATOMIC_RELEASE);
    UnixQueueCharge(pipe);
    return unused;
}

// Snapshot for an unlocked read of the next bytes.
struct UnixReadCursor { PipeChunk* chunk = nullptr; uint32_t offset = 0; };
inline UnixReadCursor UnixQueueCursor(const PipeBuffer* pipe)
{
    UnixReadCursor cursor;
    cursor.chunk = pipe->chunkHead;
    cursor.offset = cursor.chunk ? cursor.chunk->read : 0;
    return cursor;
}

// Unlocked: copy up to n published bytes from the cursor. `copy` returns the
// bytes it copied (short on a fault); returns the total copied.
template <typename Copy>
inline uint64_t UnixQueueCopyOut(UnixReadCursor cursor, uint64_t n, Copy&& copy)
{
    uint64_t done = 0;
    while (done < n && cursor.chunk) {
        const uint32_t used = __atomic_load_n(&cursor.chunk->used, __ATOMIC_ACQUIRE);
        uint64_t part = used - cursor.offset;
        if (part > n - done) part = n - done;
        if (part) {
            const uint64_t copied = copy(done, cursor.chunk->data + cursor.offset, part);
            done += copied;
            if (copied != part) break;
        }
        // Only follow next while bytes remain: those chunks were linked
        // before the snapshot, whereas the tail's next may be changing.
        if (done == n) break;
        cursor.chunk = cursor.chunk->next;
        cursor.offset = 0;
    }
    return done;
}

// Consume n queued bytes. Fully consumed chunks are returned through
// `release` (a list linked by next) for the caller to free unlocked; one
// large chunk is kept as the spare while bytes remain queued, and nothing is
// kept once the queue is empty.
inline void UnixQueueConsume(PipeBuffer* pipe, uint64_t n, PipeChunk*& release)
{
    auto drop = [&](PipeChunk* chunk) {
        if (!pipe->chunkSpare && chunk->size == UnixChunkMax) {
            chunk->used = chunk->read = 0;
            chunk->next = nullptr;
            pipe->chunkSpare = chunk;
        } else {
            chunk->next = release;
            release = chunk;
        }
    };
    if (n > pipe->streamQueued) n = pipe->streamQueued;
    __atomic_store_n(&pipe->streamQueued, pipe->streamQueued - n, __ATOMIC_RELEASE);
    while (PipeChunk* chunk = pipe->chunkHead) {
        uint64_t part = chunk->used - chunk->read;
        if (part > n) part = n;
        chunk->read += static_cast<uint32_t>(part);
        n -= part;
        if (chunk->read != chunk->used) break;
        if (chunk != pipe->chunkTail) {
            pipe->chunkHead = chunk->next;
            drop(chunk);
            continue;
        }
        // The tail: keep it for appends unless the queue is idle.
        if (!pipe->tailAppending && !pipe->streamQueued) {
            pipe->chunkHead = pipe->chunkTail = nullptr;
            chunk->next = release;
            release = chunk;
        }
        break;
    }
    if (!pipe->streamQueued && pipe->chunkSpare) {
        pipe->chunkSpare->next = release;
        release = pipe->chunkSpare;
        pipe->chunkSpare = nullptr;
    }
    UnixQueueCharge(pipe);
}

// Discard everything (the reading end is gone). Returns chunks to free.
inline PipeChunk* UnixQueueDiscard(PipeBuffer* pipe)
{
    PipeChunk* release = nullptr;
    // A writer filling the tail unlocked keeps it until it publishes (and
    // sees the read side shut down); the bytes before it are dropped.
    UnixQueueConsume(pipe, pipe->streamQueued, release);
    return release;
}

inline void UnixQueueFree(PipeChunk* list)
{
    while (list) {
        PipeChunk* next = list->next;
        kfree(list);
        list = next;
    }
}

} // namespace brook
