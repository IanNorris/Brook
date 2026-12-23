#pragma once
// Corpus, case specs and record layouts for the TRIM planning golden (src/tests/goldens/capture/
// ext2_trim_plan.cpp), shared with its parity test (main.cpp, task #48). Every record carries its
// inputs (a case seed where the inputs are large and regenerated from it), so a Rust implementation
// can be replayed from the golden alone. The implementation under test is a template argument: the
// C++ originals (CppImpl) for the golden, and the facade (RustImpl) for parity.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "ahci_read_plan.h"
#include "../reference/ext2_trim_plan.h"
#include "large_ext2_geometry.h"

namespace brook::ext2_trim_parity {

// Every type and function here is the C++ reference copy (task #60); the adapter converts for the facade.
using namespace brook::cpp_reference;

using golden::Record;
using golden::SplitMix64;

constexpr uint64_t CorpusSeed = 0x65787432'7472696dULL;  // "ext2trim"
constexpr uint32_t BlockBytes = 4096;
constexpr uint32_t GroupBlocks = 32768;
constexpr uint32_t InodesPerGroup = 32;
constexpr uint8_t KindScan = 0, KindValidate = 1, KindPayloads = 2, KindPayloadsWide = 3,
                  KindParse = 4, KindPayloadLimit = 5, KindPlanTrim = 6;
constexpr int RandomScanCasesPerConfig = 3000;
constexpr int RandomValidateCases = 3000;
constexpr int RandomPayloadCases = 3000;
constexpr uint32_t MaxRecordedRanges = 8;
constexpr int WidePayloadCases = 1000;
constexpr uint64_t WideCorpusSeed = 0x7769646574726d31ULL;  // "widetrm1"
constexpr uint64_t WidePartitionLba = 2048;
constexpr uint64_t WidePartitionSectors = 1ull << 33;
constexpr uint32_t WideLargestRangeEntries = 40;
constexpr int RandomParseCases = 3000;
constexpr int RandomPlanCases = 3000;
constexpr int RandomPayloadLimitCases = 100;
constexpr uint64_t RequestCorpusSeed = 0x7265717472696d31ULL;  // "reqtrim1"
constexpr uint32_t IdentifyBytes = 512;
constexpr uint32_t SupportWord = 169, LimitWord = 105;
constexpr uint32_t WideEntriesPerBlock = TrimPayloadBlockBytes / TrimEntryBytes;

// The image a scan or validation runs over: a classic ext2 group table built from the C++ geometry.
struct Image {
    uint32_t blocks = 0;
    LargeExt2Geometry geometry{};
    uint8_t uuid[16]{};
    uint8_t super[1024]{};
    std::vector<std::vector<uint8_t>> descriptors;
    std::vector<std::vector<uint8_t>> bitmaps;
};

inline void Put(uint8_t* p, uint32_t value, unsigned bytes = 4) {
    for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(value >> (8 * i));
}

inline Image BuildImage(uint32_t blocks) {
    Image image;
    image.blocks = blocks;
    image.uuid[0] = 1;
    LargeExt2GeometryMake(blocks, image.geometry);
    const uint32_t groups = image.geometry.groups;
    uint32_t freeTotal = 0;
    for (uint32_t g = 0; g < groups; ++g) {
        image.descriptors.emplace_back(32, 0);
        image.bitmaps.emplace_back(BlockBytes, 0);
        const uint64_t begin = uint64_t(g) * GroupBlocks;
        uint64_t first = 0, end = 0;
        LargeExt2GroupBounds(image.geometry, g, first, end);
        auto& bitmap = image.bitmaps[g];
        auto setBit = [&](uint64_t block) { bitmap[(block - begin) / 8] |= uint8_t(1u << ((block - begin) % 8)); };
        for (uint64_t b = begin; b < first; ++b) setBit(b);
        for (unsigned field = 0; field < 3; ++field) {
            Put(image.descriptors[g].data() + 4 * field, uint32_t(begin) + 2 + field);
            setBit(begin + 2 + field);
        }
        uint32_t used = 0;
        for (uint32_t i = 0; i < end - begin; ++i) used += (bitmap[i / 8] >> (i % 8)) & 1u;
        const uint32_t freeBlocks = uint32_t(end - begin) - used;
        Put(image.descriptors[g].data() + 12, freeBlocks, 2);
        freeTotal += freeBlocks;
    }
    uint8_t* s = image.super;
    Put(s, InodesPerGroup * groups);
    Put(s + 4, blocks);
    Put(s + 12, freeTotal);
    Put(s + 24, 2);
    Put(s + 28, 2);
    Put(s + 32, GroupBlocks);
    Put(s + 36, GroupBlocks);
    Put(s + 40, InodesPerGroup);
    Put(s + 56, 0xef53, 2);
    Put(s + 58, 1, 2);
    Put(s + 76, 1);
    Put(s + 84, 11);
    Put(s + 88, 128, 2);
    Put(s + 96, 2);
    Put(s + 100, 3);
    std::memcpy(s + 104, image.uuid, sizeof image.uuid);
    return image;
}

inline uint64_t Fnv(uint64_t hash, uint64_t value) {
    for (int i = 0; i < 8; ++i) { hash ^= (value >> (8 * i)) & 0xff; hash *= 0x100000001b3ULL; }
    return hash;
}

struct Mutation { uint8_t region = 0; uint32_t group = 0, index = 0; uint8_t flip = 0; };
enum : uint8_t { RegionNone, RegionSuper, RegionDescriptor, RegionBitmap };

inline void Apply(Image& image, const Mutation& m) {
    switch (m.region) {
    case RegionSuper: image.super[m.index % 1024] ^= m.flip; break;
    case RegionDescriptor: image.descriptors[m.group % image.descriptors.size()][m.index % 32] ^= m.flip; break;
    case RegionBitmap: image.bitmaps[m.group % image.bitmaps.size()][m.index % BlockBytes] ^= m.flip; break;
    default: break;
    }
}

// The inputs of one case. Scan and request cases are fully described here; the large generated
// cases (validate, narrow payloads) carry only the seed their generator draws from.
struct ScanSpec { uint32_t blocks; uint32_t minBlocks; int64_t sectorDelta; uint32_t failReadAt; uint32_t failEmitAt; Mutation mutation; };
struct WideSpec {
    TrimRange partition{};
    std::vector<TrimRange> ranges;
    std::vector<TrimRange> reserved;
    uint32_t scratchBytes = 0;
    uint16_t identifyLimit = 0;
    uint32_t failSubmitAt = 0;
};
struct ParseSpec { bool absent = false; std::string text; };
struct LimitSpec { bool absent = false; uint16_t support = 0, limit = 0; uint32_t size = 0; bool noise = false; std::vector<uint8_t> identify; };
struct PlanSpec { uint16_t payloadBlocks = 0, identifyLimit = 0; uint64_t dma = 0; bool dma64 = false; };

struct Spec {
    uint8_t kind = KindScan;
    ScanSpec scan{};
    uint64_t seed = 0;
    WideSpec wide{};
    ParseSpec parse{};
    LimitSpec limit{};
    PlanSpec plan{};
};

// Writes the inputs of a case, in the order a replay decodes them.
inline void WriteInputs(Record& r, const Spec& s) {
    r.U8(s.kind);
    switch (s.kind) {
    case KindScan:
        r.U32(s.scan.blocks).U32(s.scan.minBlocks).I64(s.scan.sectorDelta).U32(s.scan.failReadAt).U32(s.scan.failEmitAt);
        r.U8(s.scan.mutation.region).U32(s.scan.mutation.group).U32(s.scan.mutation.index).U8(s.scan.mutation.flip);
        break;
    case KindValidate:
    case KindPayloads:
        r.U64(s.seed);
        break;
    case KindPayloadsWide:
        r.U64(s.wide.partition.lba).U64(s.wide.partition.sectors).U32(uint32_t(s.wide.ranges.size()));
        r.U32(uint32_t(s.wide.reserved.size())).U32(s.wide.scratchBytes).U32(s.wide.identifyLimit).U32(s.wide.failSubmitAt);
        for (const auto& range : s.wide.ranges) r.U64(range.lba).U64(range.sectors);
        for (const auto& range : s.wide.reserved) r.U64(range.lba).U64(range.sectors);
        break;
    case KindParse:
        r.Bool(s.parse.absent).U32(uint32_t(s.parse.text.size()));
        for (char c : s.parse.text) r.U8(uint8_t(c));
        break;
    case KindPayloadLimit:
        r.Bool(s.limit.absent).U32(s.limit.size).U32(s.limit.support).U32(s.limit.limit).Bool(s.limit.noise);
        if (s.limit.noise) for (uint8_t b : s.limit.identify) r.U8(b);
        break;
    case KindPlanTrim:
        r.U32(s.plan.payloadBlocks).U32(s.plan.identifyLimit).U64(s.plan.dma).Bool(s.plan.dma64);
        break;
    }
}

// The C++ originals and the facade expose the same call shapes; each case runs through one of them.
struct CppImpl {
    static bool Parse(const char* s, uint32_t n, SsdTrimRequest& out) { return brook::cpp_reference::SsdTrimParseRequest(s, n, out); }
    static uint16_t PayloadLimit(const uint8_t* p, uint32_t n) { return brook::cpp_reference::AtaTrimPayloadLimit(p, n); }
    static bool PlanTrim(AhciReadPlan& out, uint16_t b, uint16_t l, uint64_t dma, bool dma64) { return brook::cpp_reference::AhciPlanTrim(out, b, l, dma, dma64); }
    template<class Submit> static bool Visit(const TrimRange* r, uint32_t c, TrimRange p, const TrimRange* res, uint32_t rc,
                                             uint8_t* scratch, uint32_t sb, uint16_t lim, Submit submit) {
        return brook::cpp_reference::TrimVisitPayloads(r, c, p, res, rc, scratch, sb, lim, submit);
    }
    static bool Validate(const LargeExt2Geometry& g, TrimRange p, uint32_t group, uint32_t ipg, const uint8_t* desc,
                         const uint8_t* disk, const uint8_t* cached, uint32_t bytes, Ext2TrimGroup& out) {
        return brook::cpp_reference::Ext2TrimValidateGroup(g, p, group, ipg, desc, disk, cached, bytes, out);
    }
    template<class Read, class Emit> static Ext2TrimScanResult Scan(TrimRange p, const uint8_t* uuid, uint32_t minBlocks,
                                                                   Ext2TrimScan& scratch, Read read, Emit emit) {
        return brook::cpp_reference::Ext2TrimScanClean(p, uuid, minBlocks, scratch, read, emit);
    }
};

template<class Impl>
void AppendScan(Record& r, const ScanSpec& c) {
    Image image = BuildImage(c.blocks);
    Apply(image, c.mutation);
    const TrimRange partition{2048, uint64_t(int64_t(uint64_t(c.blocks) * 8) + c.sectorDelta)};
    uint32_t reads = 0, emits = 0;
    uint64_t readHash = 0xcbf29ce484222325ULL;
    std::vector<TrimRange> emitted;
    auto read = [&](uint64_t offset, void* out, uint32_t bytes) {
        ++reads;
        readHash = Fnv(Fnv(readHash, offset), bytes);
        if (c.failReadAt && reads == c.failReadAt) return false;
        if (offset == 1024 && bytes == sizeof image.super) { std::memcpy(out, image.super, bytes); return true; }
        for (uint32_t g = 0; g < image.geometry.groups; ++g) {
            if (offset == BlockBytes + uint64_t(g) * 32 && bytes == 32) { std::memcpy(out, image.descriptors[g].data(), bytes); return true; }
            if (offset == (uint64_t(g) * GroupBlocks + 2) * BlockBytes && bytes == BlockBytes) { std::memcpy(out, image.bitmaps[g].data(), bytes); return true; }
        }
        return false;
    };
    auto emit = [&](TrimRange range) {
        ++emits;
        emitted.push_back(range);
        return !(c.failEmitAt && emits == c.failEmitAt);
    };
    Ext2TrimScan scratch{};
    const auto result = Impl::Scan(partition, image.uuid, c.minBlocks, scratch, read, emit);
    r.U8(uint8_t(result)).U32(reads).U64(readHash).U32(uint32_t(emitted.size()));
    uint64_t emittedHash = 0xcbf29ce484222325ULL;
    for (const auto& range : emitted) emittedHash = Fnv(Fnv(emittedHash, range.lba), range.sectors);
    r.U64(emittedHash);
    for (size_t i = 0; i < emitted.size() && i < MaxRecordedRanges; ++i) r.U64(emitted[i].lba).U64(emitted[i].sectors);
}

// Validation of one group. The case seed draws the image edits, the partition and the bitmap size.
template<class Impl>
void AppendValidate(Record& r, uint64_t seed) {
    SplitMix64 rng(seed);
    const uint32_t configs[] = {GroupBlocks + 8, 3 * GroupBlocks - 100, 3 * GroupBlocks + 16};
    const uint32_t blocks = configs[rng.NextBelow(3)];
    Image image = BuildImage(blocks);
    const uint32_t group = uint32_t(rng.NextBelow(image.geometry.groups + 1));  // sometimes out of range
    const uint32_t realGroup = group % image.geometry.groups;
    std::vector<uint8_t> disk = image.bitmaps[realGroup], cached = image.bitmaps[realGroup];
    std::vector<uint8_t> descriptor = image.descriptors[realGroup];
    const uint32_t edits = uint32_t(rng.NextBelow(4));
    for (uint32_t i = 0; i < edits; ++i) {
        const uint32_t target = uint32_t(rng.NextBelow(3));
        const uint32_t index = uint32_t(rng.NextBelow(target == 2 ? 32 : 40));  // concentrate on the metadata bytes
        const uint8_t flip = uint8_t(1u << rng.NextBelow(8));
        (target == 0 ? disk : target == 1 ? cached : descriptor)[index] ^= flip;
    }
    const uint32_t bitmapBytes = rng.NextBelow(16) ? BlockBytes : uint32_t(rng.NextBelow(8192));
    const TrimRange partition{2048, uint64_t(blocks) * 8 + (rng.NextBelow(16) ? 0 : 8)};
    Ext2TrimGroup plan{};
    plan.freeBlocks = 0xdeadbeef;  // sentinel: a failing call must leave `out` zeroed
    const bool ok = Impl::Validate(image.geometry, partition, group, InodesPerGroup, descriptor.data(),
                                   disk.data(), cached.data(), bitmapBytes, plan);
    r.U32(blocks).U32(group).U32(bitmapBytes).U64(partition.sectors).Bool(ok);
    r.U32(plan.freeBlocks).U32(plan.reservedCount);
    for (uint32_t i = 0; i < 4; ++i) r.U64(plan.reserved[i].lba).U64(plan.reserved[i].sectors);
}

// A narrow payload plan: random ranges, reserved ranges and scratch, drawn from the case seed.
template<class Impl>
void AppendPayloads(Record& r, uint64_t seed) {
    SplitMix64 rng(seed);
    const TrimRange partition{2048, 1ull << 20};
    TrimRange reserved[3]{};
    const uint32_t reservedCount = uint32_t(rng.NextBelow(4));
    for (uint32_t i = 0; i < reservedCount && i < 3; ++i) {
        const uint64_t lba = 2048 + rng.NextBelow(1ull << 20);
        reserved[i] = {lba, 1 + rng.NextBelow(512)};
    }
    const uint32_t count = uint32_t(rng.NextBelow(12));
    std::vector<TrimRange> ranges;
    uint64_t cursor = 2048;
    for (uint32_t i = 0; i < count; ++i) {
        cursor += rng.NextBelow(rng.NextBelow(8) ? 4096 : 0x30000);
        if (!rng.NextBelow(10)) cursor -= cursor > 2048 ? rng.NextBelow(64) : 0;  // occasionally overlap the previous range
        const uint64_t sectors = rng.NextBelow(5) ? 1 + rng.NextBelow(300) : 1 + rng.NextBelow(150000);
        ranges.push_back({cursor, sectors});
        cursor += sectors;
    }
    const uint32_t scratchChoices[] = {0, 512, 1024, 1536, 4096};
    const uint32_t scratchBytes = scratchChoices[rng.NextBelow(5)];
    const uint16_t identifyLimit = uint16_t(rng.NextBelow(5) == 0 ? rng.NextBelow(9) : 1 + rng.NextBelow(8));
    const uint32_t failSubmitAt = rng.NextBelow(4) == 0 ? uint32_t(1 + rng.NextBelow(4)) : 0;
    std::vector<uint8_t> scratch(4096, 0xAA);
    uint32_t submits = 0;
    uint64_t submitHash = 0xcbf29ce484222325ULL;
    const bool ok = Impl::Visit(ranges.empty() ? nullptr : ranges.data(), count, partition, reserved, reservedCount,
                                scratchBytes ? scratch.data() : nullptr, scratchBytes, identifyLimit,
                                [&](uint16_t blocks) {
        ++submits;
        submitHash = Fnv(submitHash, blocks);
        for (uint32_t i = 0; i < uint32_t(blocks) * TrimPayloadBlockBytes && i < scratch.size(); ++i)
            submitHash = Fnv(submitHash, scratch[i]);
        return !(failSubmitAt && submits == failSubmitAt);
    });
    r.U32(count).U32(reservedCount).U32(scratchBytes).U32(identifyLimit).U32(failSubmitAt);
    for (const auto& range : ranges) r.U64(range.lba).U64(range.sectors);
    for (uint32_t i = 0; i < reservedCount && i < 3; ++i) r.U64(reserved[i].lba).U64(reserved[i].sectors);
    r.Bool(ok).U32(submits).U64(submitHash);
}

// Draws the wide payload case `index` from its own stream: entry counts land around multiples of
// the payload capacity, with and without a submit that fails.
inline WideSpec GenerateWide(SplitMix64& rng, int index) {
    WideSpec w;
    w.partition = TrimRange{WidePartitionLba, WidePartitionSectors};
    const uint32_t scratchChoices[] = {512, 1024, 1536, 4096};
    w.scratchBytes = scratchChoices[rng.NextBelow(4)];
    w.identifyLimit = uint16_t(1 + rng.NextBelow(3));
    const uint32_t payloadBlocks = std::min<uint32_t>(w.scratchBytes / TrimPayloadBlockBytes, w.identifyLimit);
    const uint32_t capacity = payloadBlocks * WideEntriesPerBlock;
    const uint32_t payloads = 1 + uint32_t(rng.NextBelow(3));
    const int64_t nudge = int64_t(rng.NextBelow(4)) - 1;
    const int64_t wanted = int64_t(payloads) * capacity + (nudge == 2 ? int64_t(rng.NextBelow(capacity)) : nudge);
    uint64_t cursor = WidePartitionLba + rng.NextBelow(64);
    int64_t entries = 0;
    while (entries < wanted && w.ranges.size() < 600) {
        cursor += 1 + rng.NextBelow(16);
        const uint64_t sectors = rng.NextBelow(4) == 0 ? 1 + rng.NextBelow(TrimEntryMaxSectors)
                                                  : 1 + rng.NextBelow(WideLargestRangeEntries * uint64_t(TrimEntryMaxSectors));
        w.ranges.push_back({cursor, sectors});
        cursor += sectors;
        entries += int64_t((sectors + TrimEntryMaxSectors - 1) / TrimEntryMaxSectors);
    }
    if (index % 7 == 0 && !w.ranges.empty()) w.ranges.back().sectors = 0;  // a range the device cannot take
    const uint32_t reservedCount = uint32_t(rng.NextBelow(3));
    for (uint32_t i = 0; i < reservedCount; ++i)
        w.reserved.push_back({1 + rng.NextBelow(WidePartitionLba - 1), 1 + rng.NextBelow(256)});
    w.failSubmitAt = rng.NextBelow(3) == 0 ? uint32_t(1 + rng.NextBelow(5)) : 0;
    return w;
}

template<class Impl>
void AppendWide(Record& r, const WideSpec& w) {
    std::vector<uint8_t> scratch(4096, 0xAA);
    uint32_t submits = 0;
    uint64_t submitHash = 0xcbf29ce484222325ULL;
    const bool ok = Impl::Visit(w.ranges.empty() ? nullptr : w.ranges.data(), uint32_t(w.ranges.size()), w.partition,
                                w.reserved.empty() ? nullptr : w.reserved.data(), uint32_t(w.reserved.size()),
                                scratch.data(), w.scratchBytes, w.identifyLimit, [&](uint16_t blocks) {
        ++submits;
        submitHash = Fnv(submitHash, blocks);
        for (uint32_t i = 0; i < uint32_t(blocks) * TrimPayloadBlockBytes && i < scratch.size(); ++i)
            submitHash = Fnv(submitHash, scratch[i]);
        return !(w.failSubmitAt && submits == w.failSubmitAt);
    });
    r.Bool(ok).U32(submits).U64(submitHash);
}

template<class Impl>
void AppendParse(Record& r, const ParseSpec& p) {
    std::vector<char> bytes(p.text.begin(), p.text.end());
    SsdTrimRequest out;
    out.run = true;  // sentinels: the function must reset all three
    out.minimumMiB = 0xdeadbeef;
    out.maximumMiB = 0xfeedface;
    const bool ok = Impl::Parse(p.absent ? nullptr : (bytes.empty() ? "" : bytes.data()), uint32_t(bytes.size()), out);
    r.Bool(ok).Bool(out.run).U32(out.minimumMiB).U32(out.maximumMiB);
}

// The identify bytes of a payload-limit case: random bytes when `noise`, otherwise zero with the
// support and limit words set (the words only exist when the buffer holds them).
inline std::vector<uint8_t> LimitIdentify(const LimitSpec& l) {
    if (l.noise) return l.identify;
    std::vector<uint8_t> identify(l.size, 0);
    if (l.size >= IdentifyBytes) {
        identify[SupportWord * 2] = uint8_t(l.support);
        identify[SupportWord * 2 + 1] = uint8_t(l.support >> 8);
        identify[LimitWord * 2] = uint8_t(l.limit);
        identify[LimitWord * 2 + 1] = uint8_t(l.limit >> 8);
    }
    return identify;
}

template<class Impl>
void AppendPayloadLimit(Record& r, const LimitSpec& l) {
    const std::vector<uint8_t> identify = LimitIdentify(l);
    const uint16_t result = Impl::PayloadLimit(l.absent ? nullptr : (identify.empty() ? reinterpret_cast<const uint8_t*>("") : identify.data()), l.size);
    r.U32(result);
}

template<class Impl>
void AppendPlanTrim(Record& r, const PlanSpec& p) {
    AhciReadPlan plan{};
    plan.commandFlags = 0xffff;  // sentinels: a refused call must leave the plan reset, not these
    plan.dmaLow = 0xdeadbeef;
    plan.fis[0] = 0xee;
    const bool ok = Impl::PlanTrim(plan, p.payloadBlocks, p.identifyLimit, p.dma, p.dma64);
    r.Bool(ok);
    for (uint8_t b : plan.fis) r.U8(b);
    r.U32(plan.commandFlags).U32(plan.prdtEntries).U32(plan.dmaLow).U32(plan.dmaHigh).U32(plan.byteCountMinusOne);
}

// The record of one case: its inputs, then what the implementation did with them.
template<class Impl>
Record RecordFor(const Spec& spec) {
    Record r;
    WriteInputs(r, spec);
    switch (spec.kind) {
    case KindScan:
        AppendScan<Impl>(r, spec.scan);
        break;
    case KindValidate: AppendValidate<Impl>(r, spec.seed); break;
    case KindPayloads: AppendPayloads<Impl>(r, spec.seed); break;
    case KindPayloadsWide: AppendWide<Impl>(r, spec.wide); break;
    case KindParse: AppendParse<Impl>(r, spec.parse); break;
    case KindPayloadLimit: AppendPayloadLimit<Impl>(r, spec.limit); break;
    case KindPlanTrim: AppendPlanTrim<Impl>(r, spec.plan); break;
    }
    return r;
}

// The record of inputs only, for a parity difference report.
inline Record InputsOf(const Spec& spec) {
    Record r;
    WriteInputs(r, spec);
    return r;
}

// A request built from `valid` with a few random edits: replaced, inserted or deleted bytes.
inline std::string MutateRequest(const std::string& valid, SplitMix64& rng) {
    static const char Alphabet[] = "run-dy 0123456789\n\t x";
    std::string text = valid;
    const uint32_t edits = 1 + uint32_t(rng.NextBelow(3));
    for (uint32_t i = 0; i < edits; ++i) {
        const char c = Alphabet[rng.NextBelow(sizeof Alphabet - 1)];
        const uint64_t at = text.empty() ? 0 : rng.NextBelow(text.size());
        switch (rng.NextBelow(3)) {
        case 0: if (!text.empty()) text[at] = c; break;
        case 1: text.insert(text.begin() + at, c); break;
        default: if (!text.empty()) text.erase(text.begin() + at); break;
        }
    }
    return text;
}

// Every case of the golden, in capture order. The parity test walks the same sequence.
template<class F>
void ForEachSpec(F&& visit) {
    SplitMix64 rng(CorpusSeed);
    const uint32_t configs[] = {GroupBlocks + 8, 3 * GroupBlocks - 100};
    const uint32_t minimums[] = {1, 2, 3, 5, 64, GroupBlocks};
    auto scan = [&](uint32_t blocks, uint32_t minBlocks, int64_t delta, uint32_t readAt, uint32_t emitAt, Mutation m) {
        Spec s;
        s.kind = KindScan;
        s.scan = {blocks, minBlocks, delta, readAt, emitAt, m};
        visit(s);
    };
    for (uint32_t blocks : configs) {
        for (uint32_t minBlocks : minimums) scan(blocks, minBlocks, 0, 0, 0, {});
        for (int64_t delta : {-8, -1, 1, 8}) scan(blocks, 1, delta, 0, 0, {});
        for (uint32_t readAt = 1; readAt <= 12; ++readAt) scan(blocks, 1, 0, readAt, 0, {});
        for (uint32_t emitAt = 1; emitAt <= 4; ++emitAt) scan(blocks, 1, 0, 0, emitAt, {});
        scan(blocks, 0, 0, 0, 0, {});
        for (int i = 0; i < RandomScanCasesPerConfig; ++i) {
            Mutation m;
            m.region = uint8_t(1 + rng.NextBelow(3));
            m.group = uint32_t(rng.NextBelow(4));
            const uint32_t span = m.region == RegionSuper ? (rng.NextBelow(2) ? 128 : 1024) : m.region == RegionDescriptor ? 32 : 40;
            m.index = uint32_t(rng.NextBelow(span));
            m.flip = uint8_t(1u << rng.NextBelow(8));
            const uint32_t minBlocks = minimums[rng.NextBelow(6)];
            const uint32_t failReadAt = rng.NextBelow(8) == 0 ? uint32_t(1 + rng.NextBelow(10)) : 0;
            const uint32_t failEmitAt = rng.NextBelow(8) == 0 ? uint32_t(1 + rng.NextBelow(3)) : 0;
            scan(blocks, minBlocks, 0, failReadAt, failEmitAt, m);
        }
    }
    for (int i = 0; i < RandomValidateCases; ++i) {
        Spec s;
        s.kind = KindValidate;
        s.seed = rng.Next();
        visit(s);
    }
    for (int i = 0; i < RandomPayloadCases; ++i) {
        Spec s;
        s.kind = KindPayloads;
        s.seed = rng.Next();
        visit(s);
    }
    SplitMix64 wideRng(WideCorpusSeed);  // separate stream: the cases above keep their draws
    for (int i = 0; i < WidePayloadCases; ++i) {
        Spec s;
        s.kind = KindPayloadsWide;
        s.wide = GenerateWide(wideRng, i);
        visit(s);
    }
    SplitMix64 requestRng(RequestCorpusSeed);  // a third stream, so the cases above keep their draws
    const char* fixed[] = {
        "", "\n", "run\n", "dry-run\n", "run 1\n", "run 1 2\n", "dry-run 1\n", "dry-run 5 10\n",
        "run 524288\n", "run 524289\n", "run 1 524288\n", "run 1 524289\n", "run 0\n", "run 0 0\n",
        "run 5 3\n", "run 5 5\n", "run 5 0\n", "run  1\n", "run 1  2\n", "run 1 2 3\n", "run 1 \n", "run \n",
        "run1\n", "runx\n", "run", "run 1", "dry-run", "dry-run 1 2", "r\n", "ru\n", "dry\n", "dry-ru\n",
        "run 1a\n", "run -1\n", "run 1 2a\n", "run 00000001\n", "run 4294967296\n", "RUN\n", " run\n",
        "run\r\n", "run\n\n", "run 1\n2\n", "dry-run 1 2\n", "dry-run 1 2 3\n", "dry-runs\n", "runrun\n",
        "run 99999999999999999999\n", "run 1 99999999999999999999\n", "run 524288 524288\n",
    };
    auto parse = [&](const std::string& text, bool absent) {
        Spec s;
        s.kind = KindParse;
        s.parse = {absent, text};
        visit(s);
    };
    for (const char* text : fixed) parse(text, false);
    parse("run\n", true);  // a null pointer with a length: refused
    parse("", true);       // the empty request with a null: dry-run
    for (int i = 0; i < RandomParseCases; ++i) {
        const char* base = fixed[requestRng.NextBelow(sizeof fixed / sizeof fixed[0])];
        parse(MutateRequest(base, requestRng), false);
    }
    const uint16_t supports[] = {0, 1, 0x0001, 0x0003, 0x8001, 0x4000, 0xfffe, 0xffff, 0x0100, 0x0101};
    const uint16_t limits[] = {0, 1, 2, 8, 0x00ff, 0x7fff, 0x8000, 0xfffe, 0xffff};
    const uint32_t sizes[] = {0, 1, 511, 512, 513, 1024};
    auto limit = [&](uint16_t support, uint16_t lim, uint32_t size, bool absent, bool noise) {
        Spec s;
        s.kind = KindPayloadLimit;
        s.limit.absent = absent;
        s.limit.support = support;
        s.limit.limit = lim;
        s.limit.size = size;
        s.limit.noise = noise;
        if (noise) {
            s.limit.identify.resize(size);
            for (auto& b : s.limit.identify) b = uint8_t(requestRng.NextU32());
        }
        visit(s);
    };
    for (uint16_t support : supports)
        for (uint16_t lim : limits)
            for (uint32_t size : sizes) limit(support, lim, size, false, false);
    for (uint32_t size : sizes) limit(1, 8, size, true, false);
    for (int i = 0; i < RandomPayloadLimitCases; ++i) {
        const uint16_t support = uint16_t(requestRng.NextBelow(2) ? requestRng.NextU32() : supports[requestRng.NextBelow(10)]);
        const uint16_t lim = uint16_t(requestRng.NextBelow(2) ? requestRng.NextU32() : limits[requestRng.NextBelow(9)]);
        limit(support, lim, sizes[3 + requestRng.NextBelow(3)], false, true);
    }
    const uint16_t blocks[] = {0, 1, 2, 8, 127, 128, 129, 0xff, 0x100, 0x101, 0xffff};
    const uint16_t planLimits[] = {0, 1, 2, 8, 128, 0x100, 0xffff};
    const uint64_t dmas[] = {0, 1, 2, 0x1000, 0xfffff000ull, 0xfffffffeull, 0x100000000ull, 0x100001000ull,
                             ~uint64_t(0), ~uint64_t(0) - 1, ~uint64_t(0) - 0xfff};
    auto plan = [&](uint16_t b, uint16_t lim, uint64_t dma, bool dma64) {
        Spec s;
        s.kind = KindPlanTrim;
        s.plan = {b, lim, dma, dma64};
        visit(s);
    };
    for (uint16_t b : blocks)
        for (uint16_t lim : planLimits)
            for (uint64_t dma : dmas)
                for (bool dma64 : {false, true}) plan(b, lim, dma, dma64);
    for (int i = 0; i < RandomPlanCases; ++i) {
        const uint16_t b = uint16_t(requestRng.NextBelow(3) ? 1 + requestRng.NextBelow(130) : requestRng.NextU32());
        const uint16_t lim = uint16_t(requestRng.NextBelow(3) ? 1 + requestRng.NextBelow(130) : requestRng.NextU32());
        uint64_t dma = requestRng.Next();
        switch (requestRng.NextBelow(3)) { case 0: dma &= 0xffffffffull; break; case 1: dma &= ~uint64_t(1); break; default: break; }
        plan(b, lim, dma, requestRng.NextBelow(2) != 0);
    }
}

}  // namespace brook::ext2_trim_parity
