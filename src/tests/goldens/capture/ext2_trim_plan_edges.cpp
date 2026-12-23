// golden-source: src/tests/rust_parity/reference/ssd_trim_plan.h
// golden-source: src/kernel/src/ahci_read_plan.h
// golden-source: src/tests/rust_parity/ext2_trim_plan_edges/TrimEdgesCorpus.h
// golden-source: src/tests/rust_parity/common/Sha256.h
#include "TrimEdgesCorpus.h"
int main(int argc,char** argv) {
    if (argc!=3) return 2;
    using namespace brook::trim_edges;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    ForEachFixed([&](const Spec& s){writer.Add(Encode(s,Run<CppImpl>(s)));});
    writer.WriteTo(argv[2]);
    return 0;
}
