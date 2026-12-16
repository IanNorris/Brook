// Capture program for src/kernel/src/ext2_options.h.
// golden-source: src/kernel/src/ext2_options.h
// golden-source: src/tests/rust_parity/ext2_options/Ext2OptionsCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
#include <cstdint>
#include <vector>

#include "Ext2OptionsCorpus.h"
#include "GoldenWriter.h"
#include "ext2_options.h"

using namespace brook::ext2_options_parity;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachCase(GoldenRandomCases, [&](const ParseInputs& inputs) {
        // A buffer of exactly the text's length: nothing after it is part of the input.
        const std::vector<char> buffer(inputs.text.begin(), inputs.text.end());
        const uint32_t result = brook::Ext2ParseBounded(buffer.data(), static_cast<uint32_t>(buffer.size()),
                                                        inputs.low, inputs.high, inputs.fallback);
        writer.Add(OutcomeRecord(inputs, result));
    });
    writer.WriteTo(argv[2]);
    return 0;
}
