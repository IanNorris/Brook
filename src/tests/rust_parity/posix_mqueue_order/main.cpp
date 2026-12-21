#include "MqueueOrderCorpus.h"
#include "Parity.h"
#include "rust_facade/PosixMqueueOrder.h"

using namespace brook::mqueue_corpus;
using brook::parity::Bytes;

namespace {
struct Tables {
    brook::MqueueOrder cpp;
    brook::rust_facade::MqueueOrder rust;
    void Compare(brook::parity::ParityRun& run, const Step& step) {
        CHECK_PARITY(run, Inputs(step), Run(cpp, step), Run(rust, step));
    }
};
void Compare(brook::parity::ParityRun& run) {
    Tables golden;
    ForEachFixed([&](const Step& step) { golden.Compare(run,step); });
    SplitMix64 captured(Seed);
    for (uint32_t i=0;i<GoldenSteps;++i) golden.Compare(run,NextStep(captured,golden.cpp.count));
    Tables live;
    SplitMix64 random(LiveSeed);
    const uint64_t count=brook::parity::CaseCount();
    for (uint64_t i=0;i<count;++i) live.Compare(run,NextStep(random,live.cpp.count));
}
Record Replay(const Bytes& golden) {
    static brook::rust_facade::MqueueOrder order;
    brook::parity::RecordReader reader(golden);
    const uint8_t action=reader.U8();
    if (action>uint8_t(Action::Pop)) brook::parity::Fail("unknown mqueue operation");
    const Step step{Action(action), reader.U32(), reader.U32()};
    return Run(order,step);
}
} // namespace
int main(int argc,char** argv) {
    return brook::parity::Main(argc,argv,{"posix_mqueue_order",Compare,Replay});
}
