#pragma once
// Corpus and record layout for Ext2ParseBounded (src/kernel/src/ext2_options.h), shared by the
// golden capture (src/tests/goldens/capture/ext2_options.cpp) and the parity test (main.cpp), so
// a parity case and a golden record are the same bytes.
#include <cstdint>
#include <initializer_list>
#include <string>

#include "GoldenWriter.h"

namespace brook::ext2_options_parity {

constexpr uint64_t CorpusSeed = 0x6578743261726773ULL;  // "ext2args"
// Random cases in the golden; parity runs BROOK_PARITY_CASES instead.
constexpr uint64_t GoldenRandomCases = 8000;
// Random texts are up to this long: past the five-digit limit, with room for a newline.
constexpr uint64_t RandomTextMaximumBytes = 9;

struct ParseInputs {
    std::string text;  // the bytes lent to the parser; no terminating NUL is part of them
    uint32_t low;
    uint32_t high;
    uint32_t fallback;
};

// Record = text length, the text bytes, low, high, fallback, then the result.
inline golden::Record InputsRecord(const ParseInputs& inputs) {
    golden::Record record;
    record.U32(static_cast<uint32_t>(inputs.text.size()));
    for (char byte : inputs.text) record.U8(static_cast<uint8_t>(byte));
    return record.U32(inputs.low).U32(inputs.high).U32(inputs.fallback);
}

inline golden::Record OutcomeRecord(const ParseInputs& inputs, uint32_t result) {
    return InputsRecord(inputs).U32(result);
}

// Texts around every rule: the trailing newline, the five-digit limit, non-digits (including
// bytes above 0x7f, which are negative as a signed char), leading zeros, and u32 overflow.
inline const std::initializer_list<const char*>& EdgeTexts() {
    static const std::initializer_list<const char*> texts = {
        "", "\n", "\n\n", "0", "1", "2", "16", "17", "16\n", "16\n\n", "\n16", "8\n", "250", "1000\n",
        "10000", "10001", "65536", "65537", "99999", "99999\n", "100000", "123456", "4294967295",
        "00000", "00016", "000016", " 1", "1 ", "1 6", "-1", "+1", "1a", "a1", "0x10", "1\r\n", "\r",
        "/", ":", "\x7f", "\x80", "1\x80", "\xff\n"};
    return texts;
}

// The four call sites in ext2_vfs.cpp, then empty, inverted and full ranges.
struct Range {
    uint32_t low;
    uint32_t high;
    uint32_t fallback;
};
constexpr Range EdgeRanges[] = {
    {0, 16, 0}, {1, 65536, 64}, {0, 2, 2}, {250, 10000, 1000},
    {0, 0, 7}, {5, 3, 9}, {0, 0xffffffffu, 0xffffffffu}, {99999, 99999, 1}, {100000, 0xffffffffu, 5}};

// Bytes for random texts: mostly digits, some newlines and spaces, the rest anything.
inline char RandomTextByte(golden::SplitMix64& random) {
    constexpr uint64_t KindBound = 16;
    constexpr uint64_t DigitKinds = 12;
    constexpr uint64_t NewlineKind = 12;
    constexpr uint64_t SpaceKind = 13;
    const uint64_t kind = random.NextBelow(KindBound);
    if (kind < DigitKinds) {
        const uint64_t digit = random.NextBelow(10);
        return static_cast<char>('0' + digit);
    }
    if (kind == NewlineKind) return '\n';
    if (kind == SpaceKind) return ' ';
    const uint64_t byte = random.NextBelow(256);
    return static_cast<char>(byte);
}

// Every edge text against every edge range, then `randomCases` random draws. Each RNG draw is
// its own statement (argument evaluation order is unspecified).
template <class Visit>
void ForEachCase(uint64_t randomCases, Visit visit) {
    for (const char* text : EdgeTexts()) {
        for (const Range& range : EdgeRanges) visit(ParseInputs{text, range.low, range.high, range.fallback});
    }
    golden::SplitMix64 random(CorpusSeed);
    for (uint64_t index = 0; index < randomCases; index++) {
        const uint64_t length = random.NextBelow(RandomTextMaximumBytes + 1);
        std::string text;
        for (uint64_t position = 0; position < length; position++) text.push_back(RandomTextByte(random));
        // Bounds mostly inside the five-digit range, sometimes anywhere.
        const uint32_t first = random.NextBelow(4) == 0 ? random.NextU32() : uint32_t(random.NextBelow(100000));
        const uint32_t second = random.NextBelow(4) == 0 ? random.NextU32() : uint32_t(random.NextBelow(100000));
        const uint32_t fallback = random.NextU32();
        visit(ParseInputs{text, first < second ? first : second, first < second ? second : first, fallback});
    }
}

}  // namespace brook::ext2_options_parity
