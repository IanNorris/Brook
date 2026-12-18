#pragma once
// Corpus and record layout for the large ext2 geometry helpers (src/kernel/src/large_ext2_geometry.h),
// shared by the golden capture (src/tests/goldens/capture/large_ext2_geometry.cpp) and the parity test
// (main.cpp), so a parity case and a golden record are the same bytes.
#include <array>
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "large_ext2_geometry.h"

namespace brook::large_ext2_geometry_parity {

constexpr uint64_t CorpusSeed = 0x6c6578743267656fULL;  // "lext2geo"
// Random cases per helper in the golden; parity runs BROOK_PARITY_CASES random cases per helper.
constexpr uint64_t GoldenRandomCasesPerHelper = 1200;

constexpr uint32_t SuperblockBytes = 1024;
constexpr uint32_t DescriptorBytes = 32;
constexpr uint32_t UuidBytes = 16;
constexpr uint32_t BlockBytes = 4096;
constexpr uint32_t BlocksPerGroup = 32768;
constexpr uint32_t InodeBytes = 128;
constexpr uint32_t InodesPerGroupStep = 32;
constexpr uint32_t MaxInodesPerGroup = 32768;

enum class Helper : uint8_t {
    GeometryMake = 0,
    HasBackup = 1,
    GroupBounds = 2,
    ClassifyHeader = 3,
    GroupDescriptorValid = 4,
};

// A buffer the caller lends: absent (null pointer) or exactly `bytes`, which has `size` bytes.
struct Lent {
    bool present = true;
    uint32_t size = 0;
    std::vector<uint8_t> bytes;
};

struct Case {
    Helper helper = Helper::GeometryMake;
    uint32_t blocks = 0;          // GeometryMake
    uint32_t group = 0;           // HasBackup, GroupBounds, GroupDescriptorValid
    LargeExt2Geometry geometry{}; // GroupBounds, GroupDescriptorValid
    uint32_t inodesPerGroup = 0;  // GroupDescriptorValid
    uint64_t expectedBytes = 0;   // ClassifyHeader
    Lent first;                   // ClassifyHeader: superblock; GroupDescriptorValid: descriptor
    Lent uuid;                    // ClassifyHeader: expected uuid, always 16 bytes when present
};

// What a helper returns, with the parts a caller may read. Each helper uses only its own fields.
struct Outcome {
    bool ok = false;               // GeometryMake, HasBackup, GroupBounds, GroupDescriptorValid
    LargeExt2Geometry geometry{};  // GeometryMake, ClassifyHeader
    uint64_t first = 0;            // GroupBounds (meaningful only when ok)
    uint64_t end = 0;              // GroupBounds (meaningful only when ok)
    uint8_t state = 0;             // ClassifyHeader: 0 Invalid, 1 NeedsCheck, 2 Clean
};

// Present, size, then the bytes (absent buffers carry no bytes).
inline void LentRecord(golden::Record& record, const Lent& lent) {
    record.Bool(lent.present).U32(lent.size);
    if (lent.present) {
        for (uint8_t byte : lent.bytes) record.U8(byte);
    }
}

// Sets a lent buffer's size and keeps its bytes the same length, so a present buffer always holds
// exactly `size` bytes, as the header reads them.
inline void Resize(Lent& lent, uint32_t size) {
    lent.size = size;
    lent.bytes.resize(size, 0);
}

inline void PutGeometry(golden::Record& record, const LargeExt2Geometry& geometry) {
    record.U32(geometry.blocks).U32(geometry.groups).U32(geometry.descriptorBytes).U32(geometry.descriptorBlocks);
}

// Record = helper, then the helper's inputs. Parity reports the inputs of a failing case with this.
inline golden::Record InputsRecord(const Case& input) {
    golden::Record record;
    record.U8(static_cast<uint8_t>(input.helper));
    switch (input.helper) {
    case Helper::GeometryMake:
        record.U32(input.blocks);
        break;
    case Helper::HasBackup:
        record.U32(input.group);
        break;
    case Helper::GroupBounds:
        PutGeometry(record, input.geometry);
        record.U32(input.group);
        break;
    case Helper::ClassifyHeader:
        LentRecord(record, input.first);
        record.U64(input.expectedBytes);
        LentRecord(record, input.uuid);
        break;
    case Helper::GroupDescriptorValid:
        PutGeometry(record, input.geometry);
        record.U32(input.group).U32(input.inodesPerGroup);
        LentRecord(record, input.first);
        break;
    }
    return record;
}

// Appends the helper's outcome. Bounds are written as zero when the call fails: the header leaves
// them unspecified on failure, so only success is observable.
inline void AppendOutcome(golden::Record& record, Helper helper, const Outcome& outcome) {
    switch (helper) {
    case Helper::GeometryMake:
        record.Bool(outcome.ok);
        PutGeometry(record, outcome.geometry);
        break;
    case Helper::HasBackup:
        record.Bool(outcome.ok);
        break;
    case Helper::GroupBounds:
        record.Bool(outcome.ok);
        record.U64(outcome.ok ? outcome.first : 0).U64(outcome.ok ? outcome.end : 0);
        break;
    case Helper::ClassifyHeader:
        record.U8(outcome.state);
        PutGeometry(record, outcome.geometry);
        break;
    case Helper::GroupDescriptorValid:
        record.Bool(outcome.ok);
        break;
    }
}

inline golden::Record CaseRecord(const Case& input, const Outcome& outcome) {
    golden::Record record = InputsRecord(input);
    AppendOutcome(record, input.helper, outcome);
    return record;
}

// The C++ original, the only place the golden and the parity test call the header.
inline Outcome CppOutcome(const Case& input) {
    Outcome outcome;
    switch (input.helper) {
    case Helper::GeometryMake: {
        brook::LargeExt2Geometry geometry{};
        outcome.ok = brook::LargeExt2GeometryMake(input.blocks, geometry);
        outcome.geometry = geometry;
        break;
    }
    case Helper::HasBackup:
        outcome.ok = brook::LargeExt2HasBackup(input.group);
        break;
    case Helper::GroupBounds: {
        uint64_t first = 0, end = 0;
        outcome.ok = brook::LargeExt2GroupBounds(input.geometry, input.group, first, end);
        outcome.first = first;
        outcome.end = end;
        break;
    }
    case Helper::ClassifyHeader: {
        brook::LargeExt2Geometry geometry{};
        const auto state = brook::LargeExt2ClassifyHeader(
            input.first.present ? input.first.bytes.data() : nullptr, input.first.size, input.expectedBytes,
            input.uuid.present ? input.uuid.bytes.data() : nullptr, geometry);
        outcome.state = static_cast<uint8_t>(state);
        outcome.geometry = geometry;
        break;
    }
    case Helper::GroupDescriptorValid:
        outcome.ok = brook::LargeExt2GroupDescriptorValid(
            input.geometry, input.group, input.inodesPerGroup,
            input.first.present ? input.first.bytes.data() : nullptr, input.first.size);
        break;
    }
    return outcome;
}

// Geometry of a block count, computed here independently of the header (the corpus must not depend
// on the code under test for its inputs).
inline LargeExt2Geometry GeometryFor(uint32_t blocks) {
    LargeExt2Geometry geometry{};
    if (blocks == 0) return geometry;
    const uint64_t groups = (uint64_t(blocks) + BlocksPerGroup - 1) / BlocksPerGroup;
    const uint64_t bytes = groups * DescriptorBytes;
    geometry.blocks = blocks;
    geometry.groups = static_cast<uint32_t>(groups);
    geometry.descriptorBytes = static_cast<uint32_t>(bytes);
    geometry.descriptorBlocks = static_cast<uint32_t>((bytes + BlockBytes - 1) / BlockBytes);
    return geometry;
}

inline void PutU16(std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
    bytes[offset] = uint8_t(value);
    bytes[offset + 1] = uint8_t(value >> 8);
}

inline void PutU32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
    PutU16(bytes, offset, value & 0xffffu);
    PutU16(bytes, offset + 2, value >> 16);
}

// A superblock that passes every check in LargeExt2ClassifyHeader for these geometry values.
inline std::vector<uint8_t> ValidSuperblock(uint32_t blocks, uint32_t inodesPerGroup,
                                            const std::array<uint8_t, UuidBytes>& uuid) {
    const uint64_t groups = GeometryFor(blocks).groups;
    std::vector<uint8_t> sb(SuperblockBytes, 0);
    PutU32(sb, 0, static_cast<uint32_t>(uint64_t(inodesPerGroup) * groups));
    PutU32(sb, 4, blocks);
    PutU32(sb, 20, 0);
    PutU32(sb, 24, 2);
    PutU32(sb, 28, 2);
    PutU32(sb, 32, BlocksPerGroup);
    PutU32(sb, 36, BlocksPerGroup);
    PutU32(sb, 40, inodesPerGroup);
    PutU16(sb, 56, 0xef53);
    PutU16(sb, 58, 1);
    PutU16(sb, 60, 1);
    PutU32(sb, 76, 1);
    PutU32(sb, 84, 11);
    PutU16(sb, 88, InodeBytes);
    PutU32(sb, 96, 2);
    PutU32(sb, 100, 3);
    for (size_t i = 0; i < UuidBytes; i++) sb[104 + i] = uuid[i];
    return sb;
}

// Superblock fields the header reads, and their widths (16-bit: 56, 58, 88, 90, 206; others 32-bit).
constexpr uint32_t MutableSuperblockOffsets[] = {0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 56, 58, 72, 76, 84, 88, 90, 92, 96, 100, 206};

inline bool SixteenBitField(uint32_t offset) {
    return offset == 56 || offset == 58 || offset == 88 || offset == 90 || offset == 206;
}

inline void Lend(Lent& lent, std::vector<uint8_t> bytes) {
    lent.present = true;
    lent.size = static_cast<uint32_t>(bytes.size());
    lent.bytes = std::move(bytes);
}

// Texts of the boundary values the header branches on, for each helper.
template <class Visit>
void ForEachEdgeCase(Visit visit) {
    const uint32_t edgeBlocks[] = {0, 1, 2, 32767, 32768, 32769, 65536, 131071, 131072, 131073,
                                   134217727, 134217728, 134217729, 0xffffffffu};
    for (uint32_t blocks : edgeBlocks) {
        Case input;
        input.helper = Helper::GeometryMake;
        input.blocks = blocks;
        visit(input);
    }
    const uint32_t edgeGroups[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 25, 27, 49, 81, 125, 243, 625, 2187,
                                   4095, 4096, 4097, 6561, 0x7fffffffu, 0xffffffffu};
    for (uint32_t group : edgeGroups) {
        Case input;
        input.helper = Helper::HasBackup;
        input.group = group;
        visit(input);
    }
    // Lent buffers: absent, empty and present, for both buffer helpers, with the other arguments valid.
    const uint32_t validBlocks = 4 * BlocksPerGroup;
    std::array<uint8_t, UuidBytes> uuid{};
    for (uint32_t i = 0; i < UuidBytes; i++) uuid[i] = uint8_t(i + 1);
    const std::vector<uint8_t> validSb = ValidSuperblock(validBlocks, BlocksPerGroup / 2, uuid);
    for (int variant = 0; variant < 4; variant++) {
        Case input;
        input.helper = Helper::ClassifyHeader;
        Lend(input.first, validSb);
        input.expectedBytes = uint64_t(validBlocks) * BlockBytes;
        input.uuid.present = true;
        input.uuid.size = UuidBytes;
        input.uuid.bytes.assign(uuid.begin(), uuid.end());
        if (variant == 1) input.first.present = false;
        if (variant == 2) input.uuid.present = false;
        if (variant == 3) Resize(input.first, 0);
        visit(input);
    }
    for (int variant = 0; variant < 2; variant++) {
        Case input;
        input.helper = Helper::GroupDescriptorValid;
        input.geometry = GeometryFor(validBlocks);
        input.group = 1;
        input.inodesPerGroup = BlocksPerGroup / 2;
        Lend(input.first, std::vector<uint8_t>(DescriptorBytes, 0));
        if (variant == 1) input.first.present = false;
        visit(input);
    }
    const uint32_t boundBlocks[] = {1, 32767, 32768, 32769, 65536, 134217728};
    for (uint32_t blocks : boundBlocks) {
        const LargeExt2Geometry geometry = GeometryFor(blocks);
        const uint32_t groups[] = {0, 1, geometry.groups - 1, geometry.groups, 0xffffffffu};
        for (uint32_t group : groups) {
            Case input;
            input.helper = Helper::GroupBounds;
            input.geometry = geometry;
            input.group = group;
            visit(input);
        }
    }
}

// Random cases of every helper, drawn from the seed. Each RNG draw is its own statement.
template <class Visit>
void ForEachRandomCase(golden::SplitMix64& random, uint64_t casesPerHelper, Visit visit) {
    for (uint64_t index = 0; index < casesPerHelper; index++) {
        Case input;
        input.helper = Helper::GeometryMake;
        input.blocks = random.NextBelow(4) == 0 ? random.NextU32() : uint32_t(random.NextBelow(6 * BlocksPerGroup) + 1);
        visit(input);
    }
    for (uint64_t index = 0; index < casesPerHelper; index++) {
        Case input;
        input.helper = Helper::HasBackup;
        input.group = random.NextBelow(4) == 0 ? random.NextU32() : uint32_t(random.NextBelow(5000));
        visit(input);
    }
    for (uint64_t index = 0; index < casesPerHelper; index++) {
        Case input;
        input.helper = Helper::GroupBounds;
        const uint32_t blocks = uint32_t(random.NextBelow(6 * BlocksPerGroup) + 1);
        input.geometry = GeometryFor(blocks);
        if (random.NextBelow(8) == 0) input.geometry.groups = random.NextU32();
        const uint64_t spread = random.NextBelow(input.geometry.groups + 2);
        input.group = uint32_t(spread);
        visit(input);
    }
    for (uint64_t index = 0; index < casesPerHelper; index++) {
        Case input;
        input.helper = Helper::ClassifyHeader;
        const uint32_t blocks = random.NextBelow(8) == 0 ? random.NextU32() : uint32_t(random.NextBelow(5 * BlocksPerGroup) + 1);
        const uint32_t inodesPerGroup = uint32_t(InodesPerGroupStep * (random.NextBelow(MaxInodesPerGroup / InodesPerGroupStep) + 1));
        std::array<uint8_t, UuidBytes> uuid{};
        for (uint32_t i = 0; i < UuidBytes; i++) uuid[i] = uint8_t(random.NextU32());
        std::vector<uint8_t> sb = ValidSuperblock(blocks, inodesPerGroup, uuid);
        // Mostly clean; otherwise the state word the header classifies on, including bits it does not know.
        const uint16_t states[] = {1, 1, 1, 0, 2, 3, 4, 0x8001};
        PutU16(sb, 58, states[random.NextBelow(sizeof states / sizeof states[0])]);
        if (random.NextBelow(4) == 0) {
            const uint32_t offset = MutableSuperblockOffsets[random.NextBelow(sizeof MutableSuperblockOffsets / sizeof MutableSuperblockOffsets[0])];
            const uint32_t value = random.NextBelow(2) == 0 ? uint32_t(random.NextBelow(3)) : random.NextU32();
            if (SixteenBitField(offset)) PutU16(sb, offset, value & 0xffffu); else PutU32(sb, offset, value);
        }
        Lend(input.first, sb);
        if (random.NextBelow(16) == 0) Resize(input.first, uint32_t(random.NextBelow(3)) * SuperblockBytes + SuperblockBytes - 1);
        input.expectedBytes = random.NextBelow(4) == 0 ? random.NextU32() : uint64_t(blocks) * BlockBytes;
        input.uuid.present = random.NextBelow(16) != 0;
        input.uuid.size = UuidBytes;
        input.uuid.bytes.assign(uuid.begin(), uuid.end());
        if (random.NextBelow(4) == 0) input.uuid.bytes[random.NextBelow(UuidBytes)] = uint8_t(random.NextU32());
        visit(input);
    }
    for (uint64_t index = 0; index < casesPerHelper; index++) {
        Case input;
        input.helper = Helper::GroupDescriptorValid;
        const uint32_t blocks = uint32_t(random.NextBelow(6 * BlocksPerGroup) + 1);
        input.geometry = GeometryFor(blocks);
        input.group = uint32_t(random.NextBelow(input.geometry.groups + 1));
        input.inodesPerGroup = uint32_t(InodesPerGroupStep * random.NextBelow(MaxInodesPerGroup / InodesPerGroupStep + 1));
        if (random.NextBelow(8) == 0) input.inodesPerGroup = uint32_t(random.NextBelow(3 * MaxInodesPerGroup));
        std::vector<uint8_t> descriptor(DescriptorBytes, 0);
        const uint64_t begin = uint64_t(input.group) * BlocksPerGroup;
        for (size_t offset = 0; offset < 12; offset += 4) PutU32(descriptor, offset, uint32_t(begin + random.NextBelow(BlocksPerGroup)));
        PutU16(descriptor, 12, uint32_t(random.NextBelow(BlocksPerGroup + 1)));
        PutU16(descriptor, 14, uint32_t(random.NextBelow(MaxInodesPerGroup + 1)));
        PutU16(descriptor, 16, uint32_t(random.NextBelow(MaxInodesPerGroup + 1)));
        Lend(input.first, descriptor);
        if (random.NextBelow(8) == 0) Resize(input.first, uint32_t(random.NextBelow(2)) * DescriptorBytes);
        if (random.NextBelow(16) == 0) input.first.present = false;
        visit(input);
    }
}

}  // namespace brook::large_ext2_geometry_parity
