// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

constexpr uint64_t CursorTimingWindowNs = 5000000000ull;
constexpr uint64_t CursorTimingStallNs = 500000000;
constexpr unsigned CursorTimingControllers = 4;

struct CursorReportStamp {
    uint64_t ns = 0;
    uint32_t generation = 0;
    uint32_t cpu = 0;
};

struct CursorMotionBatch {
    CursorReportStamp first{}, last{};
    uint32_t motions = 0;
    uint64_t sourceCpus = 0;

    bool activelyStalled(uint64_t now, uint32_t generation) const {
        return motions && first.generation == generation && now >= last.ns &&
               now - first.ns > CursorTimingStallNs && now - last.ns <= CursorTimingStallNs;
    }

    void moved(CursorReportStamp stamp) {
        if (!stamp.generation) {
            *this = {};
            return;
        }
        if (first.generation != stamp.generation) {
            *this = {};
            first = stamp;
        }
        last = stamp;
        ++motions;
        sourceCpus |= uint64_t{1} << stamp.cpu;
    }
};

struct CursorTimingHistogram {
    static constexpr unsigned Bins = 25;
    uint32_t counts[Bins]{};
    uint32_t samples = 0;
    uint64_t maxNs = 0;

    void add(uint64_t ns) {
        // Upper bounds of 1, 2, 4, ... us, with a final overflow bin.
        const uint64_t us = ns / 1000 + (ns % 1000 != 0);
        const unsigned bin = us <= 1 ? 0u : 64u - __builtin_clzll(us - 1);
        ++counts[bin < Bins ? bin : Bins - 1];
        ++samples;
        if (ns > maxNs) maxNs = ns;
    }

    uint64_t p99UpperNs() const {
        if (!samples) return 0;
        const uint32_t wanted = samples - samples / 100;
        uint32_t seen = 0;
        for (unsigned i = 0; i < Bins - 1; ++i) {
            seen += counts[i];
            if (seen >= wanted) {
                const uint64_t upper = (uint64_t{1} << i) * 1000;
                return upper < maxNs ? upper : maxNs;
            }
        }
        return maxNs;
    }
};

struct CursorDrainCounts {
    uint32_t drains = 0, events = 0, storageEvents = 0, peak = 0;
};

struct CursorTimingWindow {
    uint64_t index = 0;
    uint32_t generation = 0;
    uint32_t reports = 0, deliveredMotions = 0, undisplayedMotions = 0;
    uint32_t stalledBatches = 0;
    uint64_t firstStallNs = 0, sourceCpus = 0;
    CursorTimingHistogram gap{}, oldest{}, newest{};
    CursorDrainCounts drain[CursorTimingControllers]{};
};

struct CursorTimingWindows {
    CursorTimingWindow banks[2]{};

    CursorTimingWindow& bank(uint32_t generation, uint64_t index) {
        auto& result = banks[index % 2];
        if (result.index != index || result.generation != generation) {
            result = {};
            result.index = index;
            result.generation = generation;
        }
        return result;
    }
};

extern "C" uint32_t CursorTimingMode();
extern "C" void CursorTimingHidReport(CursorReportStamp* previous, CursorReportStamp* stamp);
extern "C" void CursorTimingDrain(uint32_t generation, unsigned controller, unsigned events, unsigned storageEvents);
extern "C" void MouseMoveUsbRelative(int32_t dx, int32_t dy, const CursorReportStamp* stamp);

enum class CursorStallStage { PresentHandoff, ChromeCapture };
struct CursorStallStart {
    uint64_t ns = 0;
    uint32_t generation = 0;
};
CursorStallStart CursorTimingBeginStall();
bool CursorTimingTakeMarker(uint64_t& last, uint64_t now);
void CursorTimingEndStall(CursorStallStart start, CursorStallStage stage,
                          int head, uint64_t token, int64_t result);
bool CursorTimingSet(bool on);
void CursorTimingDelivered(const CursorMotionBatch& batch, bool visibleAndCopied);
namespace brook {
bool CursorTimingPending(uint64_t& sinceNs, uint64_t& ageNs, uint32_t& generation, uint64_t& sourceCpus);
}
bool CursorTimingRead(unsigned cpu, bool previous, CursorTimingWindow& out, uint64_t& drops);
