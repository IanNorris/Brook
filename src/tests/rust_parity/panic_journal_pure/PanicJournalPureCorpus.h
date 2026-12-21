#pragma once
// Corpus and record encoding for the pure part of panic_journal.h (PanicJournalWritable and the four
// little-endian field accessors, task #119), shared by the golden capture
// (src/tests/goldens/capture/panic_journal_pure.cpp) and the parity test, so a parity case and a golden
// record are the same bytes. The Io-driven functions (Inspect, ReadRanked, ReadLatest, Write) are task
// #124 and are not here.
//
// A case is one call. Its record is: function tag (u8), every input, the starting value of every
// output, then the result and the outputs after the call.
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "panic_journal.h"

namespace brook::panic_journal_corpus {

using Bytes = std::vector<uint8_t>;

constexpr uint64_t CorpusSeed = 0x70616e6a726e6c31ULL;  // "panjrnl1"
constexpr uint64_t LiveCorpusSeed = 0x70616e6a726e6c32ULL;  // "panjrnl2"
constexpr unsigned RandomCasesPerFunction = 3000;
constexpr unsigned FlagCombinations = 8;
constexpr unsigned FunctionCount = 5;
constexpr uint8_t SentinelByte = 0xa5;
constexpr uint8_t GuardByte = 0x3c;
constexpr uint8_t FailedMarker = 0xee;
constexpr uint32_t Word32Bytes = 4;
constexpr uint32_t Word64Bytes = 8;
// Sequence numbers worth telling apart: equal and ordered pairs, and the exhausted value.
constexpr uint64_t Sequences[] = {1, 2, ~uint64_t(0)};

enum class Function : uint8_t { Writable = 0, Put32, Put64, Get32, Get64 };

struct Case {
    Function function = Function::Writable;
    PanicJournalRecord first, second;  // Writable: the two slots (only the flags and the sequence count)
    uint64_t value = 0;                // Put32 (low 32 bits), Put64
    Bytes bytes;                       // Get32 (4 bytes), Get64 (8 bytes)
};

inline golden::Record& PutBytes(golden::Record& record, const Bytes& data) {
    record.U32(uint32_t(data.size()));
    for (uint8_t byte : data) record.U8(byte);
    return record;
}

inline golden::Record& PutSlot(golden::Record& record, const PanicJournalRecord& slot) {
    return record.Bool(slot.valid).Bool(slot.blank).Bool(slot.recognized).U64(slot.sequence);
}

inline golden::Record InputsRecord(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function));
    switch (c.function) {
    case Function::Writable: PutSlot(record, c.first); PutSlot(record, c.second); break;
    case Function::Put32: record.U32(uint32_t(c.value)); break;
    case Function::Put64: record.U64(c.value); break;
    case Function::Get32: case Function::Get64: PutBytes(record, c.bytes); break;
    }
    return record;
}

// The C++ original, called the way the Implementation interface of RunWith wants. The C++ writers cannot
// fail; the facade's bool is true for every valid call.
struct CppImplementation {
    static bool Writable(const PanicJournalRecord& a, const PanicJournalRecord& b) { return PanicJournalWritable(a, b); }
    static bool Put32(uint8_t* out, uint32_t value) { PanicJournalPut32(out, value); return true; }
    static bool Put64(uint8_t* out, uint64_t value) { PanicJournalPut64(out, value); return true; }
    static uint32_t Get32(const uint8_t* in) { return PanicJournalGet32(in); }
    static uint64_t Get64(const uint8_t* in) { return PanicJournalGet64(in); }
};

// One call through `Implementation`, recorded. Every buffer is its own heap copy of exactly the lent
// size; with `guard` one more byte follows it, so a caller that lends too much reads, or writes over, a
// value the case did not contain. A writer's buffer starts at a sentinel; a refused call or an overrun
// of the guard adds a marker byte the golden never has.
template <class Implementation>
golden::Record RunWith(const Case& c, bool guard) {
    golden::Record record = InputsRecord(c);
    switch (c.function) {
    case Function::Writable: return record.Bool(Implementation::Writable(c.first, c.second));
    case Function::Put32: case Function::Put64: {
        const uint32_t size = c.function == Function::Put32 ? Word32Bytes : Word64Bytes;
        Bytes out(size + (guard ? 1 : 0), SentinelByte);
        if (guard) out[size] = GuardByte;
        const bool wrote = c.function == Function::Put32 ? Implementation::Put32(out.data(), uint32_t(c.value))
                                                         : Implementation::Put64(out.data(), c.value);
        const bool intact = !guard || out[size] == GuardByte;
        PutBytes(record, Bytes(out.begin(), out.begin() + size));
        if (!wrote || !intact) record.U8(FailedMarker);
        return record;
    }
    case Function::Get32: case Function::Get64: {
        Bytes lent = c.bytes;
        if (guard) lent.push_back(GuardByte);
        return c.function == Function::Get32 ? record.U32(Implementation::Get32(lent.data()))
                                             : record.U64(Implementation::Get64(lent.data()));
    }
    }
    return record;
}

template <class Reader>
Bytes ReadBytes(Reader& reader) {
    const uint32_t length = reader.U32();
    Bytes data;
    for (uint32_t i = 0; i < length; i++) data.push_back(reader.U8());
    return data;
}

template <class Reader>
PanicJournalRecord ReadSlot(Reader& reader) {
    PanicJournalRecord slot;
    slot.valid = reader.U8() != 0;
    slot.blank = reader.U8() != 0;
    slot.recognized = reader.U8() != 0;
    slot.sequence = reader.U64();
    return slot;
}

template <class Reader>
Case DecodeCase(Reader& reader) {
    Case c;
    c.function = Function(reader.U8());
    switch (c.function) {
    case Function::Writable: c.first = ReadSlot(reader); c.second = ReadSlot(reader); break;
    case Function::Put32: c.value = reader.U32(); break;
    case Function::Put64: c.value = reader.U64(); break;
    case Function::Get32: case Function::Get64: c.bytes = ReadBytes(reader); break;
    }
    return c;
}

// The golden capture: every function, run on the C++ with exact-size buffers.
inline golden::Record Run(const Case& c) { return RunWith<CppImplementation>(c, false); }

// ---- the corpus ----

inline PanicJournalRecord Slot(unsigned flags, uint64_t sequence) {
    PanicJournalRecord slot;
    slot.valid = flags & 1u;
    slot.blank = flags & 2u;
    slot.recognized = flags & 4u;
    slot.sequence = sequence;
    return slot;
}

inline Case WordCase(Function function, uint32_t low, uint64_t wide) {
    Case c;
    c.function = function;
    switch (function) {
    case Function::Put32: c.value = low; break;
    case Function::Put64: c.value = wide; break;
    case Function::Get32:
        for (unsigned byte = 0; byte < Word32Bytes; byte++) c.bytes.push_back(uint8_t(low >> (8 * byte)));
        break;
    case Function::Get64:
        for (unsigned byte = 0; byte < Word64Bytes; byte++) c.bytes.push_back(uint8_t(wide >> (8 * byte)));
        break;
    case Function::Writable: break;
    }
    return c;
}

template <class Visit>
void ForEachCase(Visit visit) {
    // Writable: every pair of slots over every flag combination and each sequence (576 cases).
    for (unsigned a = 0; a < FlagCombinations; a++)
        for (uint64_t sequenceA : Sequences)
            for (unsigned b = 0; b < FlagCombinations; b++)
                for (uint64_t sequenceB : Sequences) {
                    Case c;
                    c.function = Function::Writable;
                    c.first = Slot(a, sequenceA);
                    c.second = Slot(b, sequenceB);
                    visit(c);
                }

    golden::SplitMix64 rng(CorpusSeed);
    for (unsigned i = 0; i < RandomCasesPerFunction + sizeof golden::EdgeU32 / sizeof golden::EdgeU32[0]; i++) {
        const bool edge = i < sizeof golden::EdgeU32 / sizeof golden::EdgeU32[0];
        const uint32_t low = edge ? golden::EdgeU32[i] : rng.NextU32();
        const uint32_t high = edge ? golden::EdgeU32[i] : rng.NextU32();
        const uint64_t wide = (uint64_t(high) << 32) | low;
        for (Function function : {Function::Put32, Function::Put64, Function::Get32, Function::Get64})
            visit(WordCase(function, low, wide));
    }
}

// Live variations rotate through the five functions to spend exactly count comparisons even
// for a partial final rotation. Writable cases mix independent and equal sequences.
template <class Visit>
void ForEachLiveCase(uint64_t count, Visit visit) {
    golden::SplitMix64 rng(LiveCorpusSeed);
    for (uint64_t i = 0; i < count; i++) {
        const Function function = Function(i % FunctionCount);
        if (function == Function::Writable) {
            const unsigned firstFlags = unsigned(rng.NextBelow(FlagCombinations));
            const unsigned secondFlags = unsigned(rng.NextBelow(FlagCombinations));
            const uint64_t firstSequence = rng.Next();
            const uint64_t secondSequence = rng.NextBelow(2) == 0 ? firstSequence : rng.Next();
            Case c;
            c.function = function;
            c.first = Slot(firstFlags, firstSequence);
            c.second = Slot(secondFlags, secondSequence);
            visit(c);
        } else {
            const uint32_t low = rng.NextU32();
            const uint32_t high = rng.NextU32();
            visit(WordCase(function, low, (uint64_t(high) << 32) | low));
        }
    }
}

}  // namespace brook::panic_journal_corpus
