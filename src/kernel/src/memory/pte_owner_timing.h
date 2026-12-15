#pragma once
#include <stdint.h>
#include "pte_owner_sidecars.h"

namespace brook {
// One aggregate, user-half-only window. Acquire intervals include preemption
// before cli. Lookup is nested in hold. None of the intervals exclude clock cost.
enum class PteTimingCommand { Status, Arm, Stop, Clear };
enum class PteTimingPhase { Idle, Running, Stopped, Expired, Limit, ClockError };
constexpr uint64_t PteTimingDurationNs=2000000000;
constexpr uint64_t PteTimingReads=32768, PteTimingRanges=4096, PteTimingRangeLookups=8192;
struct PteTimingRow {
    uint64_t locks,acquireNs,maxAcquireNs,holdNs,maxHoldNs;
    uint64_t lookups,lookupNs,maxLookupNs,probes,maxProbes,ge16,ge64,ge256;
};
struct PteTimingSnapshot {
    uint64_t generation,startNs,finishedNs,readsClosedNs,rangesClosedNs;
    PteTimingPhase phase;
    bool droppedInterval,partialRange;
    PteTimingRow plain,escaped,range;
};
// Stop and Clear require a matching generation. Clear only consumes a frozen
// window. Neither Status nor Arm overwrites outstanding observations.
bool VmmPteTiming(PteTimingCommand command,uint64_t expected,PteTimingSnapshot& out);

// Selection applies only to the user directory. A timing window reserves
// its selection from Arm through Clear, including every frozen phase.
enum class PteHashCommand { Status, Legacy, Mixed, Occupancy };
struct PteHashSnapshot {
    uint64_t generation,timingGeneration;
    PteTimingPhase timingPhase;
    bool mixed;
    PteOwnerSidecars::Occupancy occupancy;
};
bool VmmPteHash(PteHashCommand command,PteHashSnapshot& out);
}
