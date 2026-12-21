// golden-source: src/kernel/src/posix_mqueue_order.h
// golden-source: src/tests/rust_parity/posix_mqueue_order/MqueueOrderCorpus.h
#include "MqueueOrderCorpus.h"
using namespace brook::mqueue_corpus;
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    brook::golden::GoldenWriter writer(argv[1],Seed);
    brook::MqueueOrder order;
    ForEachFixed([&](const Step& s){writer.Add(Run(order,s));});
    SplitMix64 rng(Seed);
    for(uint32_t i=0;i<GoldenSteps;++i)writer.Add(Run(order,NextStep(rng,order.count)));
    writer.WriteTo(argv[2]);
}
