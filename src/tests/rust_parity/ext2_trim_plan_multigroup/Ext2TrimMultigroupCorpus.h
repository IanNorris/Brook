#pragma once
// Separate multigroup golden: initialized classic ext2 group metadata in memory, and complete
// read/emit traces. The original ext2_trim_plan corpus remains frozen.
#include <array>
#include <cstdlib>
#include "../ext2_trim_plan/Ext2TrimPlanCorpus.h"

namespace brook::ext2_trim_multigroup {

using namespace brook::ext2_trim_parity;
constexpr uint64_t MultiSeed = 0x657874326d756c74ULL;  // "ext2mult"
constexpr uint64_t MultiLiveSeed = 0x6d756c74696c6976ULL;  // "multiliv"
constexpr uint32_t NoGroup = UINT32_MAX;
constexpr uint32_t GroupCounts[] = {8, 17, 65, 129};
constexpr uint32_t Tails[] = {1, 8, GroupBlocks - 1, GroupBlocks};
constexpr uint64_t PartitionLba = 2048;
constexpr uint32_t SectorsPerBlock = 8;
constexpr uint32_t ScanCasePeriod = 1024;
constexpr uint32_t FullGroupValidationPeriod = 64;
constexpr uint32_t MetadataBlocks = 3; // block bitmap, inode bitmap and one table block
constexpr uint32_t ExtraAllocations = 3;
constexpr uint32_t ShortTailBound = 128;

enum class Kind : uint8_t { Scan, Validate };
struct MultiSpec {
    Kind kind = Kind::Scan;
    uint32_t groups = 8, tail = GroupBlocks;
    uint64_t seed = MultiSeed;
    uint32_t minimum = 1, failRead = 0, failEmitGroup = NoGroup;
    Mutation mutation{};
    uint32_t validateGroup = 0, bitmapBytes = BlockBytes;
    int64_t sectorDelta = 0;
    bool mutateCached = false;
};

inline Record Inputs(const MultiSpec& c) {
    Record r;
    r.U8(uint8_t(c.kind)).U32(c.groups).U32(c.tail).U64(c.seed).U32(c.minimum)
        .U32(c.failRead).U32(c.failEmitGroup).U8(c.mutation.region).U32(c.mutation.group)
        .U32(c.mutation.index).U8(c.mutation.flip).U32(c.validateGroup).U32(c.bitmapBytes)
        .I64(c.sectorDelta).Bool(c.mutateCached);
    return r;
}

struct GroupData {
    std::array<uint8_t, 32> descriptor{};
    std::array<uint8_t, BlockBytes> bitmap{};
    uint32_t bitmapBlock = 0;
    std::vector<uint32_t> allocated;
    uint32_t free = 0;
};

inline LargeExt2Geometry Geometry(const MultiSpec& c) {
    LargeExt2Geometry g{};
    if (!c.groups || c.groups > LargeExt2MaxGroups || !c.tail || c.tail > GroupBlocks) std::abort();
    if (!LargeExt2GeometryMake((c.groups - 1) * GroupBlocks + c.tail, g) || g.groups != c.groups) std::abort();
    return g;
}

// A plain group can place its metadata away from its start, so a free suffix of the preceding group
// and a free prefix of this group touch. The scan must still emit the two group-local ranges.
inline GroupData BuildGroup(const LargeExt2Geometry& geometry, uint32_t group, uint64_t seed) {
    GroupData result;
    const uint32_t begin = group * GroupBlocks;
    const uint32_t blocks = std::min(GroupBlocks, geometry.blocks - begin);
    const bool backup = LargeExt2HasBackup(group);
    const uint32_t leading = backup ? 1 + geometry.descriptorBlocks : 0;
    SplitMix64 random(seed ^ (uint64_t(group) * 0x9e3779b97f4a7c15ULL));
    // A one-block tail cannot contain all required metadata. Describe its three distinct locations
    // but mark only blocks that actually exist; the initialized descriptor must be refused.
    const uint32_t room = blocks > leading + MetadataBlocks ? blocks - leading - MetadataBlocks : 0;
    const uint32_t shift = backup ? 0 : uint32_t(random.NextBelow(std::min(room, 63u) + 1));
    result.bitmapBlock = begin + leading + shift;
    auto allocate = [&](uint32_t index) {
        if (index >= blocks) return;
        const uint8_t mask = uint8_t(1u << (index % 8));
        if (result.bitmap[index / 8] & mask) return;
        result.bitmap[index / 8] |= mask;
        result.allocated.push_back(index);
    };
    for (uint32_t i = 0; i < leading; ++i) allocate(i);
    for (uint32_t i = 0; i < MetadataBlocks; ++i) {
        const uint32_t index = leading + shift + i;
        Put(result.descriptor.data() + 4 * i, begin + index);
        allocate(index);
    }
    // Keep the first and last 64 blocks free of these extra allocations, allowing adjacent runs.
    constexpr uint32_t EdgeFree = 64;
    if (blocks > 2 * EdgeFree) {
        for (uint32_t i = 0; i < ExtraAllocations; ++i)
            allocate(EdgeFree + uint32_t(random.NextBelow(blocks - 2 * EdgeFree)));
    }
    result.free = blocks - uint32_t(result.allocated.size());
    Put(result.descriptor.data() + 12, result.free, 2);
    return result;
}

// An independent range oracle, using the fixture's allocation list rather than either scan's
// free-run calculation. It also rejects coalescing across groups or a non-block-aligned range.
inline bool SafeRange(const LargeExt2Geometry& geometry, const std::vector<GroupData>& groups,
                      TrimRange partition, TrimRange range) {
    if (!TrimRangeInside(range, partition) || (range.lba - partition.lba) % SectorsPerBlock
        || range.sectors % SectorsPerBlock) return false;
    const uint64_t first = (range.lba - partition.lba) / SectorsPerBlock;
    const uint64_t count = range.sectors / SectorsPerBlock;
    if (first >= geometry.blocks || count > geometry.blocks - first) return false;
    const uint32_t g = uint32_t(first / GroupBlocks);
    const uint32_t start = uint32_t(first % GroupBlocks);
    if (count > GroupBlocks - start || g >= groups.size()) return false;
    for (uint32_t allocated : groups[g].allocated)
        if (allocated >= start && allocated - start < count) return false;
    return true;
}

struct ReadEvent { uint64_t offset; uint32_t bytes; bool success; };
struct EmitEvent { TrimRange range; bool success; };
struct Outcome {
    Record record;
    Ext2TrimScanResult result = Ext2TrimScanResult::Invalid;
    bool safe = true;
    bool adjacent = false;
};

inline TrimRange Partition(const MultiSpec& c, const LargeExt2Geometry& geometry) {
    return {PartitionLba, uint64_t(int64_t(uint64_t(geometry.blocks) * SectorsPerBlock) + c.sectorDelta)};
}

// Build a superblock independently of the per-group mutation; its counts describe the original
// allocations, so mutating a bitmap or descriptor does not silently amend the oracle.
inline std::array<uint8_t, 1024> Superblock(const LargeExt2Geometry& geometry,
        uint32_t freeTotal, const uint8_t (&uuid)[16]) {
    std::array<uint8_t, 1024> super{};
    uint8_t* s = super.data();
    Put(s, InodesPerGroup * geometry.groups);
    Put(s + 4, geometry.blocks);
    Put(s + 12, freeTotal);
    Put(s + 24, 2); Put(s + 28, 2);
    Put(s + 32, GroupBlocks); Put(s + 36, GroupBlocks); Put(s + 40, InodesPerGroup);
    Put(s + 56, 0xef53, 2); Put(s + 58, 1, 2); Put(s + 76, 1);
    Put(s + 84, 11); Put(s + 88, 128, 2); Put(s + 96, 2); Put(s + 100, 3);
    std::memcpy(s + 104, uuid, sizeof uuid);
    return super;
}

// Each scan gets exactly one scratch struct, reused by the implementation across all groups and
// both passes. Callbacks only copy from initialized in-memory objects at the requested offsets.
template<class Impl>
Outcome RunScan(const MultiSpec& c) {
    const auto geometry = Geometry(c);
    const auto partition = Partition(c, geometry);
    std::vector<GroupData> groups;
    groups.reserve(c.groups);
    uint32_t freeTotal = 0;
    for (uint32_t g = 0; g < c.groups; ++g) {
        groups.push_back(BuildGroup(geometry, g, c.seed));
        freeTotal += groups.back().free;
    }
    const uint8_t uuid[16] = {1};
    auto super = Superblock(geometry, freeTotal, uuid);
    if (c.mutation.region == RegionSuper) super[c.mutation.index % super.size()] ^= c.mutation.flip;
    else if (c.mutation.group < groups.size()) {
        auto& target = groups[c.mutation.group];
        if (c.mutation.region == RegionDescriptor) target.descriptor[c.mutation.index % target.descriptor.size()] ^= c.mutation.flip;
        if (c.mutation.region == RegionBitmap) target.bitmap[c.mutation.index % target.bitmap.size()] ^= c.mutation.flip;
    }
    Outcome out;
    std::vector<ReadEvent> reads;
    std::vector<EmitEvent> emits;
    auto read = [&](uint64_t offset, void* destination, uint32_t bytes) {
        const uint8_t* source = nullptr;
        if (!(c.failRead && reads.size() + 1 == c.failRead)) {
            if (offset == Ext2TrimSuperblockOffset && bytes == super.size()) source = super.data();
            else if (bytes == Ext2TrimDescriptorBytes && offset >= BlockBytes
                     && (offset - BlockBytes) % Ext2TrimDescriptorBytes == 0) {
                const uint64_t g = (offset - BlockBytes) / Ext2TrimDescriptorBytes;
                if (g < groups.size()) source = groups[g].descriptor.data();
            } else if (bytes == BlockBytes && offset % BlockBytes == 0) {
                const uint64_t block = offset / BlockBytes;
                const uint64_t g = block / GroupBlocks;
                if (g < groups.size() && block == groups[g].bitmapBlock) source = groups[g].bitmap.data();
            }
        }
        reads.push_back({offset, bytes, source != nullptr});
        if (!source) return false;
        std::memcpy(destination, source, bytes);
        return true;
    };
    auto emit = [&](TrimRange range) {
        const bool safe = SafeRange(geometry, groups, partition, range);
        out.safe &= safe;
        const uint64_t group = range.lba >= partition.lba ? (range.lba - partition.lba) / SectorsPerBlock / GroupBlocks : NoGroup;
        if (!emits.empty() && safe) {
            const auto previous = emits.back().range;
            if (previous.lba >= partition.lba && previous.lba + previous.sectors == range.lba
                && (previous.lba - partition.lba) / SectorsPerBlock / GroupBlocks != group)
                out.adjacent = true;
        }
        const bool success = safe && group != c.failEmitGroup;
        emits.push_back({range, success});
        return success;
    };
    Ext2TrimScan scratch;
    std::memset(&scratch, 0xa5, sizeof scratch);
    out.result = Impl::Scan(partition, uuid, c.minimum, scratch, read, emit);
    out.record = Inputs(c);
    out.record.U8(uint8_t(out.result)).Bool(out.safe).Bool(out.adjacent).U32(uint32_t(reads.size()));
    for (const auto& event : reads) out.record.U64(event.offset).U32(event.bytes).Bool(event.success);
    out.record.U32(uint32_t(emits.size()));
    for (const auto& event : emits) out.record.U64(event.range.lba).U64(event.range.sectors).Bool(event.success);
    return out;
}

// Live validation exercises high-group geometry without traversing the whole image on each of a
// million cases. It compares all result fields including the output on refusal.
template<class Impl>
Record RunValidate(const MultiSpec& c) {
    const auto geometry = Geometry(c);
    const auto partition = Partition(c, geometry);
    auto fixture = BuildGroup(geometry, c.validateGroup, c.seed);
    auto cached = fixture.bitmap;
    if (c.mutation.region == RegionDescriptor) fixture.descriptor[c.mutation.index % fixture.descriptor.size()] ^= c.mutation.flip;
    if (c.mutation.region == RegionBitmap) {
        auto& target = c.mutateCached ? cached : fixture.bitmap;
        target[c.mutation.index % target.size()] ^= c.mutation.flip;
    }
    Ext2TrimGroup plan{};
    plan.freeBlocks = 0xdeadbeef;
    const bool ok = Impl::Validate(geometry, partition, c.validateGroup, InodesPerGroup,
        fixture.descriptor.data(), fixture.bitmap.data(), cached.data(), c.bitmapBytes, plan);
    Record r = Inputs(c);
    r.Bool(ok).U32(plan.freeBlocks).U32(plan.reservedCount);
    for (const auto& range : plan.reserved) r.U64(range.lba).U64(range.sectors);
    return r;
}

template<class Impl>
Record Run(const MultiSpec& c) {
    return c.kind == Kind::Scan ? RunScan<Impl>(c).record : RunValidate<Impl>(c);
}

// Capture every required group count and tail, then targeted faults in high plain and backup groups.
// The visitor independently checks the expected disposition of each capture case.
template<class Visit>
void ForEachGolden(Visit visit) {
    for (uint32_t groups : GroupCounts) {
        for (uint32_t tail : Tails) {
            for (uint32_t minimum : {1u, GroupBlocks}) {
                MultiSpec c;
                c.groups = groups; c.tail = tail; c.minimum = minimum;
                visit(c, tail == 1 ? Ext2TrimScanResult::Invalid : Ext2TrimScanResult::Ok);
            }
        }
        MultiSpec clean;
        clean.groups = groups;
        clean.tail = GroupBlocks - 1;
        const uint32_t high = groups - 2;
        for (uint32_t pass : {0u, 1u}) {
            for (uint32_t part : {0u, 1u}) {
                auto c = clean;
                c.failRead = 2 + 2 * high + part + 2 * groups * pass;
                visit(c, Ext2TrimScanResult::IoError);
            }
        }
        auto cancelled = clean;
        cancelled.failEmitGroup = high;
        visit(cancelled, Ext2TrimScanResult::Cancelled);
        uint32_t backup = groups - 1, plain = groups - 1;
        while (!LargeExt2HasBackup(backup)) --backup;
        while (LargeExt2HasBackup(plain)) --plain;
        for (uint32_t group : {backup, plain}) {
            auto c = clean;
            c.mutation = {RegionDescriptor, group, 12, 1};
            visit(c, Ext2TrimScanResult::Invalid);
            c.mutation = {RegionBitmap, group, 0, 1};
            visit(c, Ext2TrimScanResult::Invalid);
        }
    }
}

// Use a bounded fraction of full synthetic scans and long-group validation, with the rest of the
// exact requested budget on short, high-numbered groups. Each live case still uses multigroup
// geometry and compares a complete scan trace or every validation output, never a sampled result.
template<class Visit>
void ForEachLive(uint64_t count, Visit visit) {
    SplitMix64 random(MultiLiveSeed);
    for (uint64_t i = 0; i < count; ++i) {
        MultiSpec c;
        c.groups = GroupCounts[random.NextBelow(sizeof GroupCounts / sizeof GroupCounts[0])];
        c.seed = random.Next();
        if (i % ScanCasePeriod == 0) {
            c.tail = GroupBlocks - uint32_t(random.NextBelow(64));
            c.minimum = random.NextBelow(2) ? 1 : GroupBlocks;
            const uint32_t high = c.groups / 2 + uint32_t(random.NextBelow(c.groups - c.groups / 2));
            switch (random.NextBelow(4)) {
            case 0: break;
            case 1: c.failRead = 2 + 2 * high + uint32_t(random.NextBelow(2)) + 2 * c.groups * uint32_t(random.NextBelow(2)); break;
            case 2: c.minimum = 1; c.failEmitGroup = high; break;
            default: c.mutation = {RegionBitmap, high, uint32_t(random.NextBelow(BlockBytes)), uint8_t(1u << random.NextBelow(8))}; break;
            }
        } else {
            c.kind = Kind::Validate;
            c.tail = 1 + uint32_t(random.NextBelow(ShortTailBound));
            c.validateGroup = c.groups - 1;
            if (i % FullGroupValidationPeriod == 1)
                c.validateGroup = c.groups / 2 + uint32_t(random.NextBelow(c.groups - 1 - c.groups / 2));
            const uint32_t variation = uint32_t(random.NextBelow(8));
            if (variation == 0) c.sectorDelta = 1;
            else if (variation == 1) c.bitmapBytes = BlockBytes - 1;
            else if (variation == 2) c.mutation = {RegionDescriptor, c.validateGroup, uint32_t(random.NextBelow(32)), uint8_t(1u << random.NextBelow(8))};
            else if (variation == 3 || variation == 4) {
                const uint32_t span = c.validateGroup == c.groups - 1 ? (c.tail + 7) / 8 : BlockBytes;
                c.mutation = {RegionBitmap, c.validateGroup, uint32_t(random.NextBelow(span)), uint8_t(1u << random.NextBelow(8))};
                c.mutateCached = variation == 4;
            }
        }
        visit(c);
    }
}

} // namespace brook::ext2_trim_multigroup
