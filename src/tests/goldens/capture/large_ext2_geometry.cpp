// Capture program for src/kernel/src/large_ext2_geometry.h.
// golden-source: src/kernel/src/large_ext2_geometry.h
// golden-source: src/tests/rust_parity/large_ext2_geometry/LargeExt2GeometryCorpus.h
// usage: capture <source-sha256-hex> <output.bin>
#include "GoldenWriter.h"
#include "LargeExt2GeometryCorpus.h"

using namespace brook::large_ext2_geometry_parity;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    ForEachEdgeCase([&](const Case& input) { writer.Add(CaseRecord(input, CppOutcome(input))); });
    brook::golden::SplitMix64 random(CorpusSeed);
    ForEachRandomCase(random, GoldenRandomCasesPerHelper,
                      [&](const Case& input) { writer.Add(CaseRecord(input, CppOutcome(input))); });
    writer.WriteTo(argv[2]);
    return 0;
}
