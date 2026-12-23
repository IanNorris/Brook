// Declared difference (accepted in the #154 review): an absent reserved-list pointer with
// nonzero count and no ranges is refused by the Rust boundary. C++ completes without submitting.
// All other inputs, including all submitted bytes' SHA-256 digests, compare exactly.
#include "TrimEdgesCorpus.h"
#include "Parity.h"
#include <cstddef>
#include "rust_facade/SsdTrimPlan.h"

using namespace brook::trim_edges;
using brook::parity::Bytes;

namespace {
brook::TrimRange ToKernel(brook::cpp_reference::TrimRange range) { return {range.lba, range.sectors}; }

// The facade takes the kernel's types; the corpus is the reference copy (task #60), layout-identical.
static_assert(sizeof(brook::cpp_reference::TrimRange) == sizeof(brook::TrimRange), "TrimRange size");
static_assert(offsetof(brook::cpp_reference::TrimRange, lba) == offsetof(brook::TrimRange, lba), "lba offset");
static_assert(offsetof(brook::cpp_reference::TrimRange, sectors) == offsetof(brook::TrimRange, sectors),
              "sectors offset");

struct RustImpl {
    static bool Inside(brook::cpp_reference::TrimRange range, brook::cpp_reference::TrimRange bounds) {
        return brook::rust_facade::TrimRangeInside(ToKernel(range), ToKernel(bounds));
    }
    template<class Submit> static bool Payload(const Spec& s,uint8_t* scratch,Submit submit) {
        const brook::TrimRange range = ToKernel(s.range), bounds = ToKernel(s.bounds), reserved = ToKernel(s.reserved);
        return brook::rust_facade::TrimVisitPayloads(s.hasRange?&range:nullptr,s.hasRange?1:0,bounds,
            s.nullReserved?nullptr:&reserved,s.reservedCount,scratch,s.scratchBytes,s.identifyLimit,submit);
    }
};
Outcome WithDeclaredDeviations(const Spec& s,Outcome original) {
    if (s.kind==Kind::Payload && !s.hasRange && s.nullReserved && s.reservedCount!=0) {
        if (!original.accepted || !original.submitted.empty())
            brook::parity::Fail("null-reserved empty-plan deviation no longer matches original");
        original.accepted=false;
    }
    return original;
}
Spec DecodeSpec(brook::parity::RecordReader& reader) {
    Spec s;
    const uint8_t kind=reader.U8();
    if (kind>uint8_t(Kind::Payload)) brook::parity::Fail("unknown TRIM edge case");
    s.kind=Kind(kind);
    s.range={reader.U64(),reader.U64()};
    s.bounds={reader.U64(),reader.U64()};
    s.reserved={reader.U64(),reader.U64()};
    s.hasRange=reader.Bool(); s.nullReserved=reader.Bool();
    s.reservedCount=reader.U32(); s.scratchBytes=reader.U32();
    s.identifyLimit=uint16_t(reader.U32());
    if (s.reservedCount>1 || s.scratchBytes>WideScratch) brook::parity::Fail("TRIM edge corpus bounds");
    return s;
}
void Compare(brook::parity::ParityRun& run) {
    const auto compare=[&](const Spec& s) {
        CHECK_PARITY(run,Inputs(s),Encode(s,WithDeclaredDeviations(s,Run<CppImpl>(s))),Encode(s,Run<RustImpl>(s)));
    };
    ForEachFixed(compare);
    ForEachLive(brook::parity::CaseCount(),compare);
}
Record Replay(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    const Spec s=DecodeSpec(reader);
    return Encode(s,Run<RustImpl>(s));
}
Record GoldenWithDeclaredDeviations(const Bytes& golden) {
    brook::parity::RecordReader reader(golden);
    const Spec s=DecodeSpec(reader);
    Outcome original;
    original.accepted=reader.Bool();
    const uint32_t count=reader.U32();
    if (count>2) brook::parity::Fail("TRIM edge payload count");
    for (uint32_t i=0;i<count;++i) {
        Submission sub{uint16_t(reader.U32()),{}};
        for (unsigned j=0;j<64;++j) sub.digest.push_back(char(reader.U8()));
        original.submitted.push_back(sub);
    }
    if (Encode(s,original).Bytes()!=golden) brook::parity::Fail("TRIM edge record roundtrip");
    return Encode(s,WithDeclaredDeviations(s,original));
}
}
int main(int argc,char** argv) {
    return brook::parity::Main(argc,argv,{"ext2_trim_plan_edges",Compare,Replay},GoldenWithDeclaredDeviations);
}
