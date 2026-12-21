// Parity for the TRIM planning code (ssd_trim_plan.h, ext2_trim_plan.h, task #48): the C++ originals
// against the Rust port through its facades (src/kernel/src/rust_facade/SsdTrimPlan.h and
// Ext2TrimPlan.h), each over the shared corpus, and the facade against the golden captured from C++.
// Compare retains the captured sequence and adds the requested number of independently seeded cases.
#include <cstdint>
#include <vector>

#include "Ext2TrimPlanCorpus.h"
#include "Parity.h"
#include "Ext2TrimLiveCorpus.h"
#include "Ext2TrimRustImpl.h"

using namespace brook::ext2_trim_parity;
using brook::parity::Bytes;

namespace {


void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Spec& spec) {
        CHECK_PARITY(run, InputsOf(spec), RecordFor<CppImpl>(spec), RecordFor<RustImpl>(spec));
    };
    ForEachSpec(compare);
    ForEachLiveSpec(brook::parity::CaseCount(), compare);
}

// Decodes one golden record's inputs in the order WriteInputs wrote them.
Spec DecodeSpec(brook::parity::RecordReader& reader) {
    Spec s;
    s.kind = reader.U8();
    switch (s.kind) {
    case KindScan:
        s.scan.blocks = reader.U32();
        s.scan.minBlocks = reader.U32();
        s.scan.sectorDelta = reader.I64();
        s.scan.failReadAt = reader.U32();
        s.scan.failEmitAt = reader.U32();
        s.scan.mutation.region = reader.U8();
        s.scan.mutation.group = reader.U32();
        s.scan.mutation.index = reader.U32();
        s.scan.mutation.flip = reader.U8();
        break;
    case KindValidate:
    case KindPayloads:
        s.seed = reader.U64();
        break;
    case KindPayloadsWide: {
        s.wide.partition.lba = reader.U64();
        s.wide.partition.sectors = reader.U64();
        const uint32_t count = reader.U32();
        const uint32_t reservedCount = reader.U32();
        s.wide.scratchBytes = reader.U32();
        s.wide.identifyLimit = static_cast<uint16_t>(reader.U32());
        s.wide.failSubmitAt = reader.U32();
        for (uint32_t i = 0; i < count; i++) {
            const uint64_t lba = reader.U64();
            s.wide.ranges.push_back({lba, reader.U64()});
        }
        for (uint32_t i = 0; i < reservedCount; i++) {
            const uint64_t lba = reader.U64();
            s.wide.reserved.push_back({lba, reader.U64()});
        }
        break;
    }
    case KindParse: {
        s.parse.absent = reader.Bool();
        const uint32_t size = reader.U32();
        for (uint32_t i = 0; i < size; i++) s.parse.text.push_back(static_cast<char>(reader.U8()));
        break;
    }
    case KindPayloadLimit:
        s.limit.absent = reader.Bool();
        s.limit.size = reader.U32();
        s.limit.support = static_cast<uint16_t>(reader.U32());
        s.limit.limit = static_cast<uint16_t>(reader.U32());
        s.limit.noise = reader.Bool();
        if (s.limit.noise)
            for (uint32_t i = 0; i < s.limit.size; i++) s.limit.identify.push_back(reader.U8());
        break;
    case KindPlanTrim:
        s.plan.payloadBlocks = static_cast<uint16_t>(reader.U32());
        s.plan.identifyLimit = static_cast<uint16_t>(reader.U32());
        s.plan.dma = reader.U64();
        s.plan.dma64 = reader.Bool();
        break;
    default:
        brook::parity::Fail("golden record has an unknown kind");
    }
    return s;
}

brook::parity::Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Spec spec = DecodeSpec(reader);
    return RecordFor<RustImpl>(spec);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ext2_trim_plan", Compare, Replay});
}
