#pragma once
// Corpus and record encoding for strict_gpt_inventory.h, shared by the golden capture
// (src/tests/goldens/capture/strict_gpt_inventory.cpp) and, later, the parity test, so a parity
// case and a golden record are the same bytes.
//
// A case is one call. Its record is: function tag (u8), every input (byte buffers as a run-length
// list, so a mostly zero sector stays small), the outputs' starting values, the result, then the
// outputs after the call. Output structs start at a sentinel, so a failed call that wrote some
// fields is visible. Every buffer is allocated at exactly the size the C++ may read, so a sanitizer
// run of the capture or of a port finds an out-of-bounds read.
#include <cstdint>
#include <cstring>
#include <vector>

#include "GoldenWriter.h"
#include "strict_gpt_inventory.h"

namespace brook::gpt_corpus {

using Bytes = std::vector<uint8_t>;

constexpr uint64_t CorpusSeed = 0x7374726963744750ULL;  // "strictGP"
constexpr uint64_t RandomFunctions = 4;
constexpr uint64_t GoldenRandomCases = RandomFunctions * 300;
constexpr uint32_t SectorBytes = 512;
constexpr uint32_t HeaderBytes = 512;
constexpr uint32_t MbrEntryOffset = 446;
constexpr uint32_t MbrEntryBytes = 16;
constexpr uint32_t MbrEntries = 4;
// The base disk of the header and copies cases (the same size the host test uses).
constexpr uint64_t BaseSectors = 100000;
constexpr uint32_t BaseEntryCount = 4;
constexpr uint32_t BaseEntrySize = 128;
constexpr uint32_t FirstUsable = 34;
constexpr uint32_t BackupGapSectors = 34;  // lastUsable = sectors - 34
constexpr uint32_t LongEntrySize = 256;
constexpr uint8_t SentinelByte = 0x5c;
// Unfixed-checksum mutations are only taken at every Nth offset (the fixed ones cover every offset).
constexpr uint32_t UnfixedStride = 64;
constexpr uint32_t EntryTailStride = 8;
constexpr uint8_t MaxRun = 255;
// A byte count far from the declared array size (the arrays are resized to it, so it stays small).
constexpr uint32_t BigWrongBytes = 4096;
constexpr uint64_t SentinelU64 = 0x5c5c5c5c5c5c5c5cULL;
constexpr uint32_t SentinelU32 = 0x5c5c5c5cu;

// StrictLe32, StrictLe64 and StrictAllZero are internal helpers of these four; header and copies edits of
// every byte reach them, and the Rust unit tests cover them directly, so they have no cases of their own.
enum class Function : uint8_t { Crc32 = 0, ProtectiveMbr = 1, CheckHeader = 2, CheckCopies = 3 };

struct Case {
    Function function = Function::Crc32;
    Bytes a, b;            // Crc32: the data. Mbr: a. Header: a. Copies: a, b entry arrays.
    bool flag = false;     // Crc32: header mode. Header: backup.
    bool nullA = false, nullB = false;  // Mbr/Header: a is a null pointer. Copies: entry arrays null.
    uint64_t sectors = 0;  // Mbr, Header
    uint32_t sectorSize = 0, bytes = 0;  // Header sector size; Copies byte count
    StrictGptHeader headerA{}, headerB{};  // Copies
};

inline void PutLe32(Bytes& b, size_t at, uint32_t v) { for (int i = 0; i < 4; i++) b[at + i] = uint8_t(v >> (8 * i)); }
inline void PutLe64(Bytes& b, size_t at, uint64_t v) { PutLe32(b, at, uint32_t(v)); PutLe32(b, at + 4, uint32_t(v >> 32)); }

// Buffers are stored as (length, mode, data): mode 0 is the raw bytes, mode 1 is (run length u8, value) pairs;
// whichever is shorter is used, so a mostly zero sector stays small and random bytes cost one byte each.
inline golden::Record& PutBytes(golden::Record& record, const Bytes& data, bool null) {
    Bytes runs;
    for (size_t start = 0; start < data.size();) {
        size_t end = start + 1;
        while (end < data.size() && data[end] == data[start]) ++end;
        // A run is (length u8, value u8); a longer run is split at 255.
        size_t length = end - start;
        for (; length > MaxRun; length -= MaxRun) { runs.push_back(MaxRun); runs.push_back(data[start]); }
        runs.push_back(uint8_t(length));
        runs.push_back(data[start]);
        start = end;
    }
    record.Bool(null).U32(uint32_t(data.size()));
    const bool useRuns = runs.size() < data.size();
    record.U8(useRuns ? 1 : 0);
    for (uint8_t byte : useRuns ? runs : data) record.U8(byte);
    return record;
}

inline golden::Record& PutHeaderStruct(golden::Record& record, const StrictGptHeader& h) {
    record.U64(h.current).U64(h.alternate).U64(h.firstUsable).U64(h.lastUsable).U64(h.entriesLba)
        .U32(h.count).U32(h.entrySize).U32(h.entriesCrc);
    for (uint8_t byte : h.diskGuid) record.U8(byte);
    return record;
}

inline StrictGptHeader SentinelHeader() {
    StrictGptHeader h{};
    h.current = h.alternate = h.firstUsable = h.lastUsable = h.entriesLba = SentinelU64;
    h.count = h.entrySize = h.entriesCrc = SentinelU32;
    for (auto& byte : h.diskGuid) byte = SentinelByte;
    return h;
}

// The buffers a caller owns hold exactly what the Rust facade lends: a header sector of `sectorSize`
// bytes, and entry arrays of `bytes` bytes each (zero padded or cut). The C++ only reads inside them,
// and the facade lends no more, so a parity run can give every call its own exact allocation.
inline Case Normalized(Case c) {
    if (c.function == Function::CheckHeader) c.a.resize(c.sectorSize, 0);
    if (c.function == Function::CheckCopies) {
        c.a.resize(c.bytes, 0);
        c.b.resize(c.bytes, 0);
    }
    return c;
}

// The C++ implementation, behind the same four calls the Rust facade has (rust_facade/StrictGptInventory.h).
struct CppImplementation {
    static uint32_t Crc32(const uint8_t* data, uint32_t length, bool header) { return StrictCrc32(data, length, header); }
    static StrictMbrResult ProtectiveMbr(const uint8_t* mbr, uint64_t sectors) { return StrictGptProtectiveMbr(mbr, sectors); }
    static StrictGptResult CheckHeader(const uint8_t* header, uint32_t sectorSize, uint64_t sectors, bool backup, StrictGptHeader& out) {
        return StrictGptCheckHeader(header, sectorSize, sectors, backup, out);
    }
    static StrictGptResult CheckCopies(const StrictGptHeader& a, const uint8_t* ae, const StrictGptHeader& b, const uint8_t* be, uint32_t bytes) {
        return StrictGptCheckCopies(a, ae, b, be, bytes);
    }
};

// A call's buffer in its own allocation. `guard` adds one byte after it, outside the lent length, whose
// value would change the result if anything read it (a parity run; the capture uses exact allocations
// so a sanitizer sees a stray read). An empty buffer that is not null still has a non-null address,
// because the C++ tells null from empty and an empty vector's data() may be either.
class LentBytes {
public:
    LentBytes(const Bytes& source, bool null, uint8_t guardByte, bool guard)
        : storage_(source), null_(null) {
        if (guard) storage_.push_back(guardByte);
    }
    const uint8_t* Pointer() const {
        static const uint8_t EmptyButPresent = 0;
        return null_ ? nullptr : storage_.empty() ? &EmptyButPresent : storage_.data();
    }
private:
    Bytes storage_;
    bool null_;
};
constexpr uint8_t GuardByte = 0xa5;

// The record's input part: function tag, then every input of the call.
inline golden::Record InputsRecord(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function));
    switch (c.function) {
    case Function::Crc32: PutBytes(record, c.a, false).Bool(c.flag); break;
    case Function::ProtectiveMbr: PutBytes(record, c.a, c.nullA).U64(c.sectors); break;
    case Function::CheckHeader: PutBytes(record, c.a, c.nullA).U32(c.sectorSize).U64(c.sectors).Bool(c.flag); break;
    case Function::CheckCopies:
        PutHeaderStruct(record, c.headerA);
        PutHeaderStruct(record, c.headerB);
        PutBytes(record, c.a, c.nullA);
        PutBytes(record, c.b, c.nullB).U32(c.bytes);
        break;
    }
    return record;
}

template <class Implementation>
golden::Record RunWith(const Case& original, bool guard) {
    const Case c = Normalized(original);
    golden::Record record = InputsRecord(c);
    const LentBytes a(c.a, c.nullA, GuardByte, guard), b(c.b, c.nullB, GuardByte, guard);
    switch (c.function) {
    case Function::Crc32:
        return record.U32(Implementation::Crc32(a.Pointer(), uint32_t(c.a.size()), c.flag));
    case Function::ProtectiveMbr:
        return record.U8(uint8_t(Implementation::ProtectiveMbr(a.Pointer(), c.sectors)));
    case Function::CheckHeader: {
        StrictGptHeader out = SentinelHeader();
        const StrictGptResult result = Implementation::CheckHeader(a.Pointer(), c.sectorSize, c.sectors, c.flag, out);
        record.U8(uint8_t(result));
        return PutHeaderStruct(record, out);
    }
    case Function::CheckCopies:
        return record.U8(uint8_t(Implementation::CheckCopies(c.headerA, a.Pointer(), c.headerB, b.Pointer(), c.bytes)));
    }
    return record;
}

inline golden::Record Run(const Case& c) { return RunWith<CppImplementation>(c, false); }

// ---- reading a case back from a golden record (the inverse of what RunWith writes) ----

template <class Reader>
Bytes GetBytes(Reader& reader, bool& null) {
    null = reader.Bool();
    const uint32_t length = reader.U32();
    const uint8_t mode = reader.U8();
    Bytes data;
    if (mode == 0) {
        for (uint32_t i = 0; i < length; i++) data.push_back(reader.U8());
    } else {
        while (data.size() < length) {
            const uint8_t run = reader.U8();
            const uint8_t value = reader.U8();
            data.insert(data.end(), run, value);
        }
    }
    return data;
}

template <class Reader>
StrictGptHeader GetHeaderStruct(Reader& reader) {
    StrictGptHeader h{};
    h.current = reader.U64(); h.alternate = reader.U64(); h.firstUsable = reader.U64(); h.lastUsable = reader.U64();
    h.entriesLba = reader.U64();
    h.count = reader.U32(); h.entrySize = reader.U32(); h.entriesCrc = reader.U32();
    for (uint8_t& byte : h.diskGuid) byte = reader.U8();
    return h;
}

// Only the inputs are read; the recorded outputs after them are ignored.
template <class Reader>
Case DecodeCase(Reader& reader) {
    Case c;
    c.function = Function(reader.U8());
    switch (c.function) {
    case Function::Crc32: c.a = GetBytes(reader, c.nullA); c.flag = reader.Bool(); break;
    case Function::ProtectiveMbr: c.a = GetBytes(reader, c.nullA); c.sectors = reader.U64(); break;
    case Function::CheckHeader:
        c.a = GetBytes(reader, c.nullA); c.sectorSize = reader.U32(); c.sectors = reader.U64(); c.flag = reader.Bool();
        break;
    case Function::CheckCopies:
        c.headerA = GetHeaderStruct(reader); c.headerB = GetHeaderStruct(reader);
        c.a = GetBytes(reader, c.nullA); c.b = GetBytes(reader, c.nullB); c.bytes = reader.U32();
        break;
    }
    return c;
}

// ---- builders of valid inputs, which the mutations then damage ----

// A protective MBR for a disk of `sectors` (the length field saturates at 32 bits).
inline Bytes BaseMbr(uint64_t sectors) {
    Bytes mbr(SectorBytes, 0);
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    mbr[MbrEntryOffset + 4] = 0xee;
    PutLe32(mbr, MbrEntryOffset + 8, 1);
    const uint64_t length = sectors - 1 > 0xffffffffull ? 0xffffffffull : sectors - 1;
    PutLe32(mbr, MbrEntryOffset + 12, uint32_t(length));
    return mbr;
}

inline void Checksum(Bytes& header) {
    PutLe32(header, 16, 0);
    uint32_t size = uint32_t(header[12]) | uint32_t(header[13]) << 8 | uint32_t(header[14]) << 16 | uint32_t(header[15]) << 24;
    if (size > HeaderBytes) size = HeaderBytes;  // the checksum helper needs a valid length; invalid sizes keep a stale CRC
    PutLe32(header, 16, StrictCrc32(header.data(), size, true));
}

// A valid header for a disk of `sectors` with the base entry array (count, size, crc given).
inline Bytes BaseHeader(uint64_t sectors, bool backup, uint32_t count, uint32_t entrySize, uint32_t entriesCrc) {
    Bytes h(HeaderBytes, 0);
    std::memcpy(h.data(), "EFI PART", 8);
    PutLe32(h, 8, 0x00010000u);
    PutLe32(h, 12, 92);
    const uint64_t lastUsable = sectors - BackupGapSectors;
    const uint64_t blocks = (uint64_t(count) * entrySize + 511) / 512;
    PutLe64(h, 24, backup ? sectors - 1 : 1);
    PutLe64(h, 32, backup ? 1 : sectors - 1);
    PutLe64(h, 40, FirstUsable);
    PutLe64(h, 48, lastUsable);
    h[56] = 1;
    PutLe64(h, 72, backup ? sectors - 1 - blocks : 2);
    PutLe32(h, 80, count);
    PutLe32(h, 84, entrySize);
    PutLe32(h, 88, entriesCrc);
    Checksum(h);
    return h;
}

inline void PutPartition(Bytes& entries, uint32_t index, uint32_t entrySize, uint8_t type, uint8_t id, uint64_t first, uint64_t last) {
    const size_t at = size_t(index) * entrySize;
    entries[at] = type;
    entries[at + 16] = id;
    PutLe64(entries, at + 32, first);
    PutLe64(entries, at + 40, last);
}

// The base entry array: two partitions and two empty slots.
inline Bytes BaseEntries(uint32_t count, uint32_t entrySize) {
    Bytes entries(size_t(count) * entrySize, 0);
    if (count > 0) PutPartition(entries, 0, entrySize, 0xaf, 1, 2048, 4095);
    if (count > 1) PutPartition(entries, 1, entrySize, 0xaf, 2, 4096, 8191);
    return entries;
}

inline StrictGptHeader ParsedHeader(const Bytes& header, bool backup, uint64_t sectors) {
    StrictGptHeader out{};
    StrictGptCheckHeader(header.data(), 512, sectors, backup, out);
    return out;
}

// ---- value sets ----

inline const std::vector<uint64_t>& SectorSizes() {
    static const std::vector<uint64_t> v = {0, 1, 2, 3, 4, 5, 33, 34, 35, 66, 67, 68, 69, 70, 100, 1000, BaseSectors,
                                            0xffffffffull, 0x100000000ull, 0x100000001ull, ~uint64_t{0} - 1, ~uint64_t{0}};
    return v;
}
inline std::vector<uint64_t> EdgeU64(uint64_t sectors) {
    return {0, 1, 2, 3, 33, 34, 35, 36, sectors / 2, sectors - 100, sectors - 36, sectors - 35, sectors - 34, sectors - 33,
            sectors - 32, sectors - 3, sectors - 2, sectors - 1, sectors, sectors + 1, 0x7fffffffull, 0xffffffffull,
            0x100000000ull, 1ull << 63, ~uint64_t{0} - 1, ~uint64_t{0}};
}
inline const std::vector<uint32_t>& EdgeU32Values() {
    static const std::vector<uint32_t> v = {0, 1, 2, 3, 4, 8, 91, 92, 93, 127, 128, 129, 255, 256, 257, 511, 512, 513, 1023,
                                            1024, 4096, 8192, 8193, 16384, 0x10000, 0x00010000, 0x00010001, 0x7fffffffu,
                                            0x80000000u, 0xffffffffu};
    return v;
}

// Header fields that take a 64-bit or 32-bit value.
struct Field { uint32_t offset; bool wide; };
constexpr Field HeaderFields[] = {{8, false}, {12, false}, {16, false}, {20, false}, {24, true}, {32, true}, {40, true},
                                  {48, true}, {72, true}, {80, false}, {84, false}, {88, false}};

// ---- the cases ----

// Each RNG draw is its own statement (argument evaluation order is unspecified).
template <class Visit>
void CrcAndSmallCases(Visit visit, golden::SplitMix64& random, uint64_t randomCases) {
    Case c;
    c.function = Function::Crc32;
    for (uint32_t length : {0u, 1u, 2u, 3u, 4u, 8u, 15u, 16u, 17u, 19u, 20u, 21u, 24u, 91u, 92u, 93u, 128u, 511u, 512u}) {
        for (unsigned variant = 0; variant < 6; variant++) {
            c.a.assign(length, 0);
            for (uint32_t i = 0; i < length; i++) {
                const uint32_t draw = random.NextU32();
                c.a[i] = variant == 0 ? 0 : variant == 1 ? 0xff : uint8_t(draw);
            }
            for (bool header : {false, true}) { c.flag = header; visit(c); }
        }
    }
    // The classic check value, with and without header mode (bytes 16 to 19 are skipped there).
    c.a = Bytes{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    for (bool header : {false, true}) { c.flag = header; visit(c); }
    c.flag = false;
    for (uint64_t i = 0; i < randomCases; i++) {
        const uint32_t length = uint32_t(random.NextBelow(HeaderBytes + 1));
        c.a.assign(length, 0);
        for (auto& byte : c.a) { const uint32_t draw = random.NextU32(); byte = uint8_t(draw); }
        const bool header = random.NextBelow(2);
        c.flag = header;
        visit(c);
    }
}

template <class Visit>
void MbrCases(Visit visit, golden::SplitMix64& random, uint64_t randomCases) {
    Case c;
    c.function = Function::ProtectiveMbr;
    for (uint64_t sectors : SectorSizes()) {
        c.sectors = sectors;
        c.a = BaseMbr(sectors ? sectors : 1);  // the length field of a zero-sector disk is irrelevant (it is refused first)
        c.nullA = false;
        visit(c);
        c.nullA = true;
        visit(c);
        c.nullA = false;
        const Bytes base = c.a;
        const bool sweepBytes = sectors == BaseSectors || sectors == 2 || sectors == 0x100000000ull;
        for (uint32_t offset = MbrEntryOffset; sweepBytes && offset < SectorBytes; offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{0x83}, uint8_t{0xee}, uint8_t{0xff}}) {
                c.a = base;
                c.a[offset] = value;
                visit(c);
            }
        // A second protective entry, and a hybrid entry in each slot.
        for (uint32_t slot = 1; slot < MbrEntries; slot++)
            for (uint8_t type : {uint8_t{0xee}, uint8_t{0x83}, uint8_t{0x07}}) {
                c.a = base;
                c.a[MbrEntryOffset + slot * MbrEntryBytes + 4] = type;
                visit(c);
                PutLe32(c.a, MbrEntryOffset + slot * MbrEntryBytes + 8, 1);
                PutLe32(c.a, MbrEntryOffset + slot * MbrEntryBytes + 12, uint32_t(base[MbrEntryOffset + 12]) | uint32_t(base[MbrEntryOffset + 13]) << 8 | uint32_t(base[MbrEntryOffset + 14]) << 16 | uint32_t(base[MbrEntryOffset + 15]) << 24);
                visit(c);
            }
    }
    // Random entry tables: each slot gets a random type, flag, start and length (often the valid ones).
    for (uint64_t i = 0; i < randomCases; i++) {
        const uint32_t sectorPick = uint32_t(random.NextBelow(SectorSizes().size()));
        c.sectors = SectorSizes()[sectorPick];
        c.a = BaseMbr(c.sectors ? c.sectors : 1);
        const uint32_t signaturePick = uint32_t(random.NextBelow(8));
        if (signaturePick == 0) c.a[510] = 0;
        if (signaturePick == 1) c.a[511] = 0;
        for (uint32_t slot = 0; slot < MbrEntries; slot++) {
            const uint32_t typePick = uint32_t(random.NextBelow(5));
            const uint32_t flagPick = uint32_t(random.NextBelow(4));
            const uint32_t startPick = uint32_t(random.NextBelow(3));
            const uint32_t lengthPick = uint32_t(random.NextBelow(3));
            const uint32_t garbage = random.NextU32();
            const size_t at = MbrEntryOffset + slot * MbrEntryBytes;
            c.a[at + 4] = typePick == 0 ? 0 : typePick == 1 ? 0xee : typePick == 2 ? 0xee : typePick == 3 ? 0x83 : uint8_t(garbage);
            c.a[at] = flagPick == 0 ? 0x80 : 0;
            PutLe32(c.a, at + 8, startPick == 0 ? 1 : startPick == 1 ? 2 : garbage);
            const uint64_t maxLength = c.sectors > 1 ? (c.sectors - 1 > 0xffffffffull ? 0xffffffffull : c.sectors - 1) : 0;
            PutLe32(c.a, at + 12, lengthPick == 0 ? uint32_t(maxLength) : lengthPick == 1 ? uint32_t(maxLength) - 1 : garbage);
            if (typePick == 0 && flagPick == 3) c.a[at + 1] = uint8_t(garbage);
        }
        visit(c);
    }
}

// Applies one change to a copy of `base`; with `fix`, a 4-byte header checksum is recomputed after it.
template <class Visit>
void HeaderCases(Visit visit, golden::SplitMix64& random, uint64_t randomCases) {
    Case c;
    c.function = Function::CheckHeader;
    c.sectorSize = SectorBytes;
    for (uint64_t sectors : SectorSizes()) {
        c.sectors = sectors;
        for (bool backup : {false, true}) {
            c.flag = backup;
            const uint64_t built = sectors < 68 ? 68 : sectors;  // the base layout needs room; smaller disks reuse it
            const Bytes base = BaseHeader(built, backup, BaseEntryCount, BaseEntrySize, 0x12345678u);
            c.nullA = false;
            c.a = base;
            visit(c);
            c.nullA = true;
            visit(c);
            c.nullA = false;
            for (uint32_t size : {0u, 1u, 511u, 512u, 513u, 4096u, 65536u}) { c.sectorSize = size; visit(c); }
            c.sectorSize = SectorBytes;
            if (sectors != BaseSectors && sectors != 68) continue;  // the sweeps below use two disk sizes
            for (uint32_t offset = 0; offset < HeaderBytes; offset++) {
                if (sectors != BaseSectors && offset > 100) break;  // the second disk size only repeats the fields
                for (uint8_t value : {uint8_t{0xff}, uint8_t(base[offset] ^ 1)})
                    for (bool fix : {true, false}) {
                        if (!fix && offset % UnfixedStride) continue;
                        c.a = base;
                        c.a[offset] = value;
                        if (fix) Checksum(c.a);
                        visit(c);
                    }
            }
            for (const Field& field : HeaderFields)
                for (uint64_t value : field.wide ? EdgeU64(built) : std::vector<uint64_t>(EdgeU32Values().begin(), EdgeU32Values().end())) {
                    c.a = base;
                    if (field.wide) PutLe64(c.a, field.offset, value); else PutLe32(c.a, field.offset, uint32_t(value));
                    Checksum(c.a);
                    visit(c);
                }
            // Entry array geometry: counts and sizes around the 128 entry / 1 MiB / power of two limits.
            for (uint32_t count : {1u, 2u, 127u, 128u, 129u, 1024u})
                for (uint32_t entrySize : {127u, 128u, 192u, 256u, 4096u, 8192u, 16384u})
                    for (bool nearEnd : {false, true}) {
                        c.a = BaseHeader(built, backup, count, entrySize, 0);
                        if (nearEnd) {
                            // Put the array's first block as late as the layout allows, and one block later.
                            const uint64_t blocks = (uint64_t(count) * entrySize + 511) / 512;
                            const uint64_t latest = backup ? built - 1 - blocks : FirstUsable - blocks;
                            PutLe64(c.a, 72, latest);
                            Checksum(c.a);
                            visit(c);
                            PutLe64(c.a, 72, latest + 1);
                            Checksum(c.a);
                        }
                        visit(c);
                    }
        }
    }
    // Random: several field edits at once, checksum usually repaired so deeper checks are reached.
    for (uint64_t i = 0; i < randomCases; i++) {
        const uint32_t pick = uint32_t(random.NextBelow(SectorSizes().size()));
        c.sectors = SectorSizes()[pick] < 68 ? BaseSectors : SectorSizes()[pick];
        c.flag = random.NextBelow(2);
        c.a = BaseHeader(c.sectors, c.flag, BaseEntryCount, BaseEntrySize, 0x12345678u);
        const uint32_t edits = 1 + uint32_t(random.NextBelow(3));
        for (uint32_t e = 0; e < edits; e++) {
            const uint32_t fieldPick = uint32_t(random.NextBelow(sizeof(HeaderFields) / sizeof(HeaderFields[0])));
            const Field field = HeaderFields[fieldPick];
            const auto values = EdgeU64(c.sectors);
            const uint32_t valuePick = uint32_t(random.NextBelow(values.size()));
            const uint32_t draw = random.NextU32();
            const uint64_t value = random.NextBelow(4) == 0 ? uint64_t(draw) : values[valuePick];
            if (field.wide) PutLe64(c.a, field.offset, value); else PutLe32(c.a, field.offset, uint32_t(value));
        }
        const bool fix = random.NextBelow(10) != 0;
        if (fix) Checksum(c.a);
        c.sectorSize = SectorBytes;
        visit(c);
    }
}

template <class Visit>
void CopiesCases(Visit visit, golden::SplitMix64& random, uint64_t randomCases) {
    Case c;
    c.function = Function::CheckCopies;
    for (uint32_t entrySize : {BaseEntrySize, LongEntrySize}) {
        const uint32_t bytes = BaseEntryCount * entrySize;
        const Bytes entries = BaseEntries(BaseEntryCount, entrySize);
        const uint32_t crc = StrictCrc32(entries.data(), bytes);
        const Bytes primary = BaseHeader(BaseSectors, false, BaseEntryCount, entrySize, crc);
        const Bytes backup = BaseHeader(BaseSectors, true, BaseEntryCount, entrySize, crc);
        const StrictGptHeader headerA = ParsedHeader(primary, false, BaseSectors);
        const StrictGptHeader headerB = ParsedHeader(backup, true, BaseSectors);
        c.headerA = headerA; c.headerB = headerB; c.a = entries; c.b = entries; c.bytes = bytes;
        auto fresh = [&] { c.headerA = headerA; c.headerB = headerB; c.a = entries; c.b = entries; c.bytes = bytes; c.nullA = c.nullB = false; };
        auto fixCrc = [&] {
            // Make both headers carry the checksum of the (possibly damaged) arrays.
            c.headerA.entriesCrc = StrictCrc32(c.a.data(), uint32_t(c.a.size()));
            c.headerB.entriesCrc = StrictCrc32(c.b.data(), uint32_t(c.b.size()));
        };
        visit(c);
        c.nullA = true; visit(c); c.nullA = false;
        c.nullB = true; visit(c); c.nullB = false;
        for (uint32_t b : {0u, 1u, bytes - 1, bytes + 1, bytes * 2, BigWrongBytes}) { c.bytes = b; visit(c); }
        c.bytes = bytes;
        // Header field edits, on A, on B, and with matching edits on both.
        for (int target = 0; target < 3; target++) {
            for (uint64_t value : EdgeU64(BaseSectors)) {
                for (int field = 0; field < 4; field++) {
                    fresh();
                    for (StrictGptHeader* h : {&c.headerA, &c.headerB}) {
                        if ((h == &c.headerA && target == 1) || (h == &c.headerB && target == 0)) continue;
                        if (field == 0) h->firstUsable = value;
                        else if (field == 1) h->lastUsable = value;
                        else if (field == 2) h->count = uint32_t(value);
                        else h->entrySize = uint32_t(value);
                    }
                    visit(c);
                }
            }
            for (uint32_t crcValue : {0u, 1u, crc ^ 1u, 0xffffffffu}) {
                fresh();
                if (target != 1) c.headerA.entriesCrc = crcValue;
                if (target != 0) c.headerB.entriesCrc = crcValue;
                visit(c);
            }
            for (uint32_t g = 0; g < 16; g++) {
                fresh();
                if (target != 1) c.headerA.diskGuid[g] ^= 0x01;
                if (target != 0) c.headerB.diskGuid[g] ^= 0x80;
                visit(c);
            }
            // Array byte edits at every offset: the checksum is repaired (so deeper checks run), and at a stride left stale.
            for (uint32_t offset = 0; offset < bytes; offset++)
                for (uint8_t value : {uint8_t{0}, uint8_t{0xff}}) {
                    // Every byte of the first 48 bytes of each entry (type, unique id, first, last), a stride after that.
                    if (offset % entrySize >= 48 && offset % EntryTailStride) continue;
                    if (target != 2 && offset % 4) continue;  // single-copy edits at a stride: they only need to differ
                    for (bool fix : {true, false}) {
                        if (!fix && offset % UnfixedStride) continue;
                        fresh();
                        if (target != 1) c.a[offset] = value;
                        if (target != 0) c.b[offset] = value;
                        if (fix) fixCrc();
                        visit(c);
                    }
                }
        }
        // Partition shapes: overlap, containment, duplicate unique ids, bounds, reversed, empty types.
        struct Shape { uint8_t typeA, idA, typeB, idB; uint64_t firstA, lastA, firstB, lastB; };
        const Shape shapes[] = {
            {0xaf, 1, 0xaf, 2, 2048, 4095, 4096, 8191},  // adjacent
            {0xaf, 1, 0xaf, 2, 2048, 4096, 4096, 8191},  // overlap by one
            {0xaf, 1, 0xaf, 2, 2048, 8191, 4096, 5000},  // containment
            {0xaf, 1, 0xaf, 2, 4096, 8191, 2048, 4095},  // out of order, disjoint
            {0xaf, 1, 0xaf, 1, 2048, 4095, 4096, 8191},  // duplicate unique id
            {0xaf, 0, 0xaf, 2, 2048, 4095, 4096, 8191},  // empty unique id
            {0xaf, 1, 0xaf, 2, 33, 4095, 4096, 8191},    // first below firstUsable
            {0xaf, 1, 0xaf, 2, 34, 4095, 4096, 8191},    // first at firstUsable
            {0xaf, 1, 0xaf, 2, 2048, 4095, 4096, BaseSectors - 34},  // last at lastUsable
            {0xaf, 1, 0xaf, 2, 2048, 4095, 4096, BaseSectors - 33},  // last above lastUsable
            {0xaf, 1, 0xaf, 2, 4095, 2048, 4096, 8191},  // first above last
            {0xaf, 1, 0xaf, 2, 2048, 2048, 4096, 4096},  // single-sector partitions
            {0, 1, 0xaf, 2, 2048, 4095, 4096, 8191},     // first entry unused (type guid zero)
            {0xaf, 1, 0, 0, 2048, 4095, 0, 0},           // second entry unused
        };
        for (const Shape& s : shapes)
            for (int mode = 0; mode < 3; mode++) {
                fresh();
                for (Bytes* arr : {&c.a, &c.b}) {
                    arr->assign(bytes, 0);
                    if (s.typeA) PutPartition(*arr, 0, entrySize, s.typeA, s.idA, s.firstA, s.lastA);
                    if (s.typeB) PutPartition(*arr, 1, entrySize, s.typeB, s.idB, s.firstB, s.lastB);
                }
                if (mode == 1) c.b[0] ^= 1;  // arrays differ
                if (mode != 1) {
                    c.headerA.entriesCrc = StrictCrc32(c.a.data(), bytes);
                    c.headerB.entriesCrc = c.headerA.entriesCrc;
                }
                if (mode == 2 && entrySize > BaseEntrySize) { c.a[BaseEntrySize + 5] = 1; c.b = c.a; c.headerA.entriesCrc = c.headerB.entriesCrc = StrictCrc32(c.a.data(), bytes); }
                visit(c);
            }
        // Random: several byte edits in the arrays (kept equal on both copies most of the time), checksum repaired.
        const uint64_t sizeCases = randomCases / 2 + (entrySize == BaseEntrySize && randomCases % 2 != 0);
        for (uint64_t i = 0; i < sizeCases; i++) {
            fresh();
            const uint32_t edits = 1 + uint32_t(random.NextBelow(4));
            const bool same = random.NextBelow(5) != 0;
            for (uint32_t e = 0; e < edits; e++) {
                const uint32_t offset = uint32_t(random.NextBelow(bytes));
                const uint32_t draw = random.NextU32();
                const uint32_t pick = uint32_t(random.NextBelow(3));
                const uint8_t value = pick == 0 ? 0 : pick == 1 ? uint8_t(draw) : uint8_t(c.a[offset] + 1);
                c.a[offset] = value;
                if (same) c.b[offset] = value;
            }
            const bool fix = random.NextBelow(8) != 0;
            if (fix) fixCrc();
            visit(c);
        }
    }
}

template <class Visit>
void ForEachCase(uint64_t randomCases, Visit visit) {
    golden::SplitMix64 random(CorpusSeed);
    const auto casesForFunction = [&](uint64_t index) {
        return randomCases / RandomFunctions + (index < randomCases % RandomFunctions);
    };
    CrcAndSmallCases(visit, random, casesForFunction(0));
    MbrCases(visit, random, casesForFunction(1));
    HeaderCases(visit, random, casesForFunction(2));
    CopiesCases(visit, random, casesForFunction(3));
}

}  // namespace brook::gpt_corpus
