#pragma once
#include <stdint.h>

namespace brook {

// One software proof attempt. All times are CPU observations, never a device
// timestamp. No hardware access, no ownership changes. A re-kick starts over.
struct NvArmObservation {
    static constexpr uint32_t Missing = ~uint32_t{0};
    uint64_t putUs = 0;
    uint32_t generation = 0, sequence = 0;
    uint32_t probeUs = 0, missUs = Missing, matchUs = Missing;
    uint32_t matchLoadv = 0, completionGapUs = Missing;
    // First failing check in execution order, separately for the final
    // unsuccessful immediate probe and the most recent failed Poll.
    uint8_t probeMiss = 0, pollMiss = 0;

    bool ValidTime(uint64_t now) const {
        return now >= putUs && now - putUs < Missing;
    }

    // armedAtUs follows all immediate probes and the raster read. Keep the
    // aggregate outcome, without instrumenting the tight MMIO probe loop.
    void Probed(uint64_t now, bool match, uint32_t loadv) {
        if (!ValidTime(now)) { generation = 0; return; }
        probeUs = uint32_t(now - putUs);
        if (match) { matchUs = probeUs; matchLoadv = loadv; }
        else missUs = probeUs;
    }

    // now is the existing timestamp at Poll entry, before the register
    // reads. Discard a lost match instead of splicing two proof intervals.
    void Polled(uint64_t now, bool match, uint32_t loadv, bool done, uint64_t gap) {
        if (!ValidTime(now) || gap >= Missing || (!match && matchUs != Missing)) {
            generation = 0;
            return;
        }
        if (!match) missUs = uint32_t(now - putUs);
        else if (matchUs == Missing) {
            matchUs = uint32_t(now - putUs);
            matchLoadv = loadv;
        }
        if (done) completionGapUs = uint32_t(gap);
    }

    // A queued successor can be kicked by the same Poll that promoted its
    // predecessor. In that case attach only the new pending attempt to k,a.
    bool Current(uint32_t g, bool pending, bool retired, uint32_t completed) const {
        if (!generation || generation != g) return false;
        if (pending) return sequence == completed + 1 && completionGapUs == Missing;
        return retired && sequence == completed && completionGapUs != Missing;
    }
};

} // namespace brook
