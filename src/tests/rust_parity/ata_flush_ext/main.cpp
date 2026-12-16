// Parity for the FLUSH CACHE EXT capability check: the C++ original (ahci_write_plan.h) against the Rust
// port through the facade (src/kernel/src/rust_facade/AtaFlushCapability.h), and the facade against the
// golden captured from the C++. Compare mode runs every case of the golden corpus, then
// BROOK_PARITY_CASES random identify buffers (the stress run is a million).
//
// Every call gets its own heap copy of the buffer with a guard byte after the lent length, so a facade
// that lends one byte too many or too few changes the result instead of going unnoticed.
#include <cstdint>
#include <cstdio>

#include "AtaFlushExtCorpus.h"
#include "Parity.h"
#include "rust_facade/AtaFlushCapability.h"

using namespace brook::ata_flush_corpus;
using brook::golden::Record;

namespace {

constexpr uint64_t RandomSeed = 0x666c757368726e64ULL;  // "flushrnd"
constexpr uint32_t LargestRandomBytes = 1100;
constexpr uint32_t PassingTopBits = 0x6000;

struct FacadeImplementation {
    static bool Supports(const uint8_t* identify, uint32_t bytes) {
        return brook::rust_facade::AtaSupportsFlushExt(identify, bytes);
    }
};

void CompareCase(brook::parity::ParityRun& run, const Case& c) {
    CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) { CompareCase(run, c); });

    // Random buffers of random lengths around the 512 bytes, with word 83 often one of the passing patterns.
    brook::golden::SplitMix64 random(RandomSeed);
    const uint64_t cases = brook::parity::CaseCount();
    uint64_t supported = 0;
    for (uint64_t index = 0; index < cases; index++) {
        Case c;
        c.kind = KindLiteral;
        c.null = random.NextBelow(32) == 0;
        c.bytes = uint32_t(random.NextBelow(LargestRandomBytes));
        if (random.NextBelow(2) == 0) c.bytes = IdentifyBytes - 1 + uint32_t(random.NextBelow(3));
        c.literal.resize(c.bytes);
        for (auto& byte : c.literal) { const uint32_t draw = random.NextU32(); byte = uint8_t(draw); }
        if (c.bytes > FlushWordOffset + 1 && random.NextBelow(2) == 0) {
            const uint32_t top = random.NextBelow(2) == 0 ? PassingTopBits : uint32_t(random.NextBelow(8)) << 13;
            c.literal[FlushWordOffset + 1] = uint8_t((c.literal[FlushWordOffset + 1] & 0x1f) | (top >> 8));
        }
        CompareCase(run, c);
        supported += Run(c).Bytes().back() != 0;
    }
    std::fprintf(stderr, "ata_flush_ext random cases: %llu of %llu supported\n", (unsigned long long)supported,
                 (unsigned long long)cases);
}

brook::parity::Record Replay(const brook::parity::Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    return RunWith<FacadeImplementation>(DecodeCase(reader), true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ata_flush_ext", Compare, Replay});
}
