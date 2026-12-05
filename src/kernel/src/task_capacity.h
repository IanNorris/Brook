#pragma once
#include <stdint.h>

namespace brook {
// One shared ceiling for task IDs used by the scheduler and memory owner
// lists. Raising this also requires changing the PTE owner representation;
// virtual_memory.h deliberately asserts that the two remain compatible.
inline constexpr uint32_t TaskIdCapacity=1024;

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
