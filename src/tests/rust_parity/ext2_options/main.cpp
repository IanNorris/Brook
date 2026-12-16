// Parity for Ext2ParseBounded: the C++ original (ext2_options.h) against the Rust port through
// its facade (src/kernel/src/rust_facade/Ext2Options.h), and the facade against the golden
// captured from C++. Every call gets a real heap buffer holding the text followed by a guard
// digit that is not part of the lent length, so a facade that passes a wrong length (or reads
// until a NUL) changes the result instead of going unnoticed.
#include <cstdint>
#include <cstring>
#include <memory>

#include "Ext2OptionsCorpus.h"
#include "Parity.h"
#include "ext2_options.h"
#include "rust_facade/Ext2Options.h"

using namespace brook::ext2_options_parity;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// A digit, so reading one byte too many turns "1" into "17": a different, still valid number.
constexpr char GuardByte = '7';

// The text in its own allocation of exactly length + 1 bytes, guard last; no NUL anywhere.
std::unique_ptr<char[]> LendBuffer(const ParseInputs& inputs) {
    std::unique_ptr<char[]> buffer(new char[inputs.text.size() + 1]);
    std::memcpy(buffer.get(), inputs.text.data(), inputs.text.size());
    buffer[inputs.text.size()] = GuardByte;
    return buffer;
}

Record FacadeOutcome(const ParseInputs& inputs) {
    const auto buffer = LendBuffer(inputs);
    const uint32_t result = brook::rust_facade::Ext2ParseBounded(
        buffer.get(), static_cast<uint32_t>(inputs.text.size()), inputs.low, inputs.high, inputs.fallback);
    return OutcomeRecord(inputs, result);
}

Record CppOutcome(const ParseInputs& inputs) {
    const auto buffer = LendBuffer(inputs);
    const uint32_t result = brook::Ext2ParseBounded(buffer.get(), static_cast<uint32_t>(inputs.text.size()),
                                                    inputs.low, inputs.high, inputs.fallback);
    return OutcomeRecord(inputs, result);
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase(brook::parity::CaseCount(), [&](const ParseInputs& inputs) {
        CHECK_PARITY(run, InputsRecord(inputs), CppOutcome(inputs), FacadeOutcome(inputs));
    });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    ParseInputs inputs{};
    const uint32_t length = reader.U32();
    for (uint32_t position = 0; position < length; position++) inputs.text.push_back(static_cast<char>(reader.U8()));
    inputs.low = reader.U32();
    inputs.high = reader.U32();
    inputs.fallback = reader.U32();
    return FacadeOutcome(inputs);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_options", Compare, Replay});
}
