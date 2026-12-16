// Parity for the static _S5 reader: the C++ original (acpi_s5_aml.h) against the Rust port through the
// facade (src/kernel/src/rust_facade/AcpiS5Aml.h), and the facade against the golden captured from the
// C++. Compare mode runs the fixtures the C++ unit test uses, every observation of the golden corpus,
// and then BROOK_PARITY_CASES random mutations of the well-formed tables (the stress run is a million).
//
// Every call gets its own heap copy of the table with a guard byte after the lent length, so a facade
// that lends one byte too many or too few changes the result instead of going unnoticed.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "AcpiS5Corpus.h"
#include "Parity.h"
#include "rust_facade/AcpiS5Aml.h"

using namespace brook::acpi_s5_corpus;
using brook::golden::Record;
using brook::parity::Bytes;

namespace {

constexpr uint8_t GuardByte = 0xa5;
constexpr uint8_t SentinelA = 0xa5, SentinelB = 0x5a;
// The largest accepted table; the original refuses one byte more without reading.
constexpr uint32_t LargestTable = 1024 * 1024;
constexpr uint8_t NoopByte = 0xa3;
constexpr uint64_t MutationSeed = 0x6d75746174653521ULL;  // "mutate5!"
constexpr uint64_t MaximumMutations = 4;
constexpr uint64_t MutationKinds = 7;
constexpr size_t MaximumGrownBytes = 4096;

struct Case {
    bool null = false;
    Bytes aml;
    bool wantReferences = false;
    uint8_t initialA = SentinelA, initialB = SentinelB;
};

// The golden record's input part: present, size, wants-references, the output bytes' starting values,
// then the table itself.
Record InputsRecord(const Case& c) {
    Record record;
    record.Bool(!c.null).U32(uint32_t(c.aml.size())).Bool(c.wantReferences).U8(c.initialA).U8(c.initialB);
    if (!c.null)
        for (uint8_t byte : c.aml) record.U8(byte);
    return record;
}

// A table lent to one call: its own heap copy, exactly the case's bytes, with an optional guard byte
// after them. An empty table still has a non-null address (null means a missing table).
class LentBytes {
public:
    LentBytes(const Case& c, bool guard) : storage_(c.aml), null_(c.null) {
        if (guard) storage_.push_back(GuardByte);
    }
    const uint8_t* Pointer() const {
        static const uint8_t EmptyButPresent = 0;
        return null_ ? nullptr : storage_.empty() ? &EmptyButPresent : storage_.data();
    }
private:
    Bytes storage_;
    bool null_;
};

struct CppImplementation {
    static brook::AcpiS5Result Read(const uint8_t* aml, uint32_t size, uint8_t& a, uint8_t& b, uint32_t* offset, bool* references) {
        return brook::AcpiReadStaticS5(aml, size, a, b, offset, references);
    }
};
struct FacadeImplementation {
    static brook::AcpiS5Result Read(const uint8_t* aml, uint32_t size, uint8_t& a, uint8_t& b, uint32_t* offset, bool* references) {
        return brook::rust_facade::AcpiReadStaticS5(aml, size, a, b, offset, references);
    }
};

template <class Implementation>
Record RunWith(const Case& c, bool guard) {
    Record record = InputsRecord(c);
    const LentBytes lent(c, guard);
    uint8_t a = c.initialA, b = c.initialB;
    uint32_t offset = 0;
    bool references = true;
    const auto result = Implementation::Read(lent.Pointer(), uint32_t(c.aml.size()), a, b, &offset,
                                             c.wantReferences ? &references : nullptr);
    return record.U8(uint8_t(result)).U8(a).U8(b).U32(offset).Bool(c.wantReferences && references);
}

void CompareCase(brook::parity::ParityRun& run, const Case& c) {
    CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
}

// Both ways the capture asks: with the region-reference pass and without.
void CompareTable(brook::parity::ParityRun& run, const uint8_t* data, uint32_t length) {
    Case c;
    c.null = data == nullptr;
    if (data) c.aml.assign(data, data + length);
    c.wantReferences = true;
    CompareCase(run, c);
    c.wantReferences = false;
    CompareCase(run, c);
}

// One random damage to a table: bit flips, interesting opcode bytes, cuts, insertions, deletions,
// repeated chunks and swaps.
void Mutate(Bytes& table, brook::golden::SplitMix64& random) {
    static const uint8_t Interesting[] = {0x00, 0x01, 0x06, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x10, 0x11, 0x12, 0x13, 0x14,
                                          0x15, 0x2e, 0x2f, 0x5b, 0x5c, 0x5e, 0x72, 0x80, 0x81, 0x82, 0xa3, 0xff};
    if (table.empty()) {
        const uint32_t draw = random.NextU32();
        table.push_back(uint8_t(draw));
        return;
    }
    const size_t position = size_t(random.NextBelow(table.size()));
    switch (random.NextBelow(MutationKinds)) {
    case 0: table[position] ^= uint8_t(1u << random.NextBelow(8)); break;
    case 1: table[position] = Interesting[random.NextBelow(sizeof(Interesting))]; break;
    case 2: { const uint32_t draw = random.NextU32(); table[position] = uint8_t(draw); break; }
    case 3: table.resize(position); break;
    case 4: table.insert(table.begin() + long(position), Interesting[random.NextBelow(sizeof(Interesting))]); break;
    case 5: table.erase(table.begin() + long(position)); break;
    default: {
        const size_t other = size_t(random.NextBelow(table.size()));
        const uint8_t held = table[position];
        table[position] = table[other];
        table[other] = held;
        break;
    }
    }
    if (table.size() > MaximumGrownBytes) table.resize(MaximumGrownBytes);
}

void Compare(brook::parity::ParityRun& run) {
    // The unit test's own fixtures, through both implementations; the C++ answer feeds its assertions.
    RunAcpiS5Fixtures([&](const uint8_t* aml, size_t size, uint8_t& a, uint8_t& b, uint32_t* offset, bool* references) {
        Case c;
        c.null = aml == nullptr;
        if (aml) c.aml.assign(aml, aml + size);
        c.wantReferences = references != nullptr;
        c.initialA = a;
        c.initialB = b;
        CompareCase(run, c);
        return brook::AcpiReadStaticS5(aml, uint32_t(size), a, b, offset, references);
    });

    std::vector<Bytes> seeds;
    ForEachObservation([&](const uint8_t* data, uint32_t length) { CompareTable(run, data, length); },
                       [&](const Bytes& table) { seeds.push_back(table); });

    // The size limit: the largest table is read (all no-ops, so absent); one byte more is unsupported.
    for (uint32_t length : {LargestTable - 1, LargestTable, LargestTable + 1}) {
        const Bytes noops(length, NoopByte);
        CompareTable(run, noops.data(), length);
    }

    brook::golden::SplitMix64 random(MutationSeed);
    const uint64_t cases = brook::parity::CaseCount();
    uint64_t outcomes[3] = {0, 0, 0}, usedReferences = 0;
    for (uint64_t index = 0; index < cases; index++) {
        Case c;
        c.aml = seeds[size_t(random.NextBelow(seeds.size()))];
        const uint64_t mutations = 1 + random.NextBelow(MaximumMutations);
        for (uint64_t m = 0; m < mutations; m++) Mutate(c.aml, random);
        c.wantReferences = random.NextBelow(2) == 0;
        CompareCase(run, c);
        // Which way the mutations land, so a corpus that only ever fails would be noticed.
        uint8_t a = SentinelA, b = SentinelB;
        bool references = false;
        const auto result = brook::AcpiReadStaticS5(c.aml.data(), uint32_t(c.aml.size()), a, b, nullptr, c.wantReferences ? &references : nullptr);
        outcomes[size_t(result)]++;
        usedReferences += references ? 1 : 0;
    }
    std::fprintf(stderr, "acpi_s5_aml mutations: absent %llu, found %llu, unsupported %llu, region references used %llu\n",
                 (unsigned long long)outcomes[0], (unsigned long long)outcomes[1], (unsigned long long)outcomes[2],
                 (unsigned long long)usedReferences);
}

brook::parity::Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    Case c;
    c.null = !reader.Bool();
    const uint32_t size = reader.U32();
    c.wantReferences = reader.Bool();
    c.initialA = reader.U8();
    c.initialB = reader.U8();
    if (!c.null)
        for (uint32_t index = 0; index < size; index++) c.aml.push_back(reader.U8());
    return RunWith<FacadeImplementation>(c, true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"acpi_s5_aml", Compare, Replay});
}
