// Parity harness self-test: the C++ ScaleAndShift against its Rust twin, and
// the Rust twin against the golden captured from C++. Built twice: as
// parity_selftest (the correct twin) and, with BROOK_PARITY_SELFTEST_WRONG_TWIN,
// as parity_selftest_wrong_twin, which the failure controls run.
#include <cstdint>

#include "Parity.h"
#include "ParitySelfTest.h"
#include "ParitySelfTestCorpus.h"

using namespace brook::parity_selftest;
using brook::parity::Bytes;
using brook::parity::Record;

// Mirrors ScaleOutcome in rust/src/lib.rs (repr(C)).
struct ScaleOutcome {
    uint64_t result;
    uint8_t succeeded;
};
static_assert(sizeof(ScaleOutcome) == 16, "ScaleOutcome layout must match the Rust repr(C) struct");

extern "C" ScaleOutcome brook_rust_parity_selftest_scale_and_shift(uint32_t value, uint32_t multiplier,
                                                                   uint32_t shift, uint64_t previous);
extern "C" ScaleOutcome brook_rust_parity_selftest_scale_and_shift_wrong(uint32_t value, uint32_t multiplier,
                                                                         uint32_t shift, uint64_t previous);

namespace {

Record RustOutcome(const ScaleInputs& inputs) {
#ifdef BROOK_PARITY_SELFTEST_WRONG_TWIN
    const ScaleOutcome outcome = brook_rust_parity_selftest_scale_and_shift_wrong(
        inputs.value, inputs.multiplier, inputs.shift, ResultSentinel);
#else
    const ScaleOutcome outcome = brook_rust_parity_selftest_scale_and_shift(
        inputs.value, inputs.multiplier, inputs.shift, ResultSentinel);
#endif
    return EncodeOutcome(inputs, outcome.succeeded != 0, outcome.result);
}

Record CppOutcome(const ScaleInputs& inputs) {
    uint64_t result = ResultSentinel;
    const bool succeeded = ScaleAndShift(inputs.value, inputs.multiplier, inputs.shift, result);
    return EncodeOutcome(inputs, succeeded, result);
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase(brook::parity::CaseCount(), [&](const ScaleInputs& inputs) {
        CHECK_PARITY(run, EncodeInputs(inputs), CppOutcome(inputs), RustOutcome(inputs));
    });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    ScaleInputs inputs{};
    inputs.value = reader.U32();
    inputs.multiplier = reader.U32();
    inputs.shift = reader.U32();
    return RustOutcome(inputs);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"parity_selftest", Compare, Replay});
}
