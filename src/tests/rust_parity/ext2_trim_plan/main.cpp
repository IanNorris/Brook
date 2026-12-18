// Parity for the TRIM planning code (ssd_trim_plan.h, ext2_trim_plan.h, task #48): the C++ originals
// against the Rust port through its facades (src/kernel/src/rust_facade/SsdTrimPlan.h and
// Ext2TrimPlan.h), each over the shared corpus, and the facade against the golden captured from C++.
// The corpus is the whole case list, so the random-case count does not change what is compared.
#include <cstdint>
#include <vector>

#include "Ext2TrimPlanCorpus.h"
#include "Parity.h"
#include "rust_facade/Ext2TrimPlan.h"

using namespace brook::ext2_trim_parity;
using brook::parity::Bytes;

namespace {

// The Rust port's answers, through the facades with the original signatures.
struct RustImpl {
    static bool Parse(const char* s, uint32_t n, brook::SsdTrimRequest& out) {
        return brook::rust_facade::SsdTrimParseRequest(s, n, out);
    }
    static uint16_t PayloadLimit(const uint8_t* p, uint32_t n) { return brook::rust_facade::AtaTrimPayloadLimit(p, n); }
    static bool PlanTrim(brook::AhciReadPlan& out, uint16_t b, uint16_t l, uint64_t dma, bool dma64) {
        return brook::rust_facade::AhciPlanTrim(out, b, l, dma, dma64);
    }
    template<class Submit> static bool Visit(const brook::TrimRange* r, uint32_t c, brook::TrimRange p,
                                             const brook::TrimRange* res, uint32_t rc, uint8_t* scratch,
                                             uint32_t sb, uint16_t lim, Submit submit) {
        return brook::rust_facade::TrimVisitPayloads(r, c, p, res, rc, scratch, sb, lim, submit);
    }
    static bool Validate(const brook::LargeExt2Geometry& g, brook::TrimRange p, uint32_t group, uint32_t ipg,
                         const uint8_t* desc, const uint8_t* disk, const uint8_t* cached, uint32_t bytes,
                         brook::Ext2TrimGroup& out) {
        return brook::rust_facade::Ext2TrimValidateGroup(g, p, group, ipg, desc, disk, cached, bytes, out);
    }
    template<class Read, class Emit> static brook::Ext2TrimScanResult Scan(brook::TrimRange p, const uint8_t* uuid,
                                                                          uint32_t minBlocks, brook::Ext2TrimScan& scratch,
                                                                          Read read, Emit emit) {
        return brook::rust_facade::Ext2TrimScanClean(p, uuid, minBlocks, scratch, read, emit);
    }
};

void Compare(brook::parity::ParityRun& run) {
    ForEachSpec([&](const Spec& spec) {
        CHECK_PARITY(run, InputsOf(spec), RecordFor<CppImpl>(spec), RecordFor<RustImpl>(spec));
    });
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
