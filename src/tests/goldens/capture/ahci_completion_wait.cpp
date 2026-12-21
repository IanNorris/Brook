// golden-source: src/kernel/src/ahci_completion.h
#include "../../rust_parity/ahci_completion_wait/AhciCompletionWaitCorpus.h"
using namespace brook::ahci_wait_corpus;
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], CorpusSeed);
    Edges([&](const Case& c) { writer.Add(RunCpp(c)); });
    brook::golden::SplitMix64 random(CorpusSeed);
    for (uint32_t i = 0; i < RandomCases; ++i) writer.Add(RunCpp(RandomCase(random)));
    writer.WriteTo(argv[2]);
}
