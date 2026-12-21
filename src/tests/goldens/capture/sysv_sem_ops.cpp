// golden-source: src/kernel/src/sysv_sem_ops.h
// golden-source: src/tests/rust_parity/sysv_sem_ops/SysvSemCorpus.h
#include "SysvSemCorpus.h"
using namespace brook::sem_corpus;
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    ForEachGolden([&](const Spec& s){writer.Add(Run<CppImpl>(s));});
    writer.WriteTo(argv[2]);
}
