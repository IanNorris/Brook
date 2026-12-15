#pragma once
// Corpus and record encoding for the self-test pair, shared by the golden
// capture (src/tests/goldens/capture/parity_selftest.cpp) and the parity test
// (main.cpp), so a parity case and a golden record are the same bytes.
#include <cstdint>
#include <initializer_list>

#include "GoldenWriter.h"

namespace brook::parity_selftest {

constexpr uint64_t CorpusSeed = 0x7061726974790001ULL;  // "parity", version 1
// Draws shifts a little past MaximumShift so the failure path is covered.
constexpr uint64_t ShiftDrawBound = 70;
// Pre-set output; a failed call must leave it as it was.
constexpr uint64_t ResultSentinel = 0x5a5a5a5a5a5a5a5aULL;

struct ScaleInputs {
    uint32_t value;
    uint32_t multiplier;
    uint32_t shift;
};

inline golden::Record EncodeInputs(const ScaleInputs& inputs) {
    return golden::Record().U32(inputs.value).U32(inputs.multiplier).U32(inputs.shift);
}

// Record = inputs, then whether the call succeeded and the result slot after it.
inline golden::Record EncodeOutcome(const ScaleInputs& inputs, bool succeeded, uint64_t result) {
    return EncodeInputs(inputs).Bool(succeeded).U64(result);
}

// Edge values for every field, then `randomCases` random draws. Each RNG draw is
// its own statement (argument evaluation order is unspecified).
template <class Visit>
void ForEachCase(uint64_t randomCases, Visit visit) {
    for (uint32_t value : golden::EdgeU32) {
        for (uint32_t multiplier : {0u, 1u, 2u, 0xffffu, 0x80000000u, 0xffffffffu}) {
            for (uint32_t shift : {0u, 1u, 31u, 32u, 62u, 63u, 64u, 0xffffffffu}) {
                visit(ScaleInputs{value, multiplier, shift});
            }
        }
    }
    golden::SplitMix64 random(CorpusSeed);
    for (uint64_t index = 0; index < randomCases; index++) {
        const uint32_t value = random.NextU32();
        const uint32_t multiplier = random.NextU32();
        const uint32_t shift = static_cast<uint32_t>(random.NextBelow(ShiftDrawBound));
        visit(ScaleInputs{value, multiplier, shift});
    }
}

}  // namespace brook::parity_selftest
