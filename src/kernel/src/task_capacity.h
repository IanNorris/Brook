#pragma once
#include <stdint.h>

namespace brook {
// Task ID zero is reserved. Mapping owner zero remains valid for the kernel.
inline constexpr uint32_t TaskIdCapacity = 4097;
inline constexpr uint32_t MappingOwnerCapacity = TaskIdCapacity;

// All ID counts are system-wide and exclude per-CPU idle contexts (PID 0).
struct TaskIdStats {
    uint32_t capacity, occupied, peakOccupied, unpublished, live, peakLive, liveKernel, terminated;
    uint64_t exhausted, birthClosed, jobLimit, invalidJob;
    uint32_t pendingUser;
    bool userClosed;
};
struct TaskAllocationFailures {
    uint64_t processStruct, kernelStack, addressSpace;
};
}
