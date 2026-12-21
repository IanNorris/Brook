#include "VolumeProbeCorpus.h"
#include "Parity.h"
#include "rust_facade/VolumeProbe.h"

using namespace brook::volume_probe_corpus;
using brook::parity::Bytes;

namespace {
constexpr uint64_t LiveSeed=0x564f4c50524f4246ULL;
brook::VolumeIdentity RustProbe(const Case& input) {
    const Head head=Apply(input);
    const std::vector<uint8_t> bytes(head.begin(),head.begin()+input.bytes);
    return brook::rust_facade::VolumeProbe(input.nullHead?nullptr:bytes.data(),input.bytes);
}
void Compare(brook::parity::ParityRun& run) {
    const auto compare=[&](const Case& input) {
        CHECK_PARITY(run,Inputs(input),OutcomeRecord(input,Probe(input)),OutcomeRecord(input,RustProbe(input)));
    };
    ForEachFixedCase(compare);
    ForEachRandomCase(GoldenRandomCases,CorpusSeed,compare);
    ForEachRandomCase(brook::parity::CaseCount(),LiveSeed,compare);
}
brook::golden::Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    Case input{reader.U32(),reader.U32(),reader.Bool(),{}};
    const uint32_t count=reader.U32();
    if (input.seed>=SeedCount || input.bytes>HeadBytes || count>HeadBytes)
        brook::parity::Fail("invalid frozen volume probe case");
    for (uint32_t i=0;i<count;++i) {
        const uint32_t offset=reader.U32();
        const uint8_t value=reader.U8();
        if (offset>=HeadBytes) brook::parity::Fail("volume probe edit outside head");
        input.edits.push_back({offset,value});
    }
    return OutcomeRecord(input,RustProbe(input));
}
}
int main(int argc,char** argv) {
    return brook::parity::Main(argc,argv,{"volume_probe",Compare,Replay});
}
