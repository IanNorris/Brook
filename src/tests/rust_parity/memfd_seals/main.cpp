#include "MemFdSealsCorpus.h"
#include "Parity.h"
#include "rust_facade/MemFdSeals.h"

using namespace brook::memfd_corpus;
using brook::parity::Bytes;

namespace {
struct RustImpl {
    static int Add(brook::MemFdSealState& state, uint64_t additions, bool writable) { return brook::rust_facade::MemFdAddSeals(state,additions,writable); }
    static int Write(const brook::MemFdSealState& state, uint64_t size, uint64_t end) { return brook::rust_facade::MemFdSealedWrite(state,size,end); }
    static int Resize(const brook::MemFdSealState& state, uint64_t oldSize, uint64_t newSize) { return brook::rust_facade::MemFdSealedResize(state,oldSize,newSize); }
    static int Mapping(brook::MemFdSealState& state, bool shared, uint32_t protection, uint32_t* maximum) { return brook::rust_facade::MemFdAdmitMapping(state,shared,protection,maximum); }
};
void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Case& c) { CHECK_PARITY(run,Inputs(c),Run<CppImpl>(c),Run<RustImpl>(c)); };
    ForEachGolden(compare);
    ForEachLive(brook::parity::CaseCount(),compare);
}
Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    Case c;
    const uint8_t kind=reader.U8();
    if (kind>uint8_t(Kind::Mapping)) brook::parity::Fail("unknown memfd policy operation");
    c.kind=Kind(kind);
    c.state.bits=reader.U32(); c.state.mappings=reader.U64();
    c.first=reader.U64(); c.second=reader.U64(); c.flag=reader.Bool();
    c.protection=reader.U32(); c.maximum=reader.U32();
    return Run<RustImpl>(c);
}
} // namespace
int main(int argc,char** argv) { return brook::parity::Main(argc,argv,{"memfd_seals",Compare,Replay}); }
