#pragma once

#include <stdint.h>

namespace brook::flight {

inline constexpr uint64_t HistoryUs = 30'000'000;
inline constexpr uint16_t RecordsPerChunk = 256;
inline constexpr uint16_t TasksPerChunk = 32;
inline constexpr uint16_t MaxTaskSlots = 4095;
inline constexpr uint16_t NoChunk = 0xffff;

using TaskToken = uint32_t; // 20-bit generation, 12-bit slot number plus one.

struct TaskIdentity {
    uint64_t incarnation{};
    uint32_t pid{}, tid{};
    char name[32]{};
};

struct TaskSlot {
    uint64_t state{};
    TaskIdentity identity{};
};

class TaskDirectory {
public:
    TaskDirectory() = default;
    TaskDirectory(const TaskDirectory&) = delete;
    TaskDirectory& operator=(const TaskDirectory&) = delete;

    // Fresh boot-owned storage. Entries never move while the recorder is in use.
    bool Init(TaskSlot* entries, uint16_t count);
    TaskToken Register(const TaskIdentity& identity);
    bool Retire(TaskToken token);

    // Bounded for use on an IRQ producer. One successful retain must be released.
    bool Retain(TaskToken token);
    bool Release(TaskToken token);

    // The caller owns a retain (directly, or via a snapshot's immutable chunk).
    bool ReadRetained(TaskToken token, TaskIdentity& out) const;

private:
    TaskSlot* slots{};
    uint16_t count{};
    TaskSlot* Find(TaskToken token) const;
};

enum class RecordKind : uint32_t {
    Sample = 1, UserSample, Switch, Marker, MarkerValue,
};
enum class Marker : uint32_t {
    GlassPresent = 1, GlassRetry, HidReport, SchedulerWatch, FaultSignal,
};
inline constexpr uint32_t MaxDeltaUs = (1u << 28) - 1;

struct CompactRecord {
    uint32_t timeAndKind;
    TaskToken task;
    // Sample: RIP. Switch: incoming token low 32, outgoing state high 32.
    // Marker: id. Immediately followed by MarkerValue with kind tag and value.
    uint64_t payload;

    RecordKind Kind() const { return static_cast<RecordKind>(timeAndKind >> 28); }
    uint32_t DeltaUs() const { return timeAndKind & MaxDeltaUs; }
};
static_assert(sizeof(CompactRecord) == 16);

struct alignas(64) Chunk {
    CompactRecord records[RecordsPerChunk];
    TaskToken tasks[TasksPerChunk];
    uint64_t baseUs, lastUs, sequence;
    uint16_t previous, next, count, taskCount;
    bool sealed;
};

struct Loss {
    uint64_t busyEvents{};       // Metadata gate occupied. Producer never waits.
    uint64_t clockEvents{};      // Monotonic timestamp moved backwards.
    uint64_t storageEvents{};    // No writable chunk.
    uint64_t invalidMarkers{};
    uint64_t unknownTasks{};     // Missing or stale task tokens replaced by zero.
    uint64_t overwrittenRecords{}; // Unexpired records displaced by pressure.
};

struct ChunkView {
    const CompactRecord* records{};
    uint64_t baseUs{};
    uint16_t count{};
};

class Shard;

class Snapshot {
public:
    Snapshot() = default;
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

    // Single worker ownership. Any returned span is valid until Release.
    bool Next(ChunkView& out);
    uint64_t StartUs() const { return start; }
    uint64_t EndUs() const { return end; }
    uint64_t Epoch() const { return epoch; }
    Loss LossAtFreeze() const { return loss; }
    bool Active() const { return owner != nullptr; }

private:
    friend class Shard;
    const Shard* owner{};
    uint64_t start{}, end{}, epoch{};
    Loss loss{};
    uint16_t cursor{NoChunk}, tail{NoChunk};
};

enum class FreezeResult { Ready, Busy, NeedsReserve, Invalid };

class Shard {
public:
    Shard() = default;
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    // Preallocated storage, one IRQ producer per CPU. The same caller may
    // retain a snapshot while recording continues into spare chunks.
    bool Init(Chunk* storage, uint16_t total, uint16_t spare, TaskDirectory& taskDirectory);
    bool Sample(uint64_t timeUs, TaskToken task, uint64_t rip, bool userMode);
    bool Switch(uint64_t timeUs, TaskToken outgoing, TaskToken incoming, uint32_t state);
    bool Mark(uint64_t timeUs, TaskToken task, Marker marker, uint64_t id, uint64_t value);

    // These never acquire a blocking lock. Worker-side callers may retry.
    FreezeResult TryFreeze(Snapshot& view, uint64_t epoch, uint64_t cutoffUs);
    bool Release(Snapshot& view);
    // After a completed save, return at most one excess chunk to the reserve.
    bool TrimOne(uint64_t nowUs);
    Loss ReadLoss() const;

private:
    friend class Snapshot;
    struct Guard;
    Chunk* chunks{};
    TaskDirectory* directory{};
    uint16_t chunkCount{}, normalCount{}, used{};
    uint16_t head{NoChunk}, tail{NoChunk}, freeHead{NoChunk}, heldTail{NoChunk};
    uint64_t nextSequence{}, lastTime{}, lastEpoch{}, heldFirst{}, heldLast{};
    bool busy{}, frozen{};
    Loss loss{};

    bool Append(uint64_t timeUs, RecordKind kind, TaskToken first, TaskToken second,
                uint64_t payload, uint64_t extension = 0);
    uint16_t NewChunk(uint64_t nowUs);
    bool Evict(uint64_t nowUs);
    bool Held(uint16_t index) const;
    bool RoomFor(const Chunk& chunk, uint64_t timeUs, unsigned records, TaskToken first, TaskToken second) const;
    TaskToken Remember(Chunk& chunk, TaskToken token);
};

} // namespace brook::flight
