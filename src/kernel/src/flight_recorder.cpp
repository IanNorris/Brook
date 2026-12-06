#include "flight_recorder.h"

namespace brook::flight {
namespace {

constexpr unsigned TokenShift = 12, GenerationShift = 34;
constexpr uint64_t Retired = uint64_t{1} << 32, Reserved = uint64_t{1} << 33;
constexpr uint64_t CountMask = 0xffffffff;
constexpr uint32_t MaxGeneration = (1u << (32 - TokenShift)) - 1;

bool Matches(uint64_t state, TaskToken token)
{
    return !(state & Reserved) && (state >> GenerationShift) == (token >> TokenShift);
}

unsigned RefIndex(const Chunk& chunk, TaskToken token)
{
    for (unsigned i = 0; i < chunk.taskCount; ++i)
        if (chunk.tasks[i] == token) return i;
    return chunk.taskCount;
}

void Add(uint64_t& counter, uint64_t amount = 1)
{
    __atomic_fetch_add(&counter, amount, __ATOMIC_RELAXED);
}

uint64_t Get(const uint64_t& counter)
{
    return __atomic_load_n(&counter, __ATOMIC_RELAXED);
}

} // namespace

bool TaskDirectory::Init(TaskSlot* entries, uint16_t length)
{
    if (slots || !entries || !length || length > MaxTaskSlots) return false;
    slots = entries;
    count = length;
    for (unsigned i = 0; i < count; ++i) slots[i].state = 0;
    return true;
}

TaskSlot* TaskDirectory::Find(TaskToken token) const
{
    const unsigned index = token & MaxTaskSlots;
    return index && index <= count && token >> TokenShift ? &slots[index - 1] : nullptr;
}

TaskToken TaskDirectory::Register(const TaskIdentity& identity)
{
    for (unsigned i = 0; i < count; ++i) {
        auto& slot = slots[i];
        uint64_t prior = __atomic_load_n(&slot.state, __ATOMIC_ACQUIRE);
        if (prior && (!(prior & Retired) || (prior & CountMask))) continue;
        auto generation = static_cast<uint32_t>(prior >> GenerationShift);
        if (generation == MaxGeneration) continue; // Never give a stale token authority again.
        const uint64_t next = uint64_t{++generation} << GenerationShift;
        if (!__atomic_compare_exchange_n(&slot.state, &prior, next | Reserved, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        slot.identity = identity;
        slot.identity.name[sizeof(slot.identity.name) - 1] = 0;
        __atomic_store_n(&slot.state, next, __ATOMIC_RELEASE);
        return (generation << TokenShift) | (i + 1);
    }
    return 0;
}

bool TaskDirectory::Retire(TaskToken token)
{
    auto* slot = Find(token);
    if (!slot) return false;
    uint64_t state = __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
    while (Matches(state, token) && !(state & Retired)) {
        if (__atomic_compare_exchange_n(&slot->state, &state, state | Retired, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
    return false;
}

bool TaskDirectory::Retain(TaskToken token)
{
    auto* slot = Find(token);
    if (!slot) return false;
    uint64_t state = __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        if (!Matches(state, token) || (state & Retired) || (state & CountMask) == CountMask) return false;
        if (__atomic_compare_exchange_n(&slot->state, &state, state + 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
    return false;
}

bool TaskDirectory::Release(TaskToken token)
{
    // A retained generation cannot change until its last reference goes away.
    auto* slot = Find(token);
    if (!slot) return false;
    const auto state = __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
    if (!Matches(state, token) || !(state & CountMask)) return false;
    __atomic_fetch_sub(&slot->state, 1, __ATOMIC_ACQ_REL);
    return true;
}

bool TaskDirectory::ReadRetained(TaskToken token, TaskIdentity& out) const
{
    out = {};
    auto* slot = Find(token);
    if (!slot) return false;
    const uint64_t state = __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
    if (!Matches(state, token) || !(state & CountMask)) return false;
    out = slot->identity;
    return true;
}

struct Shard::Guard {
    bool* gate;
    bool acquired;
    explicit Guard(bool& flag) : gate(&flag), acquired(!__atomic_test_and_set(gate, __ATOMIC_ACQUIRE)) {}
    ~Guard() { if (acquired) __atomic_clear(gate, __ATOMIC_RELEASE); }
};

bool Shard::Init(Chunk* storage, uint16_t total, uint16_t spare, TaskDirectory& taskDirectory)
{
    if (chunks || !storage || total < 3 || !spare || spare >= total) return false;
    chunks = storage;
    directory = &taskDirectory;
    chunkCount = total;
    normalCount = total - spare;
    freeHead = 0;
    for (unsigned i = 0; i < total; ++i) {
        chunks[i].count = 0;
        chunks[i].taskCount = 0;
        chunks[i].next = i + 1 == total ? NoChunk : static_cast<uint16_t>(i + 1);
    }
    return true;
}

bool Shard::Sample(uint64_t timeUs, TaskToken task, uint64_t rip, bool user)
{
    return Append(timeUs, user ? RecordKind::UserSample : RecordKind::Sample, task, 0, rip);
}

bool Shard::Switch(uint64_t timeUs, TaskToken outgoing, TaskToken incoming, uint32_t state)
{
    return Append(timeUs, RecordKind::Switch, outgoing, incoming, uint64_t{state} << 32);
}

bool Shard::Mark(uint64_t timeUs, TaskToken task, Marker marker, uint64_t id, uint64_t value)
{
    const auto tag = static_cast<uint32_t>(marker);
    if (tag < static_cast<uint32_t>(Marker::GlassPresent) || tag > static_cast<uint32_t>(Marker::FaultSignal)) {
        Add(loss.invalidMarkers);
        return false;
    }
    return Append(timeUs, RecordKind::Marker, task, tag, id, value);
}

bool Shard::RoomFor(const Chunk& chunk, uint64_t timeUs, unsigned records, TaskToken first, TaskToken second) const
{
    if (chunk.sealed || timeUs - chunk.baseUs > MaxDeltaUs || chunk.count + records > RecordsPerChunk)
        return false;
    const bool addFirst = first && RefIndex(chunk, first) == chunk.taskCount;
    const bool addSecond = second && second != first && RefIndex(chunk, second) == chunk.taskCount;
    return chunk.taskCount + unsigned(addFirst) + unsigned(addSecond) <= TasksPerChunk;
}

TaskToken Shard::Remember(Chunk& chunk, TaskToken token)
{
    if (!token || RefIndex(chunk, token) != chunk.taskCount) return token;
    if (!directory->Retain(token)) {
        Add(loss.unknownTasks);
        return 0;
    }
    chunk.tasks[chunk.taskCount++] = token;
    return token;
}

bool Shard::Append(uint64_t timeUs, RecordKind kind, TaskToken first, TaskToken second,
                   uint64_t payload, uint64_t extension)
{
    if (!chunks) return false;
    Guard guard(busy);
    if (!guard.acquired) {
        Add(loss.busyEvents);
        return false;
    }
    if (timeUs < lastTime) {
        Add(loss.clockEvents);
        return false;
    }
    const bool marker = kind == RecordKind::Marker;
    const auto spareTask = kind == RecordKind::Switch ? second : 0;
    if (tail == NoChunk || !RoomFor(chunks[tail], timeUs, marker ? 2 : 1, first, spareTask)) {
        if (tail != NoChunk && !chunks[tail].sealed) chunks[tail].sealed = true;
        if (NewChunk(timeUs) == NoChunk) {
            Add(loss.storageEvents);
            return false;
        }
    }
    auto& chunk = chunks[tail];
    const auto delta = static_cast<uint32_t>(timeUs - chunk.baseUs);
    const auto task = Remember(chunk, first);
    if (kind == RecordKind::Switch) payload |= Remember(chunk, second);
    chunk.records[chunk.count++] = {(static_cast<uint32_t>(kind) << 28) | delta, task, payload};
    if (marker) {
        chunk.records[chunk.count++] = {(static_cast<uint32_t>(RecordKind::MarkerValue) << 28) | delta,
                                        second, extension};
    }
    chunk.lastUs = lastTime = timeUs;
    return true;
}

bool Shard::Held(uint16_t index) const
{
    const uint64_t sequence = chunks[index].sequence;
    return frozen && sequence >= heldFirst && sequence <= heldLast;
}

bool Shard::Evict(uint64_t nowUs)
{
    if (head == NoChunk) return false;
    const auto candidate = Held(head) ? chunks[heldTail].next : head;
    if (candidate == NoChunk) return false;
    auto& chunk = chunks[candidate];

    const uint64_t start = nowUs > HistoryUs ? nowUs - HistoryUs : 0;
    if (chunk.lastUs >= start) {
        unsigned first = 0;
        if (chunk.baseUs < start) {
            unsigned end = chunk.count;
            while (first < end) {
                const unsigned mid = (first + end) / 2;
                if (chunk.baseUs + chunk.records[mid].DeltaUs() < start) first = mid + 1;
                else end = mid;
            }
        }
        Add(loss.overwrittenRecords, chunk.count - first);
    }

    if (chunk.previous == NoChunk) head = chunk.next;
    else chunks[chunk.previous].next = chunk.next;
    if (chunk.next == NoChunk) tail = chunk.previous;
    else chunks[chunk.next].previous = chunk.previous;
    for (unsigned i = 0; i < chunk.taskCount; ++i) directory->Release(chunk.tasks[i]);
    chunk.next = freeHead;
    freeHead = candidate;
    --used;
    return true;
}

uint16_t Shard::NewChunk(uint64_t nowUs)
{
    if (nextSequence == ~uint64_t{0}) return NoChunk;
    const uint16_t limit = frozen ? chunkCount : normalCount;
    // Bounded producer reclaim. After an exclusive save, replenish the
    // reserve gradually or from the worker's explicit TrimOne calls.
    if (used > limit) Evict(nowUs);
    if (used >= limit && !Evict(nowUs)) return NoChunk;
    if (freeHead == NoChunk) return NoChunk;

    const auto index = freeHead;
    auto& chunk = chunks[index];
    freeHead = chunk.next;
    chunk.baseUs = chunk.lastUs = nowUs;
    chunk.sequence = ++nextSequence;
    chunk.count = chunk.taskCount = 0;
    chunk.previous = tail;
    chunk.next = NoChunk;
    chunk.sealed = false;
    if (tail != NoChunk) chunks[tail].next = index;
    else head = index;
    tail = index;
    ++used;
    return index;
}

FreezeResult Shard::TryFreeze(Snapshot& view, uint64_t epoch, uint64_t cutoffUs)
{
    if (!chunks || view.Active() || !epoch) return FreezeResult::Invalid;
    Guard guard(busy);
    if (!guard.acquired || frozen) return FreezeResult::Busy;
    if (epoch <= lastEpoch) return FreezeResult::Invalid;
    if (used > normalCount) return FreezeResult::NeedsReserve;

    if (tail != NoChunk) chunks[tail].sealed = true;
    frozen = true;
    heldFirst = head == NoChunk ? 0 : chunks[head].sequence;
    heldLast = tail == NoChunk ? 0 : chunks[tail].sequence;
    heldTail = tail;
    lastEpoch = epoch;
    view.owner = this;
    view.start = cutoffUs > HistoryUs ? cutoffUs - HistoryUs : 0;
    view.end = cutoffUs;
    view.epoch = epoch;
    view.loss = ReadLoss();
    view.cursor = head;
    view.tail = tail;
    return FreezeResult::Ready;
}

bool Snapshot::Next(ChunkView& out)
{
    out = {};
    if (!owner) return false;
    while (cursor != NoChunk) {
        const auto& chunk = owner->chunks[cursor];
        // The producer may update only the held tail's link. Never read it.
        cursor = cursor == tail ? NoChunk : chunk.next;
        unsigned first = 0, pastLast = chunk.count;
        while (first < pastLast && chunk.baseUs + chunk.records[first].DeltaUs() < start) ++first;
        while (pastLast > first && chunk.baseUs + chunk.records[pastLast - 1].DeltaUs() > end) --pastLast;
        if (first < pastLast) {
            out = {chunk.records + first, chunk.baseUs, static_cast<uint16_t>(pastLast - first)};
            return true;
        }
    }
    return false;
}

bool Shard::Release(Snapshot& view)
{
    if (view.owner != this) return false;
    Guard guard(busy);
    if (!guard.acquired || !frozen || view.epoch != lastEpoch) return false;
    frozen = false;
    heldTail = NoChunk;
    view.owner = nullptr;
    view.cursor = view.tail = NoChunk;
    return true;
}

bool Shard::TrimOne(uint64_t nowUs)
{
    Guard guard(busy);
    return guard.acquired && !frozen && used > normalCount && Evict(nowUs);
}

Loss Shard::ReadLoss() const
{
    return {Get(loss.busyEvents), Get(loss.clockEvents), Get(loss.storageEvents), Get(loss.invalidMarkers),
            Get(loss.unknownTasks), Get(loss.overwrittenRecords)};
}

} // namespace brook::flight
