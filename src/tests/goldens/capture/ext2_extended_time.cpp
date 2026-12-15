// Capture program for src/kernel/src/ext2_extended_time.h.
// golden-source: src/kernel/src/ext2_extended_time.h
// golden-source: src/tests/rust_parity/ext2_extended_time/Ext2ExtendedTimeCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
#include <cstdint>
#include "Ext2ExtendedTimeCorpus.h"
#include "GoldenWriter.h"
#include "ext2_extended_time.h"

using namespace brook;
using namespace brook::ext2_extended_time_parity;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase(
        GoldenRandomCasesPerKind,
        [&](const DecodeInputs& inputs) {
            Ext2ExtendedTime time{};
            const bool succeeded = Ext2ExtendedTimeDecode(inputs.base, inputs.extra, time);
            writer.Add(DecodeOutcomeRecord(inputs, succeeded, time.seconds, time.nanoseconds));
        },
        [&](const EncodeInputs& inputs) {
            uint32_t base = BaseSentinel;
            uint32_t extra = ExtraSentinel;
            const bool succeeded = Ext2ExtendedTimeEncode({inputs.seconds, inputs.nanoseconds}, base, extra);
            writer.Add(EncodeOutcomeRecord(inputs, succeeded, base, extra));
        });
    writer.WriteTo(argv[2]);
    return 0;
}
