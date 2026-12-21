#pragma once
// Corpus for VolumeProbe. Cases identify a frozen fixture (or a synthetic head
// from the original host tests), a readable length and byte edits. The record
// stores every field of VolumeIdentity without pointers, padding or host ABI.
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "GoldenWriter.h"
#include "VolumeProbeFixtureHeads.h"
#include "volume_probe.h"

namespace brook::volume_probe_corpus {

constexpr uint64_t CorpusSeed = 0x564f4c50524f4245ULL;
constexpr uint64_t GoldenRandomCases = 2048;
constexpr uint32_t RealFixtureCount = 11;
enum Seed : uint32_t {
    Fat12Image, Fat16Image, Fat32Image, Fat32NoLabelImage, Fat32FourKImage, Ext2Image,
    Ext3Image, Ext4Image, SwapImage, NtfsImage, BitLockerImage,
    Blank, Brkvol, Luks, BitLocker, ExFat, MasterBootRecord, ExtWritePolicy, SeedCount
};
static_assert(Blank == RealFixtureCount);

struct Edit {
    uint32_t offset;
    uint8_t value;
};

struct Case {
    uint32_t seed;
    uint32_t bytes;
    bool nullHead;
    std::vector<Edit> edits;
};

inline void Put16(Head& head, uint32_t offset, uint16_t value) {
    head[offset] = uint8_t(value);
    head[offset + 1] = uint8_t(value >> 8);
}

inline void Put32(Head& head, uint32_t offset, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) head[offset + i] = uint8_t(value >> (8 * i));
}

inline const std::array<Head, SeedCount>& Seeds() {
    static const auto seeds = [] {
        std::array<Head, SeedCount> result{};
        const auto fixtures = RealFixtureHeads();
        for (unsigned i = 0; i < fixtures.size(); ++i) result[i] = fixtures[i];
        std::memcpy(result[Brkvol].data(), "BRKVOL1\0", 8);
        std::memcpy(result[Luks].data(), "LUKS\xba\xbe", 6);
        std::memcpy(result[BitLocker].data() + 3, "-FVE-FS-", 8);
        std::memcpy(result[ExFat].data() + 3, "EXFAT   ", 8);
        result[MasterBootRecord][0] = 0x33;
        result[MasterBootRecord][1] = 0xc0;
        result[MasterBootRecord][510] = 0x55;
        result[MasterBootRecord][511] = 0xaa;
        result[MasterBootRecord][446 + 4] = 0x0c;
        Head& ext = result[ExtWritePolicy];
        Put16(ext, 1024 + 56, 0xef53);
        Put16(ext, 1024 + 58, 1);
        Put32(ext, 1024 + 76, 1);
        Put32(ext, 1024 + 96, 2);
        Put32(ext, 1024 + 100, 3);
        return result;
    }();
    return seeds;
}

inline Head Apply(const Case& input) {
    Head head = Seeds()[input.seed];
    for (const Edit& edit : input.edits) head[edit.offset] = edit.value;
    return head;
}

inline golden::Record Inputs(const Case& input) {
    golden::Record record;
    record.U32(input.seed).U32(input.bytes).Bool(input.nullHead).U32(uint32_t(input.edits.size()));
    for (const Edit& edit : input.edits) record.U32(edit.offset).U8(edit.value);
    return record;
}

inline void OptionalString(golden::Record& record, const char* text) {
    record.Bool(text != nullptr);
    if (text) {
        const auto length = uint32_t(std::strlen(text));
        record.U32(length);
        for (uint32_t i = 0; i < length; ++i) record.U8(uint8_t(text[i]));
    }
}

inline golden::Record OutcomeRecord(const Case& input, const VolumeIdentity& identity) {
    golden::Record record = Inputs(input);
    record.U8(static_cast<uint8_t>(identity.fs));
    for (char byte : identity.label) record.U8(uint8_t(byte));
    for (char byte : identity.uuid) record.U8(uint8_t(byte));
    OptionalString(record, identity.unsupported);
    record.U64(identity.fatRootSector).U32(identity.fatRootBytes);
    record.Bool(identity.brookBoot).Bool(identity.multiboot);
    OptionalString(record, identity.writeBlocked);
    return record;
}

inline VolumeIdentity Probe(const Case& input) {
    const Head head = Apply(input);
    // The original receives precisely the declared readable length for each
    // truncated input; guard against accidentally relying on the rest of head.
    const std::vector<uint8_t> bytes(head.begin(), head.begin() + input.bytes);
    return VolumeProbe(input.nullHead ? nullptr : bytes.data(), input.bytes);
}

constexpr uint32_t RelevantOffsets[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 50, 51, 53,
    64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 80, 81, 100, 101, 102, 103,
    510, 511, 1024 + 56, 1024 + 57, 1024 + 58, 1024 + 59, 1024 + 76, 1024 + 79,
    1024 + 92, 1024 + 95, 1024 + 96, 1024 + 99, 1024 + 100, 1024 + 103,
    1024 + 104, 1024 + 119, 1024 + 120, 1024 + 135, 4086, 4095
};

inline void AddText(Case& input, uint32_t offset, const char* text, unsigned count) {
    for (unsigned i = 0; i < count; ++i) input.edits.push_back({offset + i, uint8_t(text[i])});
}

template <class Visit>
void ForEachFixedCase(Visit visit) {
    constexpr uint32_t lengths[] = {0, 1024, 2047, 2048, 4095, 4096};
    constexpr uint8_t values[] = {0, 1, 0xff};
    for (uint32_t seed = 0; seed < SeedCount; ++seed) {
        for (uint32_t length : lengths) visit(Case{seed, length, false, {}});
        for (uint32_t offset : RelevantOffsets)
            for (uint8_t value : values) visit(Case{seed, HeadBytes, false, {{offset, value}}});
    }
    visit(Case{Blank, 0, true, {}});
    visit(Case{NtfsImage, HeadBytes, true, {}});
    // Exact write-policy and signature precedence cases. Each signature is
    // present in isolation above and in a head with lower-priority signatures.
    visit(Case{ExtWritePolicy, HeadBytes, false, {{1024 + 58, 0}}});
    visit(Case{ExtWritePolicy, HeadBytes, false, {{1024 + 58, 3}}});
    visit(Case{ExtWritePolicy, HeadBytes, false, {{1024 + 101, 4}}});
    Case extFat{Fat32Image, HeadBytes, false, {{1024 + 56, 0x53}, {1024 + 57, 0xef}}};
    visit(extFat);
    AddText(extFat, 4086, "SWAP-SPACE", 10);
    visit(extFat);
    Case exFatSwap = extFat;
    AddText(exFatSwap, 3, "EXFAT   ", 8);
    visit(exFatSwap);
    Case ntfsSwap = extFat;
    AddText(ntfsSwap, 3, "NTFS    ", 8);
    visit(ntfsSwap);
    Case bitLockerSwap = extFat;
    AddText(bitLockerSwap, 3, "-FVE-FS-", 8);
    visit(bitLockerSwap);
}

template <class Visit>
void ForEachRandomCase(uint64_t count, uint64_t seed, Visit visit) {
    golden::SplitMix64 random(seed);
    for (uint64_t i = 0; i < count; ++i) {
        const auto fixture = uint32_t(random.NextBelow(SeedCount));
        const auto cut = uint32_t(random.NextBelow(HeadBytes + 1));
        const bool truncated = random.NextBelow(4) == 0;
        Case input{fixture, truncated ? cut : HeadBytes, false, {}};
        const auto editCount = 1 + unsigned(random.NextBelow(4));
        for (unsigned j = 0; j < editCount; ++j) {
            const auto offsetIndex = random.NextBelow(std::size(RelevantOffsets));
            const auto anywhere = uint32_t(random.NextBelow(HeadBytes));
            const bool targeted = random.NextBelow(4) != 0;
            const auto value = uint8_t(random.NextU32());
            input.edits.push_back({targeted ? RelevantOffsets[offsetIndex] : anywhere, value});
        }
        visit(input);
    }
}

} // namespace brook::volume_probe_corpus
