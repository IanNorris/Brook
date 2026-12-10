#pragma once
#include <stdint.h>

namespace brook {
// The owner namespace reserves zero for the kernel and can tag all 4096
// planned user/task IDs exactly. The scheduler already reserves task ID zero.
inline constexpr uint32_t MappingOwnerCapacity=4097;
inline constexpr uint32_t TaskIdCapacity=1024;
static_assert(TaskIdCapacity<=MappingOwnerCapacity);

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
