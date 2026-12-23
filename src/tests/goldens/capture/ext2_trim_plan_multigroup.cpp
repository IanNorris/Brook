// golden-source: src/tests/rust_parity/reference/ext2_trim_plan.h
// golden-source: src/kernel/src/ahci_read_plan.h
// golden-source: src/kernel/src/large_ext2_geometry.h
// golden-source: src/tests/rust_parity/reference/ssd_trim_plan.h
// golden-source: src/tests/rust_parity/ext2_trim_plan/Ext2TrimPlanCorpus.h
// golden-source: src/tests/rust_parity/ext2_trim_plan_multigroup/Ext2TrimMultigroupCorpus.h
#include <cstdio>
#include "Ext2TrimMultigroupCorpus.h"

using namespace brook::ext2_trim_multigroup;

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    brook::golden::GoldenWriter writer(argv[1], MultiSeed);
    bool adjacent = false;
    bool matched = true;
    ForEachGolden([&](const MultiSpec& spec, brook::cpp_reference::Ext2TrimScanResult expected) {
        const Outcome out = RunScan<CppImpl>(spec);
        if (out.result != expected || !out.safe) {
            std::fprintf(stderr, "unexpected multigroup fixture outcome: groups=%u tail=%u minimum=%u read=%u emit=%u mutation=%u result=%u expected=%u safe=%d\n",
                spec.groups, spec.tail, spec.minimum, spec.failRead, spec.failEmitGroup, spec.mutation.region,
                unsigned(out.result), unsigned(expected), out.safe);
            matched = false;
        }
        adjacent |= out.adjacent;
        writer.Add(out.record);
    });
    if (!matched || !adjacent) return 1;
    writer.WriteTo(argv[2]);
    return 0;
}
