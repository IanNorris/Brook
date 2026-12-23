// Capture program for the BRKVOL ext2 formatter (task #45): the plan and the sans-IO format's write
// transcript, from the C++ original (the test-only reference copy). The corpus is shared with the parity test.
// golden-source: src/tests/rust_parity/reference/brkvol_ext2_format.h
// golden-source: src/kernel/src/large_ext2_geometry.h
// golden-source: src/tests/rust_parity/brkvol_ext2_format/BrkvolExt2FormatCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
#include "GoldenWriter.h"
#include "BrkvolExt2FormatCorpus.h"

using namespace brook::brkvol_ext2_format_parity;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachSpec([&](const Spec& spec) { writer.Add(RecordFor<CppImpl>(spec)); });
    writer.WriteTo(argv[2]);
    return 0;
}
