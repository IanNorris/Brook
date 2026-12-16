#pragma once
// Corpus and record encoding for AtaSupportsFlushExt (ahci_write_plan.h), shared by the golden capture
// (src/tests/goldens/capture/ata_flush_ext.cpp) and the parity test, so a parity case and a golden
// record are the same bytes.
//
// A case is one call on an identify buffer. Its record is: present (bool), the declared byte count (u32),
// the buffer (kind 0: a fill byte plus an optional word 83, kind 1: the literal bytes), then the result.
// Every buffer is allocated at exactly the declared size, so a sanitizer run finds an out-of-bounds read.
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "ahci_write_plan.h"

namespace brook::ata_flush_corpus {

using Bytes = std::vector<uint8_t>;

constexpr uint64_t CorpusSeed = 0x666c757368657874ULL;  // "flushext"
constexpr uint32_t IdentifyBytes = 512;
constexpr uint32_t FlushWord = 83;                       // the word AtaSupportsFlushExt reads
constexpr uint32_t FlushWordOffset = FlushWord * 2;
constexpr unsigned LiteralCases = 200;
// A generated buffer is `fill` everywhere, and word 83 is `word` when the buffer reaches it.
constexpr uint8_t KindGenerated = 0, KindLiteral = 1;

struct Case {
    bool null = false;
    uint32_t bytes = 0;            // the declared count; the buffer holds exactly this many
    uint8_t kind = KindGenerated;
    uint8_t fill = 0;
    bool hasWord = false;
    uint16_t word = 0;
    Bytes literal;
};

inline Bytes Materialize(const Case& c) {
    if (c.kind == KindLiteral) return c.literal;
    Bytes data(c.bytes, c.fill);
    if (c.hasWord && data.size() >= FlushWordOffset + 2) {
        data[FlushWordOffset] = uint8_t(c.word);
        data[FlushWordOffset + 1] = uint8_t(c.word >> 8);
    }
    return data;
}

inline golden::Record InputsRecord(const Case& c) {
    golden::Record record;
    record.Bool(!c.null).U32(c.bytes).U8(c.kind);
    if (c.kind == KindLiteral) {
        for (uint8_t byte : c.literal) record.U8(byte);
    } else {
        record.U8(c.fill).Bool(c.hasWord).U8(uint8_t(c.word)).U8(uint8_t(c.word >> 8));
    }
    return record;
}

template <class Reader>
Case DecodeCase(Reader& reader) {
    Case c;
    c.null = !reader.Bool();
    c.bytes = reader.U32();
    c.kind = reader.U8();
    if (c.kind == KindLiteral) {
        for (uint32_t i = 0; i < c.bytes; i++) c.literal.push_back(reader.U8());
    } else {
        c.fill = reader.U8();
        c.hasWord = reader.Bool();
        const uint32_t low = reader.U8();
        const uint32_t high = reader.U8();
        c.word = uint16_t(low | high << 8);
    }
    return c;
}

// A buffer lent to one call: its own heap copy of exactly the case's bytes, with an optional guard byte
// after them. An empty buffer still has a non-null address; null means a null pointer.
class LentBytes {
public:
    LentBytes(const Case& c, uint8_t guardByte, bool guard) : storage_(Materialize(c)), null_(c.null) {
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

struct CppImplementation {
    static bool Supports(const uint8_t* identify, uint32_t bytes) { return AtaSupportsFlushExt(identify, bytes); }
};

template <class Implementation>
golden::Record RunWith(const Case& c, bool guard) {
    golden::Record record = InputsRecord(c);
    const LentBytes lent(c, GuardByte, guard);
    return record.Bool(Implementation::Supports(lent.Pointer(), c.bytes));
}

inline golden::Record Run(const Case& c) { return RunWith<CppImplementation>(c, false); }

template <class Visit>
void ForEachCase(Visit visit) {
    Case c;
    // Every value of word 83 in a full identify sector, over a zero fill: the 0xe000 mask and 0x6000 pattern.
    c.bytes = IdentifyBytes;
    c.hasWord = true;
    for (uint32_t word = 0; word <= 0xffff; word++) { c.word = uint16_t(word); visit(c); }
    // Other fills, so a stray read of a neighbouring word would show, for a sample of word values.
    for (uint8_t fill : {uint8_t{0xff}, uint8_t{0xa5}, uint8_t{0x60}})
        for (uint32_t word : {0x0000u, 0x2000u, 0x4000u, 0x6000u, 0x6001u, 0x7fffu, 0x8000u, 0xa000u, 0xc000u, 0xe000u, 0xffffu, 0x5fffu, 0x1fffu}) {
            c.fill = fill; c.word = uint16_t(word); visit(c);
        }
    // Lengths around the 512 bytes the function requires, with a passing word.
    c = Case{};
    c.hasWord = true;
    c.word = 0x6000;
    for (uint32_t bytes : {0u, 1u, 2u, 167u, 168u, 169u, 255u, 256u, 510u, 511u, 512u, 513u, 514u, 1023u, 1024u, 4096u}) {
        c.bytes = bytes; visit(c);
        c.word = 0x0000; visit(c); c.word = 0x6000;
        c.fill = 0xff; visit(c); c.fill = 0;
    }
    // A null pointer, with and without a plausible count.
    c = Case{};
    c.null = true;
    for (uint32_t bytes : {0u, 512u, 4096u}) { c.bytes = bytes; visit(c); }
    // Literal random sectors (word 83 in the top-three-bits patterns), 512 bytes each.
    golden::SplitMix64 random(CorpusSeed);
    for (unsigned i = 0; i < LiteralCases; i++) {
        c = Case{};
        c.kind = KindLiteral;
        c.bytes = IdentifyBytes;
        c.literal.assign(IdentifyBytes, 0);
        for (auto& byte : c.literal) { const uint32_t draw = random.NextU32(); byte = uint8_t(draw); }
        // Force word 83 to each top-three-bits value in turn, keeping its random low bits.
        const uint32_t top = (i % 8) << 13;
        const uint32_t existing = uint32_t(c.literal[FlushWordOffset + 1]) << 8 | c.literal[FlushWordOffset];
        const uint32_t word = (existing & 0x1fffu) | top;
        c.literal[FlushWordOffset] = uint8_t(word);
        c.literal[FlushWordOffset + 1] = uint8_t(word >> 8);
        visit(c);
    }
}

}  // namespace brook::ata_flush_corpus
