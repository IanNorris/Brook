// Parity for ext2 extended timestamps: the C++ ext2_extended_time.h against the Rust port
// (rust/kernel/src/file_systems/ext2/Ext2ExtendedTime.rs, through its exports), and the Rust
// port against the golden captured from C++.
#include <cstdint>

#include "Ext2ExtendedTimeCorpus.h"
#include "Parity.h"
#include "brook_rust.h"
#include "ext2_extended_time.h"

using namespace brook::ext2_extended_time_parity;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

Record RustDecode(const DecodeInputs& inputs) {
    const BrookRustExt2DecodedTimestamp decoded =
        brook_rust_file_systems_ext2_extended_time_decode(inputs.base, inputs.extra);
    return DecodeOutcomeRecord(inputs, decoded.succeeded, decoded.seconds, static_cast<uint32_t>(decoded.nanoseconds));
}

Record CppDecode(const DecodeInputs& inputs) {
    brook::Ext2ExtendedTime time{};
    const bool succeeded = brook::Ext2ExtendedTimeDecode(inputs.base, inputs.extra, time);
    return DecodeOutcomeRecord(inputs, succeeded, time.seconds, time.nanoseconds);
}

Record RustEncode(const EncodeInputs& inputs) {
    const BrookRustExt2EncodedTimestamp encoded =
        brook_rust_file_systems_ext2_extended_time_encode(inputs.seconds, inputs.nanoseconds);
    // As the C++ API does, a failure leaves the caller's fields alone.
    return encoded.succeeded ? EncodeOutcomeRecord(inputs, true, encoded.base, encoded.extra)
                             : EncodeOutcomeRecord(inputs, false, BaseSentinel, ExtraSentinel);
}

Record CppEncode(const EncodeInputs& inputs) {
    uint32_t base = BaseSentinel;
    uint32_t extra = ExtraSentinel;
    const bool succeeded = brook::Ext2ExtendedTimeEncode({inputs.seconds, inputs.nanoseconds}, base, extra);
    return EncodeOutcomeRecord(inputs, succeeded, base, extra);
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase(
        brook::parity::CaseCount(),
        [&](const DecodeInputs& inputs) {
            CHECK_PARITY(run, DecodeInputsRecord(inputs), CppDecode(inputs), RustDecode(inputs));
        },
        [&](const EncodeInputs& inputs) {
            CHECK_PARITY(run, EncodeInputsRecord(inputs), CppEncode(inputs), RustEncode(inputs));
        });
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    if (reader.U8() == KindDecode) {
        DecodeInputs inputs{};
        inputs.base = reader.U32();
        inputs.extra = reader.U32();
        return RustDecode(inputs);
    }
    EncodeInputs inputs{};
    inputs.seconds = reader.I64();
    inputs.nanoseconds = reader.U32();
    return RustEncode(inputs);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_extended_time", Compare, Replay});
}
