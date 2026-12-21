// golden-source: src/kernel/src/partition_bounds.h
// golden-source: src/tests/rust_parity/partition_bounds/PartitionBoundsCorpus.h
#include "PartitionBoundsCorpus.h"

int main(int argc,char** argv) {
    if (argc!=3) return 2;
    using namespace brook::partition_bounds_corpus;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    ForEachGolden([&](const Spec& s){writer.Add(Run<CppImpl>(s));});
    writer.WriteTo(argv[2]);
    return 0;
}
