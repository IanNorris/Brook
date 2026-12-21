#include "PartitionBoundsCorpus.h"
#include "Parity.h"
#include "rust_facade/MbrPartitions.h"

using namespace brook::partition_bounds_corpus;
using brook::parity::Bytes;

namespace {
struct RustImpl {
    static int Partitions(const uint8_t* sector,uint64_t disk,brook::MbrPartition* out) {
        return brook::rust_facade::MbrPartitions(sector,disk,out);
    }
    static bool Span(uint64_t start,uint64_t size,uint64_t offset,uint64_t requested,
                     uint64_t& physical,uint64_t& amount) {
        return brook::rust_facade::PartitionIoSpan(start,size,offset,requested,physical,amount);
    }
};
void Compare(brook::parity::ParityRun& run) {
    const auto compare=[&](const Spec& s){
        CHECK_PARITY(run,Inputs(s),Run<CppImpl>(s),Run<RustImpl>(s));
    };
    ForEachGolden(compare);
    ForEachLive(brook::parity::CaseCount(),compare);
}
Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    Spec s;
    s.hasSector=reader.Bool();
    s.hasOutput=reader.Bool();
    s.signature=reader.Bool();
    s.aliasSpan=reader.Bool();
    s.disk=reader.U64();
    for (auto& entry : s.entries) {
        entry.type=reader.U8();
        entry.boot=reader.U8();
        entry.first=reader.U32();
        entry.count=reader.U32();
    }
    s.start=reader.U64();
    s.size=reader.U64();
    s.offset=reader.U64();
    s.requested=reader.U64();
    return Run<RustImpl>(s);
}
} // namespace

int main(int argc,char** argv) {
    return brook::parity::Main(argc,argv,{"partition_bounds",Compare,Replay});
}
