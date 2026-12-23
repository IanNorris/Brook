#pragma once
// Corpus, case specs and record layouts for the BRKVOL ext2 format golden (src/tests/goldens/capture/
// brkvol_ext2_format.cpp), shared with its parity test (main.cpp, task #45). Each record holds its
// inputs and what the implementation did: for a plan, the verdict and the layout; for a format, every
// write it issued (block, count, bytes, and whether the caller reported success), then the result and
// the call count. A Rust implementation is replayed from the inputs alone. The implementation under test
// is a template argument: the C++ original (CppImpl) for the golden, and the facade for parity.
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "../reference/brkvol_ext2_format.h"

namespace brook::brkvol_ext2_format_parity {

using Layout = brook::cpp_reference::BrkvolExt2Layout;

using golden::Record;
using golden::SplitMix64;

constexpr uint64_t CorpusSeed = 0x42524b564f4c4558ULL;  // "BRKVOLEX"
constexpr uint64_t BlocksPerGroup = 32768;
constexpr uint32_t FormatScratchBlocks = 48;
constexpr uint32_t RandomPlanCases = 20000;
constexpr uint32_t RandomFormatCases = 128;
constexpr uint64_t LiveCorpusSeed = 0x42524b564c495645ULL;  // "BRKVLIVE"
// A format case records every byte of a multi-group write transcript, much more work than a
// layout decision. Keep frequent plan variations and a rounded-up share of full format runs.
constexpr uint64_t LiveFormatCasePeriod = 128;
constexpr uint8_t KindPlan = 0, KindFormat = 1;
constexpr uint8_t Pattern = 0xa5;

// One golden case. A plan spec carries the byte count and inodes per group. A format spec carries the
// layout explicitly (values a plan produced), the identity, the time, the scratch size, and where the
// caller fails a write (0 for none) or passes no scratch at all.
struct Spec {
    uint8_t kind = KindPlan;
    uint64_t bytes = 0;
    uint32_t inodesPerGroup = 0;
    Layout layout{};
    uint8_t uuid[16]{};
    uint32_t now = 0;
    uint32_t failAt = 0;
    uint32_t scratchBlocks = 0;
    bool nullScratch = false;
};

inline void WriteLayout(Record& r, const Layout& layout) {
    r.U32(layout.blocks).U32(layout.groups).U32(layout.inodesPerGroup)
        .U32(layout.inodeTableBlocks).U32(layout.descriptorBlocks);
}

// The inputs of a record, in the order the parity decoder reads them.
inline void WriteInputs(Record& r, const Spec& spec) {
    r.U8(spec.kind);
    if (spec.kind == KindPlan) {
        r.U64(spec.bytes).U32(spec.inodesPerGroup);
        return;
    }
    WriteLayout(r, spec.layout);
    for (uint8_t value : spec.uuid) r.U8(value);
    r.U32(spec.now).U32(spec.failAt).U32(spec.scratchBlocks).Bool(spec.nullScratch);
}

// The inputs alone, as a record: what a parity case is labelled with.
inline Record InputsOf(const Spec& spec) {
    Record r;
    WriteInputs(r, spec);
    return r;
}

// Encodes every write as (block, count, success, run-length bytes) so the record is lossless and small.
inline void EncodeWrite(Record& r, uint64_t block, uint32_t count, const uint8_t* data, bool success) {
    r.U64(block).U32(count).Bool(success);
    const uint32_t size = count * brook::cpp_reference::BrkvolExt2Block;
    for (uint32_t start = 0; start < size;) {
        uint32_t end = start + 1;
        while (end < size && data[end] == data[start]) ++end;
        r.U32(end - start).U8(data[start]);
        start = end;
    }
}

// The C++ original (the reference copy), which the golden records.
struct CppImpl {
    static bool Plan(uint64_t bytes, uint32_t inodesPerGroup, Layout& out) {
        return brook::cpp_reference::BrkvolExt2Plan(bytes, inodesPerGroup, out);
    }
    template<class Write>
    static int Format(const Layout& layout, const uint8_t (&uuid)[16], uint32_t now,
                      uint8_t* scratch, uint32_t scratchBlocks, Write write) {
        return brook::cpp_reference::BrkvolExt2Format(layout, uuid, now, scratch, scratchBlocks, write);
    }
};

// Runs one spec through an implementation and encodes what it did.
template<class Impl>
Record RecordFor(const Spec& spec) {
    Record r;
    WriteInputs(r, spec);
    if (spec.kind == KindPlan) {
        Layout layout{};
        const bool ok = Impl::Plan(spec.bytes, spec.inodesPerGroup, layout);
        r.Bool(ok);
        WriteLayout(r, layout);
        return r;
    }
    std::vector<uint8_t> scratch(FormatScratchBlocks * brook::cpp_reference::BrkvolExt2Block, Pattern);
    uint32_t calls = 0;
    const int result = Impl::Format(spec.layout, spec.uuid, spec.now,
        spec.nullScratch ? nullptr : scratch.data(), spec.scratchBlocks,
        [&](uint64_t block, uint32_t count, const uint8_t* data) {
            const bool success = ++calls != spec.failAt;
            EncodeWrite(r, block, count, data, success);
            return success;
        });
    r.I64(result).U32(calls);
    return r;
}

inline Spec PlanSpec(uint64_t bytes, uint32_t inodesPerGroup) {
    Spec spec;
    spec.kind = KindPlan;
    spec.bytes = bytes;
    spec.inodesPerGroup = inodesPerGroup;
    return spec;
}

inline Spec FormatSpec(const Layout& layout, uint64_t seed, uint32_t failAt,
                       uint32_t scratchBlocks, bool nullScratch) {
    Spec spec;
    spec.kind = KindFormat;
    spec.layout = layout;
    SplitMix64 random(seed);
    spec.now = random.NextU32();
    for (uint8_t& value : spec.uuid) value = static_cast<uint8_t>(random.NextU32());
    spec.failAt = failAt;
    spec.scratchBlocks = scratchBlocks;
    spec.nullScratch = nullScratch;
    return spec;
}

inline Spec RandomPlanSpec(SplitMix64& random, uint64_t index) {
    const uint64_t bytes = random.NextBelow(2ULL * 4096 * BlocksPerGroup * brook::cpp_reference::BrkvolExt2Block);
    const uint32_t ipg = static_cast<uint32_t>(random.NextBelow(260)) * 32 + (index % 2);
    return PlanSpec(bytes, ipg);
}

inline Spec RandomFormatPlanSpec(SplitMix64& random) {
    const uint64_t blocks = random.NextBelow(6 * BlocksPerGroup) + 64;
    const uint32_t ipg = (static_cast<uint32_t>(random.NextBelow(256)) + 1) * 32;
    return PlanSpec(blocks * brook::cpp_reference::BrkvolExt2Block, ipg);
}

// Visits every case in the golden's order. Format cases use layouts the C++ plan produced, so both
// sides replay the same geometry; the plan cases are the edge and random sweeps that produce them.
template<class F>
void ForEachSpec(F&& visit) {
    const uint64_t edgeBlocks[] = {0, 63, 64, 16384, BlocksPerGroup - 1, BlocksPerGroup + 100,
                                   BlocksPerGroup + 300, 24 * BlocksPerGroup + 255,
                                   24 * BlocksPerGroup + 256, 129 * BlocksPerGroup, 4096 * BlocksPerGroup + 1};
    auto plan = [&](uint64_t bytes, uint32_t inodesPerGroup, Layout& layout) {
        visit(PlanSpec(bytes, inodesPerGroup));
        return CppImpl::Plan(bytes, inodesPerGroup, layout);
    };
    auto format = [&](const Layout& layout, uint64_t seed, uint32_t failAt,
                      uint32_t scratchBlocks, bool nullScratch) {
        visit(FormatSpec(layout, seed, failAt, scratchBlocks, nullScratch));
    };
    Layout layout{};
    for (uint64_t blocks : edgeBlocks) {
        if (plan(blocks * brook::cpp_reference::BrkvolExt2Block, 32, layout)) format(layout, blocks, 0, FormatScratchBlocks, false);
    }
    // One large plan with the wide inode table, and every write failed in turn: each failure stops the
    // format at that call, so the transcript and the result must agree at every point.
    plan((3 * BlocksPerGroup + 300) * brook::cpp_reference::BrkvolExt2Block, 1024, layout);
    for (uint32_t fail = 0; fail <= 200; ++fail) format(layout, 0, fail, FormatScratchBlocks, false);
    // Scratch sizes around the minimum: the working area plus the descriptor blocks of a two-block table.
    plan(129 * BlocksPerGroup * brook::cpp_reference::BrkvolExt2Block, 32, layout);
    const uint32_t descriptorBlocks = layout.descriptorBlocks;
    const uint32_t minimum = 16 + descriptorBlocks;
    for (uint32_t blocks : {0u, 1u, 15u, 16u, minimum - 1, minimum, minimum + 1, 47u, 48u})
        format(layout, blocks, 0, blocks, false);
    format(layout, 0, 0, 16, false);
    format(layout, 0, 0, FormatScratchBlocks, true);
    format(Layout{}, 0, 0, FormatScratchBlocks, false);
    // Random layouts a plan produced.
    SplitMix64 random(CorpusSeed);
    for (uint32_t i = 0; i < RandomPlanCases; ++i) {
        const Spec spec = RandomPlanSpec(random, i);
        Layout random_layout{};
        plan(spec.bytes, spec.inodesPerGroup, random_layout);
    }
    for (uint32_t i = 0; i < RandomFormatCases; ++i) {
        const Spec spec = RandomFormatPlanSpec(random);
        if (plan(spec.bytes, spec.inodesPerGroup, layout)) format(layout, random.Next(), 0, FormatScratchBlocks, false);
    }
    // Two layouts no plan produces, for the declared deviation D1 (parity main.cpp): a third group
    // that would start past the end of a 40000-block volume, and an inode table as long as a whole
    // group. Appended last, so every earlier record keeps its place in the golden.
    constexpr uint32_t PastTheEndBlocks = 40000, PastTheEndGroups = 3, SmallInodes = 32;
    Layout pastTheEnd{};
    pastTheEnd.blocks = PastTheEndBlocks;
    pastTheEnd.groups = PastTheEndGroups;
    pastTheEnd.inodesPerGroup = SmallInodes;
    pastTheEnd.inodeTableBlocks = 1;
    pastTheEnd.descriptorBlocks = 1;
    format(pastTheEnd, PastTheEndBlocks, 0, FormatScratchBlocks, false);
    Layout groupLongTable = pastTheEnd;
    groupLongTable.blocks = uint32_t(BlocksPerGroup);
    groupLongTable.groups = 1;
    groupLongTable.inodeTableBlocks = uint32_t(BlocksPerGroup);
    format(groupLongTable, BlocksPerGroup, 0, FormatScratchBlocks, false);
}

// The captured sequence stays fixed. Compare adds exactly count independently seeded cases.
// Choose a C++-planned layout for every format case; a rejected plan cannot become a format call.
template<class F>
void ForEachLiveSpec(uint64_t count, F&& visit) {
    SplitMix64 random(LiveCorpusSeed);
    const uint64_t formatCases = count / LiveFormatCasePeriod + (count % LiveFormatCasePeriod != 0);
    const uint64_t planCases = count - formatCases;
    for (uint64_t i = 0; i < planCases; ++i) visit(RandomPlanSpec(random, i));
    for (uint64_t i = 0; i < formatCases; ++i) {
        Layout layout{};
        Spec plan;
        do {
            plan = RandomFormatPlanSpec(random);
        } while (!CppImpl::Plan(plan.bytes, plan.inodesPerGroup, layout));
        visit(FormatSpec(layout, random.Next(), 0, FormatScratchBlocks, false));
    }
}

}  // namespace brook::brkvol_ext2_format_parity
