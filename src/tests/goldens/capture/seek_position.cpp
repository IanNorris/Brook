// golden-source: src/kernel/src/seek_position.h
// golden-source: src/tests/rust_parity/seek_position/SeekPositionCorpus.h
#include "SeekPositionCorpus.h"
using namespace brook::seek_corpus;
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    ForEachGolden([&](Case c){writer.Add(Run(c,Cpp));});
    writer.WriteTo(argv[2]);
}
