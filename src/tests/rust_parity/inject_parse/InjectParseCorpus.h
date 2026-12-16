#pragma once
// Corpus and record encoding for inject_parse.h, shared by the golden capture
// (src/tests/goldens/capture/inject_parse.cpp) and the parity test (main.cpp here), so a parity case and a
// golden record are the same bytes.
//
// A case is one call on one NUL-terminated string. Its record is: function tag (u8), the string
// (u32 length, then its bytes), then the return value and the outputs after the call (Encode below).
// Outputs start at a sentinel, so a call that writes an output and then fails (InjectParseRel writes
// dx before it checks the rest) is visible in the record.
#include <cstdint>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "inject_parse.h"

namespace brook::inject_corpus {

constexpr uint64_t CorpusSeed = 0x696e6a6563743031ULL;  // "inject01"
constexpr unsigned RandomCasesPerFunction = 3000;
// Random strings are at most this long: long enough to hold two numbers, a separator and some trailer.
constexpr unsigned RandomMaxLength = 24;
// Characters random strings draw from: digits, signs, separators, the button words' letters, bytes
// that the parser must treat as non-digits (including the neighbours of '0' and '9', and bytes >= 0x80).
constexpr char RandomAlphabet[] = "0123456789 +-dwnuopx\t/:\x7f\x80\xff";
constexpr int32_t IntSentinel = 0x5a5a5a5a;
constexpr uint8_t ButtonSentinel = 0xee;
// Random draws pick a valid-looking part with this probability (in percent) before mutating it.
constexpr unsigned ValidShapePercent = 60;
// The length bound the Rust port puts on these C strings: 255 bytes, a whole debug command line
// (BrookRustInjectParseMaximumTextBytes; the parity test checks that the two agree). Long-text cases
// sit around it.
constexpr size_t TextBoundBytes = 255;
// Long-text lengths, as offsets from TextBoundBytes: just inside, at, just past, and about twice it.
constexpr long LongTextOffsets[] = {-1, 0, 1, 2, long(TextBoundBytes)};

enum class Function : uint8_t { ParseInt = 0, ParseRel = 1, ParseButton = 2 };

struct Case {
    Function function = Function::ParseInt;
    std::string text;
    bool downStart = false;  // starting value of the `down` output of ParseButton
};

// What a call leaves in its out-parameters. Every case starts them at the sentinels (and `down`
// at the case's downStart), so a call that writes an output and then fails shows in the record.
struct Outputs {
    int32_t first = IntSentinel;   // ParseInt's value, ParseRel's dx
    int32_t second = IntSentinel;  // ParseRel's dy
    uint8_t button = ButtonSentinel;
    bool down = false;
};

inline Outputs StartingOutputs(const Case& c) {
    Outputs outputs;
    outputs.down = c.downStart;
    return outputs;
}

// One call: its return value (ParseInt's bytes consumed; 0 or 1 for the bool functions) and the
// out-parameters after it.
struct Outcome {
    uint32_t result = 0;
    Outputs outputs;
};

// Calls the C++ original on `text`, which holds c.text NUL-terminated (the parity test passes a
// guarded copy; the capture passes c.text.c_str()).
inline Outcome CallOriginal(const Case& c, const char* text) {
    Outcome outcome;
    outcome.outputs = StartingOutputs(c);
    Outputs& out = outcome.outputs;
    switch (c.function) {
    case Function::ParseInt: outcome.result = uint32_t(InjectParseInt(text, &out.first)); break;
    case Function::ParseRel: outcome.result = InjectParseRel(text, &out.first, &out.second); break;
    case Function::ParseButton: outcome.result = InjectParseButton(text, &out.button, &out.down); break;
    }
    return outcome;
}

// The case's inputs: function tag (u8), then the string (u32 length, then its bytes).
inline golden::Record InputsRecord(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function)).U32(uint32_t(c.text.size()));
    for (char ch : c.text) record.U8(uint8_t(ch));
    return record;
}

// The whole record: the inputs, then per function the fields below.
inline golden::Record Encode(const Case& c, const Outcome& outcome) {
    golden::Record record = InputsRecord(c);
    const Outputs& out = outcome.outputs;
    switch (c.function) {
    case Function::ParseInt: return record.U32(outcome.result).U32(uint32_t(out.first));
    case Function::ParseRel: return record.Bool(outcome.result != 0).U32(uint32_t(out.first)).U32(uint32_t(out.second));
    case Function::ParseButton: return record.Bool(c.downStart).Bool(outcome.result != 0).U8(out.button).Bool(out.down);
    }
    return record;
}

// The capture: the C++ original on c.text.
inline golden::Record Run(const Case& c) { return Encode(c, CallOriginal(c, c.text.c_str())); }

// Pieces of numbers; every combination of sign, digits and trailer is a case.
inline const std::vector<std::string>& Signs() {
    static const std::vector<std::string> v = {"", "-", "+", "--", "+-", "-+", "++", " -", "- "};
    return v;
}
inline const std::vector<std::string>& Digits() {
    // Around the 1000000 overflow guard, the 4096 range limit, zero, leading zeros, and a huge run.
    static const std::vector<std::string> v = {
        "", "0", "00", "1", "7", "9", "10", "99", "255", "256", "4095", "4096", "4097", "9999", "65535",
        "65536", "999999", "1000000", "1000001", "1000009", "2000000", "00001000000", "0000000000000000000001",
        "99999999", "2147483647", "2147483648", "4294967295", "4294967296",
        "99999999999999999999999999"};
    return v;
}
inline const std::vector<std::string>& Trailers() {
    static const std::vector<std::string> v = {"", " ", "  ", "x", " x", "\t", ".", "/", ":", "-", "+", "\x80", "\xff", "0"};
    return v;
}
inline const std::vector<std::string>& Separators() {
    static const std::vector<std::string> v = {" ", "", "  ", "\t", ",", "x", " +", " -", "-"};
    return v;
}
inline const std::vector<std::string>& ButtonHeads() {
    static const std::vector<std::string> v = {"0", "1", "2", "3", "9", "/", ":", "a", "", "00", "-1", " "};
    return v;
}
inline const std::vector<std::string>& ButtonWords() {
    static const std::vector<std::string> v = {
        "down", "up", "dow", "do", "d", "u", "upp", "downx", "down ", "up ", "Down", "UP", "dowN", "downn", "",
        "dxwn", "uq", "up\x80", "down\xff", "pu", "nwod"};
    return v;
}
inline const std::vector<std::string>& ButtonGaps() {
    static const std::vector<std::string> v = {" ", "", "  ", "\t", "_"};
    return v;
}

// Each RNG draw is its own statement (argument evaluation order is unspecified).
inline std::string RandomString(golden::SplitMix64& random) {
    const size_t alphabet = sizeof(RandomAlphabet) - 1;
    const unsigned length = unsigned(random.NextBelow(RandomMaxLength + 1));
    std::string text;
    for (unsigned i = 0; i < length; i++) {
        const uint64_t pick = random.NextBelow(alphabet);
        text.push_back(RandomAlphabet[pick]);
    }
    return text;
}

// A string shaped like a valid command with an optional single-character mutation.
inline std::string RandomShaped(golden::SplitMix64& random, Function function) {
    std::string text;
    const uint64_t signPick = random.NextBelow(3);
    const uint64_t magnitudeA = random.NextBelow(4200);
    const uint64_t magnitudeB = random.NextBelow(4200);
    const uint64_t buttonPick = random.NextBelow(3);
    const uint64_t directionPick = random.NextBelow(2);
    if (function == Function::ParseButton) {
        text = std::string(1, char('0' + buttonPick)) + " " + (directionPick ? "down" : "up");
    } else {
        const char* sign = signPick == 0 ? "" : (signPick == 1 ? "-" : "+");
        text = sign + std::to_string(magnitudeA);
        if (function == Function::ParseRel) text += std::string(" ") + (magnitudeB % 2 ? "-" : "") + std::to_string(magnitudeB);
    }
    if (!text.empty() && random.NextBelow(100) >= ValidShapePercent) {
        const uint64_t where = random.NextBelow(text.size());
        const uint64_t what = random.NextBelow(sizeof(RandomAlphabet) - 1);
        const uint64_t how = random.NextBelow(3);  // replace, insert, delete
        if (how == 0) text[where] = RandomAlphabet[what];
        else if (how == 1) text.insert(text.begin() + where, RandomAlphabet[what]);
        else text.erase(text.begin() + where);
    }
    return text;
}

// Commands padded to the long-text lengths with leading zeros, or with trailing bytes that
// InjectParseInt ignores, so the C++ accepts all but the button ones at any length.
template <class Visit>
void ForEachLongTextCase(Visit visit) {
    struct Shape {
        Function function;
        char filler;
        bool fillerLeads;
        std::string command;
    };
    const Shape shapes[] = {
        {Function::ParseInt, '0', true, "5"},
        {Function::ParseInt, 'x', false, "-5"},
        {Function::ParseRel, '0', true, "1 -2"},
        {Function::ParseButton, ' ', false, "1 down"},
    };
    Case c;
    for (const Shape& shape : shapes) {
        c.function = shape.function;
        for (long offset : LongTextOffsets) {
            const std::string filler(size_t(long(TextBoundBytes) + offset) - shape.command.size(), shape.filler);
            c.text = shape.fillerLeads ? filler + shape.command : shape.command + filler;
            for (bool downStart : {false, true}) { c.downStart = downStart; visit(c); }
        }
    }
}

template <class Visit>
void ForEachCase(Visit visit) {
    Case c;
    c.function = Function::ParseInt;
    for (const auto& sign : Signs())
        for (const auto& digits : Digits())
            for (const auto& trailer : Trailers()) { c.text = sign + digits + trailer; visit(c); }
    c.function = Function::ParseRel;
    // The first number takes the shorter lists (the grid above already covers a number's own grammar);
    // the second number and the trailer cover the range limit and trailing junk.
    for (const auto& signA : {std::string(), std::string("-"), std::string("+")})
        for (const auto& a : {std::string(), std::string("0"), std::string("1"), std::string("4095"), std::string("4096"), std::string("4097"),
                              std::string("1000000"), std::string("1000001"), std::string("99999999999999999999999999")})
            for (const auto& separator : {std::string(" "), std::string(""), std::string("  "), std::string("\t"), std::string(",")})
                for (const auto& signB : {std::string(), std::string("-"), std::string("+")})
                    for (const auto& b : {std::string("0"), std::string("4096"), std::string("4097"), std::string("1000001"), std::string("")})
                        for (const auto& trailer : {std::string(), std::string(" "), std::string("x"), std::string(" 1")}) {
                            c.text = signA + a + separator + signB + b + trailer;
                            visit(c);
                        }
    c.function = Function::ParseButton;
    for (const auto& head : ButtonHeads())
        for (const auto& gap : ButtonGaps())
            for (const auto& word : ButtonWords())
                for (bool downStart : {false, true}) { c.text = head + gap + word; c.downStart = downStart; visit(c); }
    golden::SplitMix64 random(CorpusSeed);
    for (Function function : {Function::ParseInt, Function::ParseRel, Function::ParseButton}) {
        c.function = function;
        for (unsigned i = 0; i < RandomCasesPerFunction; i++) {
            c.text = i % 2 ? RandomString(random) : RandomShaped(random, function);
            c.downStart = (i / 2) % 2;
            visit(c);
        }
    }
    ForEachLongTextCase(visit);
}

}  // namespace brook::inject_corpus
