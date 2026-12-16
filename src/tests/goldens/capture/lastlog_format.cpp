// Capture program for src/kernel/src/lastlog_format.h.
// golden-source: src/kernel/src/lastlog_format.h
// golden-source: src/kernel/src/panic_journal.h
// golden-source: src/tests/rust_parity/lastlog_format/LastLogFormatCorpus.h
// golden-source: src/tests/rust_parity/common/Sha256.h
// usage: capture <source-sha256-hex> <output.bin>
#include <cstdint>

#include "GoldenWriter.h"
#include "LastLogFormatCorpus.h"
#include "lastlog_format.h"

using namespace brook::lastlog_format_parity;

namespace {

bool Encode(uint8_t* file, uint64_t sequence, const char* bootId, const uint8_t* payload, uint32_t payloadBytes) {
    brook::LastLogEncode(file, sequence, bootId, payload, payloadBytes);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachEncodeCase(GoldenRandomCases, [&](const EncodeInputs& inputs) { writer.Add(RunEncode(inputs, Encode)); });
    ForEachDecodeCase(GoldenRandomCases, Encode, [&](const DecodeInputs& inputs) {
        writer.Add(RunDecode(inputs, brook::LastLogDecode));
    });
    ForEachSelectCase(GoldenRandomCases, [&](const SelectInputs& inputs) {
        writer.Add(RunSelect(inputs, brook::LastLogNewest, brook::LastLogNextSequence, brook::LastLogSlotFor));
    });
    writer.WriteTo(argv[2]);
    return 0;
}
