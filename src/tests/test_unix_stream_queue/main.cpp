// AF_UNIX chunk queue (unix_stream_queue.h): sizing, accounting, chunk
// lifetime, and a two-thread producer/consumer that follows the kernel's
// protocol (plan under the lock, copy unlocked, publish/consume under the
// lock) and checks every byte arrives once and in order.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include "../../kernel/src/unix_stream_queue.h"

using namespace brook;

static std::atomic<long> g_live{0};
extern "C" void* kmalloc(uint64_t size) { void* p = std::malloc(size); if (p) ++g_live; return p; }
extern "C" void kfree(void* p) { if (p) { --g_live; std::free(p); } }

static PipeBuffer* NewPipe(uint32_t limit)
{
    auto* pipe = PipeBufferCreateUnix(limit);
    pipe->readers = pipe->writers = 1;
    return pipe;
}

// Write `n` bytes the way UnixSocketSend does (one slot). Returns bytes queued.
static uint64_t WriteOnce(PipeBuffer* pipe, const char* bytes, uint64_t n, bool record = false)
{
    UnixWriteSlot slot;
    SpinLockAcquire(&pipe->lock);
    if (!record) UnixQueueAutotune(pipe, n);
    const uint64_t room = UnixQueueRoom(pipe);
    if (!room || (record && n > room)) { SpinLockRelease(&pipe->lock); return 0; }
    UnixQueuePlanWrite(pipe, n < room ? n : room, record, slot);
    SpinLockRelease(&pipe->lock);
    assert(UnixQueueAllocate(slot));
    std::memcpy(slot.target, bytes, slot.length);
    SpinLockAcquire(&pipe->lock);
    PipeChunk* unused = UnixQueuePublish(pipe, slot, slot.length);
    SpinLockRelease(&pipe->lock);
    assert(!unused);
    return slot.length;
}

static uint64_t ReadOnce(PipeBuffer* pipe, char* out, uint64_t n, bool peek = false)
{
    SpinLockAcquire(&pipe->lock);
    if (n > pipe->streamQueued) n = pipe->streamQueued;
    const UnixReadCursor cursor = UnixQueueCursor(pipe);
    SpinLockRelease(&pipe->lock);
    const uint64_t copied = UnixQueueCopyOut(cursor, n, [&](uint64_t at, const char* source, uint64_t part) {
        std::memcpy(out + at, source, part); return part;
    });
    assert(copied == n);
    if (peek) return copied;
    PipeChunk* release = nullptr;
    SpinLockAcquire(&pipe->lock);
    UnixQueueConsume(pipe, copied, release);
    SpinLockRelease(&pipe->lock);
    UnixQueueFree(release);
    return copied;
}

static void Sizing()
{
    // Linux doubling, wmem_max clamp (negative = max), minimums.
    assert(UnixBufferFromRequest(100000, true) == 200000);
    assert(UnixBufferFromRequest(1, true) == UnixSendBufferMin);
    assert(UnixBufferFromRequest(1, false) == UnixReceiveBufferMin);
    assert(UnixBufferFromRequest(-1, true) == 2 * UnixBufferRequestMax);
    assert(UnixBufferFromRequest(64 << 20, true) == 16u << 20);
}

static void SmallWritesShareOneChunk()
{
    auto* pipe = NewPipe(UnixSendBufferDefault);
    assert(pipe->count() == 0 && pipe->space() == UnixSendBufferDefault && pipe->unixWritable());
    char out[64] = {};
    for (int i = 0; i < 10; ++i) assert(WriteOnce(pipe, "abcd", 4) == 4);
    assert(pipe->chunkHead && pipe->chunkHead == pipe->chunkTail && pipe->chunkHead->size == UnixChunkMin);
    assert(pipe->count() == 40);
    assert(ReadOnce(pipe, out, 6, true) == 6 && std::memcmp(out, "abcdab", 6) == 0 && pipe->count() == 40);
    assert(ReadOnce(pipe, out, 6) == 6 && pipe->count() == 34);
    assert(ReadOnce(pipe, out, 64) == 34 && std::memcmp(out, "cdabcd", 6) == 0);
    // An idle direction holds no memory.
    assert(!pipe->chunkHead && !pipe->chunkTail && !pipe->chunkSpare && pipe->empty());
    PipeBufferFree(pipe);
    assert(g_live == 0);
}

static void LargeWritesUseBigChunksAndOneSpare()
{
    auto* pipe = NewPipe(UnixSendBufferDefault);
    std::vector<char> big(5u << 20), out(big.size());
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i * 7 + 3);
    // Autotune: one write that does not fit grows the limit past the default.
    uint64_t queued = 0;
    while (queued < big.size()) {
        const uint64_t n = WriteOnce(pipe, big.data() + queued, big.size() - queued);
        assert(n && n <= UnixChunkMax);
        queued += n;
    }
    assert(pipe->streamLimit == 8u << 20 && pipe->count() == big.size());
    assert(g_unixStreamExcess == big.size() - UnixStreamBaseCharge);
    // Reading in odd sizes across chunk boundaries keeps one spare chunk.
    uint64_t got = 0;
    while (got < big.size()) {
        got += ReadOnce(pipe, out.data() + got, 777777);
        if (got < big.size()) assert(!pipe->chunkSpare || pipe->chunkSpare->size == UnixChunkMax);
    }
    assert(std::memcmp(big.data(), out.data(), big.size()) == 0);
    assert(!pipe->chunkHead && !pipe->chunkSpare && g_unixStreamExcess == 0);
    PipeBufferFree(pipe);
    assert(g_live == 0);
}

static void LockedLimitAndBudget()
{
    auto* pipe = NewPipe(UnixBufferFromRequest(8192, true));
    pipe->limitLocked = true;
    std::vector<char> big(1 << 20, 'x');
    assert(WriteOnce(pipe, big.data(), big.size()) == 16384); // no autotune
    assert(WriteOnce(pipe, big.data(), 1) == 0 && pipe->space() == 0 && !pipe->unixWritable());
    std::vector<char> out(16384);
    assert(ReadOnce(pipe, out.data(), 8000) == 8000 && !pipe->unixWritable());
    assert(ReadOnce(pipe, out.data(), 192) == 192 && pipe->unixWritable()); // half drained
    char rest[16384];
    ReadOnce(pipe, rest, sizeof rest);
    PipeBufferFree(pipe);
    // The global budget caps bytes above the base charge.
    __atomic_store_n(&g_unixStreamExcess, UnixStreamExcessBudget - 1000, __ATOMIC_RELAXED);
    auto* other = NewPipe(16u << 20);
    other->limitLocked = true;
    assert(UnixQueueRoom(other) == UnixStreamBaseCharge + 1000);
    __atomic_store_n(&g_unixStreamExcess, 0, __ATOMIC_RELAXED);
    PipeBufferFree(other);
    assert(g_live == 0);
}

static void RecordsAreWhole()
{
    auto* pipe = NewPipe(UnixSendBufferMin);
    pipe->limitLocked = true;
    std::vector<char> rec(4000, 'r');
    assert(WriteOnce(pipe, rec.data(), rec.size(), true) == 4000);
    assert(WriteOnce(pipe, rec.data(), rec.size(), true) == 0); // does not fit: nothing queued
    assert(pipe->count() == 4000);
    std::vector<char> out(4000);
    ReadOnce(pipe, out.data(), 4000);
    PipeBufferFree(pipe);
    assert(g_live == 0);
}

static void DiscardFreesEverything()
{
    auto* pipe = NewPipe(UnixSendBufferDefault);
    std::vector<char> big(3u << 20, 'd');
    uint64_t queued = 0;
    while (queued < big.size()) queued += WriteOnce(pipe, big.data() + queued, big.size() - queued);
    SpinLockAcquire(&pipe->lock);
    PipeChunk* release = UnixQueueDiscard(pipe);
    SpinLockRelease(&pipe->lock);
    UnixQueueFree(release);
    assert(pipe->count() == 0 && !pipe->chunkHead && g_unixStreamExcess == 0);
    PipeBufferFree(pipe);
    assert(g_live == 0);
}

// One writer thread appends variable-size pieces (tail appends and fresh
// chunks), one reader consumes in variable sizes; the stream must match.
static void ProducerConsumer()
{
    auto* pipe = NewPipe(UnixSendBufferDefault);
    constexpr uint64_t total = 96ull << 20;
    std::atomic<bool> failed{false};
    std::thread writer([&] {
        std::vector<char> buffer(3u << 20);
        uint64_t sent = 0, seed = 1;
        while (sent < total) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            uint64_t want = (seed >> 33) % 3 == 0 ? (seed >> 20) % 64 + 1 : (seed >> 20) % buffer.size() + 1;
            if (want > total - sent) want = total - sent;
            for (uint64_t i = 0; i < want; ++i) buffer[i] = static_cast<char>((sent + i) * 131 >> 3);
            uint64_t done = 0;
            while (done < want) {
                const uint64_t n = WriteOnce(pipe, buffer.data() + done, want - done);
                if (!n) std::this_thread::yield();
                done += n;
            }
            sent += want;
        }
    });
    std::thread reader([&] {
        std::vector<char> buffer(2u << 20);
        uint64_t received = 0, seed = 7;
        while (received < total) {
            seed = seed * 2862933555777941757ull + 3037000493ull;
            const uint64_t want = (seed >> 40) % buffer.size() + 1;
            const uint64_t n = ReadOnce(pipe, buffer.data(), want);
            if (!n) { std::this_thread::yield(); continue; }
            for (uint64_t i = 0; i < n; ++i)
                if (buffer[i] != static_cast<char>((received + i) * 131 >> 3)) { failed = true; return; }
            received += n;
        }
    });
    writer.join();
    reader.join();
    assert(!failed);
    assert(pipe->count() == 0 && !pipe->chunkHead && !pipe->chunkSpare && g_unixStreamExcess == 0);
    PipeBufferFree(pipe);
    assert(g_live == 0);
}

int main()
{
    Sizing();
    SmallWritesShareOneChunk();
    LargeWritesUseBigChunksAndOneSpare();
    LockedLimitAndBudget();
    RecordsAreWhole();
    DiscardFreesEverything();
    ProducerConsumer();
    std::puts("test_unix_stream_queue: all passed");
    return 0;
}
