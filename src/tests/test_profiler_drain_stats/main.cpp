#include "profiler_drain_stats.h"
#include <cassert>

int main()
{
    using namespace brook;
    ProfilerRingStats stats{};
    const uint32_t capacity = 8;
    assert(ProfilerPublishedOccupancy(1, 0, capacity) == 1);
    assert(ProfilerPublishedOccupancy(0, 3, capacity) == 5);
    assert(ProfilerPublishedOccupancy(0, 1, capacity) == capacity - 1);
    assert(ProfilerPublishedOccupancy(3, 3, capacity) == 0);
    stats.Published(5);
    stats.Published(2);
    assert(stats.highWater == 5 && stats.Dropped() == 0);
    stats.DropFull(ProfileEventType::Sample);
    stats.DropFull(ProfileEventType::Sample);
    stats.DropFull(ProfileEventType::ContextSwitch);
    stats.DropFull(ProfileEventType::TracePoint);
    stats.DropClock(ProfileEventType::ContextSwitch);
    stats.DropClock(ProfileEventType::TracePoint);
    assert(stats.full[0] == 2 && stats.full[1] == 1 && stats.full[2] == 1);
    assert(stats.clock[0] == 0 && stats.clock[1] == 1 && stats.clock[2] == 1);
    assert(stats.highWater == 5 && stats.Dropped() == 6);
    stats.full[0] += uint64_t{1} << 32;
    assert(stats.Dropped() == (uint64_t{1} << 32) + 6);
    stats = {};
    assert(stats.highWater == 0 && stats.Dropped() == 0);

    ProfilerTiming timing{};
    timing.Observe(4'000, 5'000);
    timing.Observe(25'000, 35'000);
    timing.Observe(10'000, 10'000); // Tick-based clock can round short writes to zero.
    timing.Observe(2, 1); // Ignore a backwards clock sample.
    assert(timing.count == 3 && timing.totalNs == 11'000 && timing.maxNs == 10'000);
}
