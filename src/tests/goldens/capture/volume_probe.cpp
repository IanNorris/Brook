// Capture VolumeProbe before the C++ split in task #143.
// golden-source: src/kernel/src/volume_probe.h
// golden-source: src/tests/rust_parity/volume_probe/VolumeProbeCorpus.h
// golden-source: src/tests/rust_parity/volume_probe/VolumeProbeFixtureHeads.h
#include "VolumeProbeCorpus.h"

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    using namespace brook::volume_probe_corpus;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    const auto capture = [&](const Case& input) { writer.Add(OutcomeRecord(input, Probe(input))); };
    ForEachFixedCase(capture);
    ForEachRandomCase(GoldenRandomCases, CorpusSeed, capture);
    writer.WriteTo(argv[2]);
    return 0;
}
