#pragma once

#include <stdint.h>

namespace brook {

enum class ProfileEventType : uint8_t { Sample, ContextSwitch, TracePoint };

// Keep producer-only diagnostics off the shared cursor cache line.
struct alignas(64) ProfilerRingStats {
    uint64_t full[3]{};
    uint64_t clock[3]{};
    uint32_t highWater = 0;

    void DropFull(ProfileEventType kind) { ++full[static_cast<unsigned>(kind)]; }
    void DropClock(ProfileEventType kind) { ++clock[static_cast<unsigned>(kind)]; }

    void Published(uint32_t occupancy)
    {
        if (occupancy > highWater) highWater = occupancy;
    }

    uint64_t Dropped() const
    {
        return full[0] + full[1] + full[2] + clock[0] + clock[1] + clock[2];
    }
};

// Read index is acquired by the single producer. This occupancy is its
// observed queue depth after publication, including the slot just filled.
inline uint32_t ProfilerPublishedOccupancy(uint32_t nextWrite, uint32_t read, uint32_t capacity)
{
    return (nextWrite - read) & (capacity - 1);
}

struct ProfilerTiming {
    uint64_t count = 0;
    uint64_t totalNs = 0;
    uint64_t maxNs = 0;

    void Observe(uint64_t start, uint64_t end)
    {
        if (end < start) return;
        const uint64_t elapsed = end - start;
        ++count;
        totalNs += elapsed;
        if (elapsed > maxNs) maxNs = elapsed;
    }
};

}
