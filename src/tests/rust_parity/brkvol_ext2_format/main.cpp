// Parity for the BRKVOL ext2 formatter (task #45): the C++ original (brkvol_ext2_format.h) against the
// Rust port through its facade (src/kernel/src/rust_facade/BrkvolExt2Format.h), over the shared corpus,
// and the facade against the golden captured from C++. The compared record holds every write the
// formatter issued, with its bytes, so a mismatch shows the first differing write.
#include <cstdint>

#include "BrkvolExt2FormatCorpus.h"
#include "Parity.h"
#include "rust_facade/BrkvolExt2Format.h"

using namespace brook::brkvol_ext2_format_parity;
using brook::parity::Bytes;

namespace {

// The Rust port's answers, through the facade with the original signatures.
struct RustImpl {
    static bool Plan(uint64_t bytes, uint32_t inodesPerGroup, brook::BrkvolExt2Layout& out) {
        return brook::rust_facade::BrkvolExt2Plan(bytes, inodesPerGroup, out);
    }
    template<class Write>
    static int Format(const brook::BrkvolExt2Layout& layout, const uint8_t (&uuid)[16], uint32_t now,
                      uint8_t* scratch, uint32_t scratchBlocks, Write write) {
        return brook::rust_facade::BrkvolExt2Format(layout, uuid, now, scratch, scratchBlocks, write);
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
    if (s.kind == KindPlan) {
        s.bytes = reader.U64();
        s.inodesPerGroup = reader.U32();
        return s;
    }
    if (s.kind != KindFormat) brook::parity::Fail("golden record has an unknown kind");
    s.layout.blocks = reader.U32();
    s.layout.groups = reader.U32();
    s.layout.inodesPerGroup = reader.U32();
    s.layout.inodeTableBlocks = reader.U32();
    s.layout.descriptorBlocks = reader.U32();
    for (uint8_t& value : s.uuid) value = reader.U8();
    s.now = reader.U32();
    s.failAt = reader.U32();
    s.scratchBlocks = reader.U32();
    s.nullScratch = reader.Bool();
    return s;
}

brook::parity::Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Spec spec = DecodeSpec(reader);
    return RecordFor<RustImpl>(spec);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"brkvol_ext2_format", Compare, Replay});
}
