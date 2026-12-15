// Capture program for the parity harness self-test pair.
// golden-source: src/tests/rust_parity/selftest/ParitySelfTest.h
// golden-source: src/tests/rust_parity/selftest/ParitySelfTestCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
#include <cstdint>

#include "GoldenWriter.h"
#include "ParitySelfTest.h"
#include "ParitySelfTestCorpus.h"

using namespace brook::parity_selftest;

namespace {
// Frozen with the golden: changing it changes the golden.
constexpr uint64_t CapturedRandomCases = 4000;
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase(CapturedRandomCases, [&](const ScaleInputs& inputs) {
        uint64_t result = ResultSentinel;
        const bool succeeded = ScaleAndShift(inputs.value, inputs.multiplier, inputs.shift, result);
        writer.Add(EncodeOutcome(inputs, succeeded, result));
    });
    writer.WriteTo(argv[2]);
    return 0;
}
