// Compare complete multigroup traces and replay the independent C++ golden.
#include "Ext2TrimMultigroupCorpus.h"
#include "../ext2_trim_plan/Ext2TrimRustImpl.h"
#include "Parity.h"

using namespace brook::ext2_trim_multigroup;
using brook::parity::Bytes;

namespace {
MultiSpec Decode(brook::parity::RecordReader& reader) {
    MultiSpec c;
    const uint8_t kind = reader.U8();
    if (kind > uint8_t(Kind::Validate)) brook::parity::Fail("unknown multigroup case kind");
    c.kind = Kind(kind);
    c.groups = reader.U32(); c.tail = reader.U32(); c.seed = reader.U64(); c.minimum = reader.U32();
    c.failRead = reader.U32(); c.failEmitGroup = reader.U32();
    c.mutation.region = reader.U8(); c.mutation.group = reader.U32(); c.mutation.index = reader.U32(); c.mutation.flip = reader.U8();
    c.validateGroup = reader.U32(); c.bitmapBytes = reader.U32(); c.sectorDelta = reader.I64(); c.mutateCached = reader.Bool();
    return c;
}

void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const MultiSpec& spec) {
        if (spec.kind == Kind::Scan) {
            const auto cpp = RunScan<CppImpl>(spec);
            const auto rust = RunScan<RustImpl>(spec);
            if (!cpp.safe || !rust.safe) brook::parity::Fail("multigroup scan emitted an allocated or unaligned range");
            CHECK_PARITY(run, Inputs(spec), cpp.record, rust.record);
        } else {
            CHECK_PARITY(run, Inputs(spec), RunValidate<CppImpl>(spec), RunValidate<RustImpl>(spec));
        }
    };
    ForEachGolden([&](const MultiSpec& spec, brook::cpp_reference::Ext2TrimScanResult) { compare(spec); });
    ForEachLive(brook::parity::CaseCount(), compare);
}

Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    const auto spec = Decode(reader);
    if (spec.kind != Kind::Scan) return RunValidate<RustImpl>(spec);
    const auto outcome = RunScan<RustImpl>(spec);
    if (!outcome.safe) brook::parity::Fail("multigroup replay emitted an allocated or unaligned range");
    return outcome.record;
}
} // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_trim_plan_multigroup", Compare, Replay});
}
