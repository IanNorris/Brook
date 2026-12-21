#include "SeekPositionCorpus.h"
#include "Parity.h"
#include "rust_facade/SeekPosition.h"

using namespace brook::seek_corpus;
using brook::parity::Bytes;
namespace {
void Compare(brook::parity::ParityRun& run) {
    const auto compare=[&](Case c){ CHECK_PARITY(run,Inputs(c),Run(c,Cpp),Run(c,brook::rust_facade::SeekPosition)); };
    ForEachGolden(compare);
    ForEachLive(brook::parity::CaseCount(),compare);
}
Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    const Case c{reader.U64(),reader.I64()};
    return Run(c,brook::rust_facade::SeekPosition);
}
} // namespace
int main(int argc,char** argv) { return brook::parity::Main(argc,argv,{"seek_position",Compare,Replay}); }
