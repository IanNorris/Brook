// Parity for the BRKVOL ext2 formatter (task #45): the C++ original (brkvol_ext2_format.h) against the
// Rust port through its facade (src/kernel/src/rust_facade/BrkvolExt2Format.h), over the shared corpus,
// and the facade against the golden captured from C++. The compared record holds every write the
// formatter issued, with its bytes, so a mismatch shows the first differing write.
//
// Declared deviation from the C++ original, applied to the C++ record in compare mode and to the
// golden record in replay (no plan produces such a layout, and cryptvol formats only planned ones):
//   D1  a layout with a group whose span (its end minus its first block, as unsigned 64-bit
//       arithmetic, with the end clamped to the volume) is more than one group, or whose metadata
//       (backup superblock and descriptors, bitmaps, inode table, and group 0's two directories)
//       is more than one group of blocks, is refused with InvalidLayout before any write. The span
//       wraps only for a group that starts strictly past the end of the volume. A group starting
//       exactly at the end has span 0 and is not covered by D1: Rust formats it as the C++ does.
//       The C++ wrapped its free counts and wrote past the volume, or set block-bitmap bits past
//       one block.
// The other refusal Rust adds, a descriptor table longer than its blocks, makes the C++ write past
// the table into the rest of the scratch, which is undefined behaviour once the write crosses the
// end of the lent scratch. Rather than tell those apart, no such layout may be in the corpus.
#include <cstdint>

#include "BrkvolExt2FormatCorpus.h"
#include "Parity.h"
#include "rust_facade/BrkvolExt2Format.h"

using namespace brook::brkvol_ext2_format_parity;
using brook::parity::Bytes;

namespace {

// The layout of the reference and of the facade have the same five fields; each side keeps its own type.
brook::BrkvolExt2Layout ToKernelLayout(const brook::cpp_reference::BrkvolExt2Layout& layout) {
    brook::BrkvolExt2Layout out{};
    out.blocks = layout.blocks;
    out.groups = layout.groups;
    out.inodesPerGroup = layout.inodesPerGroup;
    out.inodeTableBlocks = layout.inodeTableBlocks;
    out.descriptorBlocks = layout.descriptorBlocks;
    return out;
}

brook::cpp_reference::BrkvolExt2Layout FromKernelLayout(const brook::BrkvolExt2Layout& layout) {
    brook::cpp_reference::BrkvolExt2Layout out{};
    out.blocks = layout.blocks;
    out.groups = layout.groups;
    out.inodesPerGroup = layout.inodesPerGroup;
    out.inodeTableBlocks = layout.inodeTableBlocks;
    out.descriptorBlocks = layout.descriptorBlocks;
    return out;
}

// The Rust port's answers, through the facade, with the reference's layout type.
struct RustImpl {
    static bool Plan(uint64_t bytes, uint32_t inodesPerGroup, brook::cpp_reference::BrkvolExt2Layout& out) {
        brook::BrkvolExt2Layout layout{};
        const bool ok = brook::rust_facade::BrkvolExt2Plan(bytes, inodesPerGroup, layout);
        out = FromKernelLayout(layout);
        return ok;
    }
    template<class Write>
    static int Format(const brook::cpp_reference::BrkvolExt2Layout& layout, const uint8_t (&uuid)[16],
                      uint32_t now, uint8_t* scratch, uint32_t scratchBlocks, Write write) {
        return brook::rust_facade::BrkvolExt2Format(ToKernelLayout(layout), uuid, now, scratch, scratchBlocks, write);
    }
};

// Whether a format layout is one D1 covers: a group whose span or metadata is more than a group.
bool HasGroupOutsideItsBounds(const brook::cpp_reference::BrkvolExt2Layout& layout) {
    namespace detail = brook::cpp_reference::brkvol_ext2_detail;
    for (uint32_t group = 0; group < layout.groups; ++group) {
        const uint64_t first = uint64_t(group) * BlocksPerGroup;
        const uint64_t end = first + BlocksPerGroup < layout.blocks ? first + BlocksPerGroup : layout.blocks;
        const uint64_t backup = brook::LargeExt2HasBackup(group) ? 1 + uint64_t(layout.descriptorBlocks) : 0;
        const uint64_t used =
            backup + detail::GroupBitmapBlocks + layout.inodeTableBlocks + (group == 0 ? detail::DirectoryCount : 0);
        // `end - first` wraps for a group that starts strictly past the end, as the C++ computes it.
        if (used > BlocksPerGroup || end - first > BlocksPerGroup) return true;
    }
    return false;
}

// Whether the C++ would write the descriptor table past its blocks (undefined once past the scratch).
bool DescriptorTableOverflows(const brook::cpp_reference::BrkvolExt2Layout& layout) {
    return uint64_t(layout.groups) * brook::cpp_reference::brkvol_ext2_detail::DescriptorBytes > uint64_t(layout.descriptorBlocks) * brook::BrkvolExt2Block;
}

// The record with D1 applied: a D1 layout ends with InvalidLayout and no write.
Record WithDeclaredDeviations(const Spec& spec, Record original) {
    if (spec.kind != KindFormat || !HasGroupOutsideItsBounds(spec.layout)) return original;
    Record refused;
    WriteInputs(refused, spec);
    constexpr uint32_t NoCalls = 0;
    refused.I64(brook::cpp_reference::brkvol_ext2_detail::InvalidLayout).U32(NoCalls);
    return refused;
}

void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Spec& spec) {
        if (spec.kind == KindFormat && DescriptorTableOverflows(spec.layout))
            brook::parity::Fail("corpus layout overflows its descriptor table (undefined in the C++)");
        CHECK_PARITY(run, InputsOf(spec), WithDeclaredDeviations(spec, RecordFor<CppImpl>(spec)),
                     RecordFor<RustImpl>(spec));
    };
    ForEachSpec(compare);
    ForEachLiveSpec(brook::parity::CaseCount(), compare);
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

// The golden record with D1 applied.
Record GoldenWithDeclaredDeviations(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Spec spec = DecodeSpec(reader);
    Record recorded;
    for (uint8_t byte : goldenRecord) recorded.U8(byte);
    return WithDeclaredDeviations(spec, recorded);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"brkvol_ext2_format", Compare, Replay}, GoldenWithDeclaredDeviations);
}
