// golden-source: src/kernel/src/arp_neighbor.h
// golden-source: src/tests/rust_parity/arp_neighbor/ArpNeighborCorpus.h
// golden-source: src/tests/rust_parity/arp_neighbor/OriginalSnapshot.h
// golden-source: src/tests/rust_parity/common/Sha256.h
#include "OriginalSnapshot.h"

using namespace brook;
using namespace brook::golden;
using namespace brook::arp_neighbor_corpus;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    ArpNeighborTable<SmallCapacity, SmallSlots, SmallLimit, SmallFrame> small({0, 0, 0});
    ArpNeighborTable<LargeCapacity, LargeSlots, LargeLimit, LargeFrame> large({37, 2, 1300});
    SplitMix64 random(CorpusSeed);
    uint64_t now[2]{};
    for (uint32_t i = 0; i < GoldenSteps; ++i) {
        const auto shape = uint8_t(i % 2);
        const Step step = RandomStep(random, shape, now[shape], i / 2);
        if (shape) out.Add(RunStep(large, step, OriginalSnapshot<decltype(large)>));
        else out.Add(RunStep(small, step, OriginalSnapshot<decltype(small)>));
    }
    out.WriteTo(argv[2]);
}
