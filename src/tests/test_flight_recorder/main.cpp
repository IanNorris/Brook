#include "flight_recorder.h"
#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <thread>
#include <vector>

using namespace brook::flight;

static TaskIdentity Task(uint64_t incarnation, const char* name)
{
    TaskIdentity identity{incarnation, 185, 202, {}};
    std::strncpy(identity.name, name, sizeof(identity.name) - 1);
    return identity;
}

static void TestIdentityAndRelease()
{
    TaskSlot slots[1]{};
    TaskDirectory directory;
    assert(directory.Init(slots, 1));
    assert(!directory.Init(slots, 1));
    const auto probe = directory.Register(Task(7, "glxtest"));
    assert(probe && directory.Retain(probe));
    assert(directory.Retire(probe));
    assert(!directory.Retain(probe));
    assert(directory.Register(Task(8, "replacement")) == 0);
    TaskIdentity identity{};
    assert(directory.ReadRetained(probe, identity));
    assert(identity.incarnation == 7 && !std::strcmp(identity.name, "glxtest"));
    assert(directory.Release(probe));
    assert(!directory.Release(probe));

    const auto replacement = directory.Register(Task(8, "replacement"));
    assert(replacement && replacement != probe && directory.Retain(replacement));
    assert(!directory.Release(probe));
    assert(!directory.ReadRetained(probe, identity));
    assert(!directory.Retire(probe));
    assert(directory.ReadRetained(replacement, identity));
    assert(identity.incarnation == 8 && !std::strcmp(identity.name, "replacement"));
    assert(directory.Release(replacement));
}

static void TestGenerationExhaustion()
{
    TaskSlot slot{};
    TaskDirectory directory;
    assert(directory.Init(&slot, 1));
    TaskToken last = 0;
    for (uint64_t i = 1; i < (1u << 20); ++i) {
        const auto token = directory.Register(Task(i, "reused numeric identity"));
        assert(token > last && directory.Retire(token));
        last = token;
    }
    assert(!directory.Register(Task(1, "no generation wrap")));
    assert(!directory.Retain(last));
}

static void TestTimestampAndMarkerBoundaries()
{
    TaskDirectory directory;
    TaskSlot slots[3]{};
    Chunk chunks[6]{};
    Shard shard;
    Snapshot snapshot, second;
    assert(directory.Init(slots, 3));
    assert(shard.Init(chunks, 6, 2, directory));
    assert(!shard.Init(chunks, 6, 2, directory));
    const auto app = directory.Register(Task(8, "app"));
    const auto glass = directory.Register(Task(9, "glass"));
    assert(app && glass);
    assert(shard.Sample(0, app, 0x1000, false));
    for (uint64_t i = 0; i < RecordsPerChunk - 2; ++i)
        assert(shard.Sample(HistoryUs + i, app, 0x2000 + i, true));

    const auto at = HistoryUs + RecordsPerChunk - 2;
    const uint64_t id = 0xaabbccddeeff0102, value = 0x8877665544332211;
    assert(shard.Mark(at, glass, Marker::GlassRetry, id, value));
    assert(!shard.Mark(at, glass, static_cast<Marker>(999), id, value));
    assert(shard.Switch(at + 1, app, glass, 3));
    assert(!shard.Sample(at, app, 0x3000, false));
    assert(shard.Sample(at + 2, app, 0x3000, false));
    assert(shard.TryFreeze(snapshot, 1, at + 1) == FreezeResult::Ready);
    assert(shard.TryFreeze(second, 2, at + 2) == FreezeResult::Busy);
    assert(snapshot.StartUs() == at + 1 - HistoryUs && snapshot.EndUs() == at + 1);
    assert(snapshot.Epoch() == 1);
    ChunkView span{};
    assert(snapshot.Next(span));
    assert(span.count == RecordsPerChunk - 2);
    assert(span.records[0].Kind() == RecordKind::UserSample);
    assert(span.records[0].DeltaUs() + span.baseUs == HistoryUs);
    assert(snapshot.Next(span) && span.count == 3 && span.baseUs == at);
    assert(span.records[0].Kind() == RecordKind::Marker && span.records[0].task == glass);
    assert(span.records[0].payload == id);
    assert(span.records[1].Kind() == RecordKind::MarkerValue && span.records[1].payload == value);
    assert(span.records[1].task == static_cast<uint32_t>(Marker::GlassRetry));
    assert(span.records[2].Kind() == RecordKind::Switch && span.records[2].task == app);
    assert(span.records[2].payload == ((uint64_t{3} << 32) | glass));
    assert(!snapshot.Next(span));
    assert(shard.ReadLoss().clockEvents == 1 && shard.ReadLoss().invalidMarkers == 1);
    assert(shard.Release(snapshot));
    assert(!snapshot.Active() && !snapshot.Next(span));
    assert(!shard.Release(snapshot));
    assert(shard.TryFreeze(snapshot, 1, at) == FreezeResult::Invalid);
}

static void TestReserveAndExitedTask()
{
    TaskDirectory directory;
    TaskSlot slots[2]{};
    Chunk chunks[5]{};
    Shard shard;
    Snapshot snapshot, next;
    assert(directory.Init(slots, 2) && shard.Init(chunks, 5, 2, directory));
    const auto exited = directory.Register(Task(42, "pressure-vessel"));
    const auto live = directory.Register(Task(43, "compositor"));
    unsigned initial = RecordsPerChunk * 3;
    for (unsigned i = 1; i <= initial; ++i)
        assert(shard.Sample(i, exited, i, false));
    assert(directory.Retire(exited));
    assert(shard.TryFreeze(snapshot, 1, initial) == FreezeResult::Ready);

    // Simulate a slow save on the captured epoch. Writers first fill the
    // reserve, then reuse their own new chunks while the snapshot is held.
    for (unsigned i = initial + 1; i <= initial + RecordsPerChunk * 6; ++i)
        assert(shard.Sample(i, live, i, false));
    assert(!directory.Register(Task(44, "same numeric pid and tid")));
    assert(shard.ReadLoss().overwrittenRecords == 4 * RecordsPerChunk);
    assert(snapshot.LossAtFreeze().overwrittenRecords == 0);
    assert(shard.ReadLoss().storageEvents == 0);

    ChunkView span{};
    unsigned expected = 1;
    while (snapshot.Next(span)) {
        for (unsigned i = 0; i < span.count; ++i) {
            assert(span.records[i].payload == expected++);
            assert(span.records[i].task == exited);
        }
        TaskIdentity identity{};
        assert(directory.ReadRetained(exited, identity) && identity.incarnation == 42);
    }
    assert(expected == initial + 1);

    assert(shard.Release(snapshot));
    assert(shard.TryFreeze(next, 2, HistoryUs) == FreezeResult::NeedsReserve);
    assert(shard.TrimOne(HistoryUs + 50'000));
    assert(shard.TrimOne(HistoryUs + 50'000));
    assert(!shard.TrimOne(HistoryUs + 50'000));
    assert(!directory.Register(Task(44, "last chunk still retained")));
    for (unsigned i = 0; i < RecordsPerChunk * 2; ++i)
        assert(shard.Sample(HistoryUs + 50'001 + i, live, i, false));
    const auto reused = directory.Register(Task(44, "new generation"));
    assert(reused && reused != exited);
    assert(!directory.Retain(exited));
    assert(shard.Sample(HistoryUs + 99'000, exited, 0, false));
    assert(shard.ReadLoss().unknownTasks == 1);
    assert(shard.TryFreeze(next, 2, HistoryUs + 99'000) == FreezeResult::Ready);
    assert(shard.Release(next));
}

static void TestTwelveCpuRateModel()
{
    // Rates sum to 154,344 events/s. A deliberately skewed model gives the
    // four hottest CPUs 132,000/s instead of assuming an equal split.
    constexpr unsigned rate[]{36'000,34'000,32'000,30'000,4'000,4'000,4'000,4'000,2'000,2'000,1'000,1'344};
    TaskDirectory directory;
    TaskSlot slots[1]{};
    assert(directory.Init(slots, 1));
    const auto task = directory.Register(Task(76, "model app"));
    std::array<Shard, 12> shards{};
    std::array<std::vector<Chunk>, 12> storage;
    std::array<Snapshot, 12> views;
    for (unsigned cpu = 0; cpu < shards.size(); ++cpu) {
        const unsigned attempted = rate[cpu] * 30;
        const unsigned capacity = (attempted + RecordsPerChunk - 1) / RecordsPerChunk + 6;
        storage[cpu].resize(capacity);
        assert(shards[cpu].Init(storage[cpu].data(), capacity, 4, directory));
        for (unsigned i = 0; i < attempted; ++i)
            assert(shards[cpu].Switch(HistoryUs * i / attempted, task, task, 1));
        assert(shards[cpu].TryFreeze(views[cpu], 1, HistoryUs) == FreezeResult::Ready);
    }
    uint64_t total = 0;
    for (unsigned cpu = 0; cpu < shards.size(); ++cpu) {
        const auto loss = shards[cpu].ReadLoss();
        assert(!loss.busyEvents && !loss.clockEvents && !loss.storageEvents && !loss.overwrittenRecords);
        ChunkView span{};
        uint64_t records = 0;
        while (views[cpu].Next(span)) {
            for (unsigned i = 0; i < span.count; ++i) {
                const uint64_t expected = HistoryUs * records++ / (rate[cpu] * 30);
                assert(span.baseUs + span.records[i].DeltaUs() == expected);
                assert(span.records[i].task == task && span.records[i].Kind() == RecordKind::Switch);
            }
        }
        assert(records == rate[cpu] * 30);
        total += records;
        assert(shards[cpu].Release(views[cpu]));
    }
    assert(total == 154'344 * 30);
}

static void TestConcurrentSave()
{
    constexpr unsigned kCpus = 12, workers = 4, warm = 1400, burst = 16'000;
    TaskDirectory directory;
    TaskSlot slots[2]{};
    assert(directory.Init(slots, 2));
    const auto old = directory.Register(Task(99, "exited app"));
    const auto live = directory.Register(Task(100, "active app"));
    std::array<Shard, kCpus> shards{};
    std::array<std::vector<Chunk>, kCpus> storage;
    std::array<Snapshot, kCpus> views;
    for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
        storage[cpu].resize(9);
        assert(shards[cpu].Init(storage[cpu].data(), 9, 2, directory));
        for (unsigned i = 0; i < warm; ++i)
            assert(shards[cpu].Sample(i, old, i, false));
        assert(shards[cpu].TryFreeze(views[cpu], 1, warm) == FreezeResult::Ready);
    }
    assert(directory.Retire(old));
    std::atomic<bool> start{false};
    std::array<std::thread, workers> producers;
    for (unsigned worker = 0; worker < workers; ++worker) {
        producers[worker] = std::thread([&, worker] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (unsigned i = 0; i < burst; ++i) {
                for (unsigned cpu = worker; cpu < kCpus; cpu += workers)
                    assert(shards[cpu].Mark(warm + i + 1, live, Marker::HidReport, i, cpu));
            }
        });
    }
    start = true;
    for (auto& view : views) {
        unsigned expected = 0;
        ChunkView span{};
        while (view.Next(span)) {
            for (unsigned i = 0; i < span.count; ++i) {
                assert(span.records[i].payload == expected++);
                assert(span.records[i].task == old);
            }
            TaskIdentity identity{};
            assert(directory.ReadRetained(old, identity) && identity.incarnation == 99);
            std::this_thread::yield();
        }
        assert(expected == warm);
    }
    for (auto& thread : producers) thread.join();
    for (unsigned cpu = 0; cpu < kCpus; ++cpu) {
        auto loss = shards[cpu].ReadLoss();
        assert(loss.overwrittenRecords && !loss.busyEvents && !loss.storageEvents);
        assert(shards[cpu].Release(views[cpu]));
        while (shards[cpu].TrimOne(warm + burst)) {}
        assert(shards[cpu].TryFreeze(views[cpu], 2, warm + burst) == FreezeResult::Ready);
        ChunkView span{};
        bool continued = false;
        while (views[cpu].Next(span)) {
            for (unsigned i = 0; i < span.count; ++i) {
                if (span.records[i].Kind() != RecordKind::Marker) continue;
                continued = true;
                assert(i + 1 < span.count);
                assert(span.records[i + 1].Kind() == RecordKind::MarkerValue);
                assert(span.records[i + 1].payload == cpu);
            }
        }
        assert(continued && shards[cpu].Release(views[cpu]));
    }
}

static void TestFreezeWhileProducerRuns()
{
    TaskDirectory directory;
    TaskSlot slots[1]{};
    Chunk chunks[10]{};
    Shard shard;
    Snapshot view;
    assert(directory.Init(slots, 1) && shard.Init(chunks, 10, 3, directory));
    const auto task = directory.Register(Task(123, "continuous writer"));
    std::atomic<uint64_t> progress{0};
    std::atomic<bool> stop{false};
    std::thread producer([&] {
        for (uint64_t i = 1; !stop.load(std::memory_order_acquire); ++i) {
            shard.Sample(i, task, i, true); // A transient freeze-gate loss is counted.
            progress.store(i, std::memory_order_release);
            if ((i & 63) == 0) std::this_thread::yield();
        }
    });

    uint64_t previous = 0;
    for (unsigned epoch = 1; epoch <= 64; ++epoch) {
        uint64_t cutoff = 0;
        while ((cutoff = progress.load(std::memory_order_acquire)) < previous + 64)
            std::this_thread::yield();
        FreezeResult result = FreezeResult::Busy;
        for (unsigned attempt = 0; attempt < 200'000 && result != FreezeResult::Ready; ++attempt) {
            result = shard.TryFreeze(view, epoch, cutoff);
            if (result == FreezeResult::NeedsReserve) shard.TrimOne(cutoff);
            if (result != FreezeResult::Ready) std::this_thread::yield();
        }
        assert(result == FreezeResult::Ready);
        ChunkView span{};
        uint64_t last = 0;
        while (view.Next(span)) {
            for (unsigned i = 0; i < span.count; ++i) {
                const auto& row = span.records[i];
                const auto stamp = span.baseUs + row.DeltaUs();
                assert(stamp > last && stamp <= cutoff && row.payload == stamp);
                assert(row.Kind() == RecordKind::UserSample && row.task == task);
                last = stamp;
            }
        }
        bool released = false;
        for (unsigned attempt = 0; attempt < 200'000 && !released; ++attempt) {
            released = shard.Release(view);
            if (!released) std::this_thread::yield();
        }
        assert(released);
        previous = cutoff;
    }
    stop.store(true, std::memory_order_release);
    producer.join();
    assert(!shard.ReadLoss().storageEvents && !shard.ReadLoss().clockEvents);
}

int main()
{
    TestIdentityAndRelease();
    TestGenerationExhaustion();
    TestTimestampAndMarkerBoundaries();
    TestReserveAndExitedTask();
    TestTwelveCpuRateModel();
    TestConcurrentSave();
    TestFreezeWhileProducerRuns();
}
