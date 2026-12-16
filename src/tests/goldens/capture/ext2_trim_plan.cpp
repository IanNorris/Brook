// Capture program for the ext2 TRIM planning code that the Rust port replaces.
// golden-source: src/kernel/src/ext2_trim_plan.h
// golden-source: src/kernel/src/ssd_trim_plan.h
// usage: capture <source-sha256-hex> <output.bin>
//
// Three corpora, all deterministic: whole-scan runs over mutated in-memory ext2
// images (with injected read and emit failures), single-group validation over
// mutated bitmaps, and payload planning over random range lists. Records hold
// results and everything the code did to its callers (reads issued, ranges
// emitted, payload bytes submitted), so a refactor that reorders any of those
// shows up as a difference. The never-trim-allocated-blocks invariant is
// covered by the bitmap mutations: a flipped allocated bit must turn a result
// into Invalid, never into an emitted range over that block.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "GoldenWriter.h"
#include "ext2_trim_plan.h"

using namespace brook;
using namespace brook::golden;

namespace {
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
// Payloads that fill more than one device payload (task #88). The earlier payload corpus never needs a
// second submit: it plans at most a dozen ranges of at most three entries each, and a payload holds 64
// entries per 512-byte block.
constexpr int WidePayloadCases = 1000;
constexpr uint64_t WideCorpusSeed = 0x7769646574726d31ULL;  // "widetrm1"
constexpr uint64_t WidePartitionLba = 2048;
constexpr uint64_t WidePartitionSectors = 1ull << 33;
// Entries a single large range may need, so a few ranges fill several payloads and records stay small.
constexpr uint32_t WideLargestRangeEntries = 40;
// Request parsing, payload limits and command planning (task #93).
constexpr int RandomParseCases = 3000;
constexpr int RandomPlanCases = 3000;
constexpr int RandomPayloadLimitCases = 100;
constexpr uint64_t RequestCorpusSeed = 0x7265717472696d31ULL;  // "reqtrim1"
constexpr uint32_t IdentifyBytes = 512;
constexpr uint32_t SupportWord = 169, LimitWord = 105;
constexpr uint32_t WideEntriesPerBlock = TrimPayloadBlockBytes / TrimEntryBytes;

struct Image {
    uint32_t blocks = 0;
    LargeExt2Geometry geometry{};
    uint8_t uuid[16]{};
    uint8_t super[1024]{};
    std::vector<std::vector<uint8_t>> descriptors;
    std::vector<std::vector<uint8_t>> bitmaps;
};

void Put(uint8_t* p, uint32_t value, unsigned bytes = 4) {
    for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(value >> (8 * i));
}

Image BuildImage(uint32_t blocks) {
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

uint64_t Fnv(uint64_t hash, uint64_t value) {
    for (int i = 0; i < 8; ++i) { hash ^= (value >> (8 * i)) & 0xff; hash *= 0x100000001b3ULL; }
    return hash;
}

struct Mutation { uint8_t region = 0; uint32_t group = 0, index = 0; uint8_t flip = 0; };
enum : uint8_t { RegionNone, RegionSuper, RegionDescriptor, RegionBitmap };

void Apply(Image& image, const Mutation& m) {
    switch (m.region) {
    case RegionSuper: image.super[m.index % 1024] ^= m.flip; break;
    case RegionDescriptor: image.descriptors[m.group % image.descriptors.size()][m.index % 32] ^= m.flip; break;
    case RegionBitmap: image.bitmaps[m.group % image.bitmaps.size()][m.index % BlockBytes] ^= m.flip; break;
    default: break;
    }
}

struct ScanCase { uint32_t blocks; uint32_t minBlocks; int64_t sectorDelta; uint32_t failReadAt; uint32_t failEmitAt; Mutation mutation; };

void CaptureScan(GoldenWriter& w, const ScanCase& c) {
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
    const auto result = Ext2TrimScanClean(partition, image.uuid, c.minBlocks, scratch, read, emit);
    Record r;
    r.U8(KindScan).U32(c.blocks).U32(c.minBlocks).I64(c.sectorDelta).U32(c.failReadAt).U32(c.failEmitAt);
    r.U8(c.mutation.region).U32(c.mutation.group).U32(c.mutation.index).U8(c.mutation.flip);
    r.U8(uint8_t(result)).U32(reads).U64(readHash).U32(uint32_t(emitted.size()));
    uint64_t emittedHash = 0xcbf29ce484222325ULL;
    for (const auto& range : emitted) emittedHash = Fnv(Fnv(emittedHash, range.lba), range.sectors);
    r.U64(emittedHash);
    for (size_t i = 0; i < emitted.size() && i < MaxRecordedRanges; ++i) r.U64(emitted[i].lba).U64(emitted[i].sectors);
    w.Add(r);
}

void CaptureValidate(GoldenWriter& w, SplitMix64& rng) {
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
    const bool ok = Ext2TrimValidateGroup(image.geometry, partition, group, InodesPerGroup, descriptor.data(),
                                          disk.data(), cached.data(), bitmapBytes, plan);
    Record r;
    r.U8(KindValidate).U32(blocks).U32(group).U32(bitmapBytes).U64(partition.sectors).Bool(ok);
    r.U32(plan.freeBlocks).U32(plan.reservedCount);
    for (uint32_t i = 0; i < 4; ++i) r.U64(plan.reserved[i].lba).U64(plan.reserved[i].sectors);
    w.Add(r);
}

void CapturePayloads(GoldenWriter& w, SplitMix64& rng) {
    const TrimRange partition{2048, 1ull << 20};
    TrimRange reserved[3]{};
    const uint32_t reservedCount = uint32_t(rng.NextBelow(4));
    for (uint32_t i = 0; i < reservedCount; ++i) {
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
    const bool ok = TrimVisitPayloads(ranges.empty() ? nullptr : ranges.data(), count, partition, reserved, reservedCount,
                                      scratchBytes ? scratch.data() : nullptr, scratchBytes, identifyLimit,
                                      [&](uint16_t blocks) {
        ++submits;
        submitHash = Fnv(submitHash, blocks);
        for (uint32_t i = 0; i < uint32_t(blocks) * TrimPayloadBlockBytes && i < scratch.size(); ++i)
            submitHash = Fnv(submitHash, scratch[i]);
        return !(failSubmitAt && submits == failSubmitAt);
    });
    Record r;
    r.U8(KindPayloads).U32(count).U32(reservedCount).U32(scratchBytes).U32(identifyLimit).U32(failSubmitAt);
    for (const auto& range : ranges) r.U64(range.lba).U64(range.sectors);
    r.Bool(ok).U32(submits).U64(submitHash);
    w.Add(r);
}
// A plan whose entries span several payloads: the number of ranges and their sizes are chosen so that the
// entry count lands below, on and above multiples of the payload capacity, with and without a submit that
// fails. The record carries every input (the partition included), so it can be replayed.
void CaptureWidePayloads(GoldenWriter& w, SplitMix64& rng, int index) {
    const TrimRange partition{WidePartitionLba, WidePartitionSectors};
    const uint32_t scratchChoices[] = {512, 1024, 1536, 4096};
    const uint32_t scratchBytes = scratchChoices[rng.NextBelow(4)];
    const uint16_t identifyLimit = uint16_t(1 + rng.NextBelow(3));
    const uint32_t payloadBlocks = std::min<uint32_t>(scratchBytes / TrimPayloadBlockBytes, identifyLimit);
    const uint32_t capacity = payloadBlocks * WideEntriesPerBlock;
    // Aim at a total entry count around k * capacity + {-1, 0, 1, anything}.
    const uint32_t payloads = 1 + uint32_t(rng.NextBelow(3));
    const int64_t nudge = int64_t(rng.NextBelow(4)) - 1;
    const int64_t wanted = int64_t(payloads) * capacity + (nudge == 2 ? int64_t(rng.NextBelow(capacity)) : nudge);
    std::vector<TrimRange> ranges;
    uint64_t cursor = WidePartitionLba + rng.NextBelow(64);
    int64_t entries = 0;
    while (entries < wanted && ranges.size() < 600) {
        cursor += 1 + rng.NextBelow(16);
        // One entry covers at most TrimEntryMaxSectors; larger ranges take several.
        const uint64_t sectors = rng.NextBelow(4) == 0 ? 1 + rng.NextBelow(TrimEntryMaxSectors)
                                                  : 1 + rng.NextBelow(WideLargestRangeEntries * uint64_t(TrimEntryMaxSectors));
        ranges.push_back({cursor, sectors});
        cursor += sectors;
        entries += int64_t((sectors + TrimEntryMaxSectors - 1) / TrimEntryMaxSectors);
    }
    // Sometimes a range the device cannot take, so the failure comes after earlier payloads went out.
    if (index % 7 == 0 && !ranges.empty()) ranges.back().sectors = 0;
    const uint32_t reservedCount = uint32_t(rng.NextBelow(3));
    TrimRange reserved[3]{};
    for (uint32_t i = 0; i < reservedCount; ++i) reserved[i] = {1 + rng.NextBelow(WidePartitionLba - 1), 1 + rng.NextBelow(256)};
    const uint32_t failSubmitAt = rng.NextBelow(3) == 0 ? uint32_t(1 + rng.NextBelow(5)) : 0;
    std::vector<uint8_t> scratch(4096, 0xAA);
    uint32_t submits = 0;
    uint64_t submitHash = 0xcbf29ce484222325ULL;
    const bool ok = TrimVisitPayloads(ranges.empty() ? nullptr : ranges.data(), uint32_t(ranges.size()), partition,
                                      reserved, reservedCount, scratch.data(), scratchBytes, identifyLimit,
                                      [&](uint16_t blocks) {
        ++submits;
        submitHash = Fnv(submitHash, blocks);
        for (uint32_t i = 0; i < uint32_t(blocks) * TrimPayloadBlockBytes && i < scratch.size(); ++i)
            submitHash = Fnv(submitHash, scratch[i]);
        return !(failSubmitAt && submits == failSubmitAt);
    });
    Record r;
    r.U8(KindPayloadsWide).U64(partition.lba).U64(partition.sectors).U32(uint32_t(ranges.size())).U32(reservedCount);
    r.U32(scratchBytes).U32(identifyLimit).U32(failSubmitAt);
    for (const auto& range : ranges) r.U64(range.lba).U64(range.sectors);
    for (uint32_t i = 0; i < reservedCount; ++i) r.U64(reserved[i].lba).U64(reserved[i].sectors);
    r.Bool(ok).U32(submits).U64(submitHash);
    w.Add(r);
}
// One call of SsdTrimParseRequest on a heap copy of exactly the request's bytes (so a sanitizer sees a
// read past the end). `absent` passes a null pointer with the same length. The record holds the whole
// input and the result; the output is reset by the function, and the record shows what it left.
void CaptureParse(GoldenWriter& w, const std::string& request, bool absent) {
    std::vector<char> bytes(request.begin(), request.end());
    SsdTrimRequest out;
    out.run = true;  // sentinels: the function must reset all three
    out.minimumMiB = 0xdeadbeef;
    out.maximumMiB = 0xfeedface;
    const bool ok = SsdTrimParseRequest(absent ? nullptr : (bytes.empty() ? "" : bytes.data()), uint32_t(bytes.size()), out);
    Record r;
    r.U8(KindParse).Bool(absent).U32(uint32_t(bytes.size()));
    for (char c : request) r.U8(uint8_t(c));
    r.Bool(ok).Bool(out.run).U32(out.minimumMiB).U32(out.maximumMiB);
    w.Add(r);
}

// A request built from `valid` with a few random edits: replaced, inserted or deleted bytes.
std::string MutateRequest(const std::string& valid, SplitMix64& rng) {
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

void CaptureParseCorpus(GoldenWriter& w, SplitMix64& rng) {
    const char* fixed[] = {
        "", "\n", "run\n", "dry-run\n", "run 1\n", "run 1 2\n", "dry-run 1\n", "dry-run 5 10\n",
        "run 524288\n", "run 524289\n", "run 1 524288\n", "run 1 524289\n", "run 0\n", "run 0 0\n",
        "run 5 3\n", "run 5 5\n", "run 5 0\n", "run  1\n", "run 1  2\n", "run 1 2 3\n", "run 1 \n", "run \n",
        "run1\n", "runx\n", "run", "run 1", "dry-run", "dry-run 1 2", "r\n", "ru\n", "dry\n", "dry-ru\n",
        "run 1a\n", "run -1\n", "run 1 2a\n", "run 00000001\n", "run 4294967296\n", "RUN\n", " run\n",
        "run\r\n", "run\n\n", "run 1\n2\n", "dry-run 1 2\n", "dry-run 1 2 3\n", "dry-runs\n", "runrun\n",
        "run 99999999999999999999\n", "run 1 99999999999999999999\n", "run 524288 524288\n",
    };
    for (const char* text : fixed) CaptureParse(w, text, false);
    // A null pointer with a length: refused (a missing newline), and the empty request with a null is dry-run.
    CaptureParse(w, "run\n", true);
    CaptureParse(w, "", true);
    for (int i = 0; i < RandomParseCases; ++i) {
        const char* base = fixed[rng.NextBelow(sizeof fixed / sizeof fixed[0])];
        CaptureParse(w, MutateRequest(base, rng), false);
    }
}

// AtaTrimPayloadLimit over an identify buffer that is zero but for words 169 and 105 and, sometimes, the
// bytes around them. Sizes straddle the 512 bytes the function needs.
void CapturePayloadLimit(GoldenWriter& w, SplitMix64& rng, uint16_t support, uint16_t limit, uint32_t size, bool absent,
                         bool noise) {
    std::vector<uint8_t> identify(size, 0);
    if (noise) for (auto& b : identify) { const uint32_t draw = rng.NextU32(); b = uint8_t(draw); }
    if (size >= IdentifyBytes) {
        identify[SupportWord * 2] = uint8_t(support);
        identify[SupportWord * 2 + 1] = uint8_t(support >> 8);
        identify[LimitWord * 2] = uint8_t(limit);
        identify[LimitWord * 2 + 1] = uint8_t(limit >> 8);
    }
    const uint16_t result = AtaTrimPayloadLimit(absent ? nullptr : (identify.empty() ? reinterpret_cast<const uint8_t*>("") : identify.data()), size);
    Record r;
    r.U8(KindPayloadLimit).Bool(absent).U32(size).U32(support).U32(limit).Bool(noise);
    if (noise) for (uint8_t b : identify) r.U8(b);  // otherwise: zero but for the two words above
    r.U32(result);
    w.Add(r);
}

void CapturePayloadLimits(GoldenWriter& w, SplitMix64& rng) {
    const uint16_t supports[] = {0, 1, 0x0001, 0x0003, 0x8001, 0x4000, 0xfffe, 0xffff, 0x0100, 0x0101};
    const uint16_t limits[] = {0, 1, 2, 8, 0x00ff, 0x7fff, 0x8000, 0xfffe, 0xffff};
    const uint32_t sizes[] = {0, 1, 511, 512, 513, 1024};
    for (uint16_t support : supports)
        for (uint16_t limit : limits)
            for (uint32_t size : sizes) CapturePayloadLimit(w, rng, support, limit, size, false, false);
    for (uint32_t size : sizes) CapturePayloadLimit(w, rng, 1, 8, size, true, false);
    for (int i = 0; i < RandomPayloadLimitCases; ++i) {
        const uint16_t support = uint16_t(rng.NextBelow(2) ? rng.NextU32() : supports[rng.NextBelow(10)]);
        const uint16_t limit = uint16_t(rng.NextBelow(2) ? rng.NextU32() : limits[rng.NextBelow(9)]);
        CapturePayloadLimit(w, rng, support, limit, sizes[3 + rng.NextBelow(3)], false, true);
    }
}

// AhciPlanTrim: the plan, field by field. The function resets `out`, so a refused call leaves it zero.
void CapturePlanTrim(GoldenWriter& w, uint16_t payloadBlocks, uint16_t identifyLimit, uint64_t dma, bool dma64) {
    AhciReadPlan plan{};
    plan.commandFlags = 0xffff;  // sentinels: a refused call must leave the plan reset, not these
    plan.dmaLow = 0xdeadbeef;
    plan.fis[0] = 0xee;
    const bool ok = AhciPlanTrim(plan, payloadBlocks, identifyLimit, dma, dma64);
    Record r;
    r.U8(KindPlanTrim).U32(payloadBlocks).U32(identifyLimit).U64(dma).Bool(dma64);
    r.Bool(ok);
    for (uint8_t b : plan.fis) r.U8(b);
    r.U32(plan.commandFlags).U32(plan.prdtEntries).U32(plan.dmaLow).U32(plan.dmaHigh).U32(plan.byteCountMinusOne);
    w.Add(r);
}

void CapturePlanTrimCorpus(GoldenWriter& w, SplitMix64& rng) {
    const uint16_t blocks[] = {0, 1, 2, 8, 127, 128, 129, 0xff, 0x100, 0x101, 0xffff};
    const uint16_t limits[] = {0, 1, 2, 8, 128, 0x100, 0xffff};
    const uint64_t dmas[] = {0, 1, 2, 0x1000, 0xfffff000ull, 0xfffffffeull, 0x100000000ull, 0x100001000ull,
                             ~uint64_t(0), ~uint64_t(0) - 1, ~uint64_t(0) - 0xfff};
    for (uint16_t b : blocks)
        for (uint16_t limit : limits)
            for (uint64_t dma : dmas)
                for (bool dma64 : {false, true}) CapturePlanTrim(w, b, limit, dma, dma64);
    for (int i = 0; i < RandomPlanCases; ++i) {
        const uint16_t b = uint16_t(rng.NextBelow(3) ? 1 + rng.NextBelow(130) : rng.NextU32());
        const uint16_t limit = uint16_t(rng.NextBelow(3) ? 1 + rng.NextBelow(130) : rng.NextU32());
        uint64_t dma = rng.Next();
        switch (rng.NextBelow(3)) { case 0: dma &= 0xffffffffull; break; case 1: dma &= ~uint64_t(1); break; default: break; }
        CapturePlanTrim(w, b, limit, dma, rng.NextBelow(2) != 0);
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter w(argv[1], CorpusSeed);
    SplitMix64 rng(CorpusSeed);
    const uint32_t configs[] = {GroupBlocks + 8, 3 * GroupBlocks - 100};
    const uint32_t minimums[] = {1, 2, 3, 5, 64, GroupBlocks};
    for (uint32_t blocks : configs) {
        for (uint32_t minBlocks : minimums) CaptureScan(w, {blocks, minBlocks, 0, 0, 0, {}});
        for (int64_t delta : {-8, -1, 1, 8}) CaptureScan(w, {blocks, 1, delta, 0, 0, {}});
        for (uint32_t readAt = 1; readAt <= 12; ++readAt) CaptureScan(w, {blocks, 1, 0, readAt, 0, {}});
        for (uint32_t emitAt = 1; emitAt <= 4; ++emitAt) CaptureScan(w, {blocks, 1, 0, 0, emitAt, {}});
        CaptureScan(w, {blocks, 0, 0, 0, 0, {}});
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
            CaptureScan(w, {blocks, minBlocks, 0, failReadAt, failEmitAt, m});
        }
    }
    for (int i = 0; i < RandomValidateCases; ++i) CaptureValidate(w, rng);
    for (int i = 0; i < RandomPayloadCases; ++i) CapturePayloads(w, rng);
    SplitMix64 wideRng(WideCorpusSeed);  // separate stream: the records above stay byte for byte as captured
    for (int i = 0; i < WidePayloadCases; ++i) CaptureWidePayloads(w, wideRng, i);
    SplitMix64 requestRng(RequestCorpusSeed);  // a third stream, so the records above stay as captured
    CaptureParseCorpus(w, requestRng);
    CapturePayloadLimits(w, requestRng);
    CapturePlanTrimCorpus(w, requestRng);
    w.WriteTo(argv[2]);
    return 0;
}
