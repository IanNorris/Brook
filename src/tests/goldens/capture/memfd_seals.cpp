// golden-source: src/kernel/src/memfd_seals.h
// golden-source: src/tests/rust_parity/memfd_seals/MemFdSealsCorpus.h
#include "MemFdSealsCorpus.h"
using namespace brook::memfd_corpus;
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    ForEachGolden([&](const Case& c){writer.Add(Run<CppImpl>(c));});
    writer.WriteTo(argv[2]);
}
