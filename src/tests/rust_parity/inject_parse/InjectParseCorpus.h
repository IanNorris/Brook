#pragma once
// Corpus and record encoding for inject_parse.h, shared by the golden capture
// (src/tests/goldens/capture/inject_parse.cpp) and, later, the parity test, so a parity case and a
// golden record are the same bytes.
//
// A case is one call on one NUL-terminated string. Its record is: function tag (u8), the string
// (u32 length, then its bytes), the outputs' starting values, the return value, then the outputs after
// the call. Outputs start at a sentinel, so a call that writes an output and then fails (InjectParseRel
// writes dx before it checks the rest) is visible in the record.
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

enum class Function : uint8_t { ParseInt = 0, ParseRel = 1, ParseButton = 2 };

struct Case {
    Function function = Function::ParseInt;
    std::string text;
    bool downStart = false;  // starting value of the `down` output of ParseButton
};

inline golden::Record Run(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function)).U32(uint32_t(c.text.size()));
    for (char ch : c.text) record.U8(uint8_t(ch));
    const char* s = c.text.c_str();
    switch (c.function) {
    case Function::ParseInt: {
        int32_t value = IntSentinel;
        const int consumed = InjectParseInt(s, &value);
        return record.U32(uint32_t(consumed)).U32(uint32_t(value));
    }
    case Function::ParseRel: {
        int32_t dx = IntSentinel, dy = IntSentinel;
        const bool ok = InjectParseRel(s, &dx, &dy);
        return record.Bool(ok).U32(uint32_t(dx)).U32(uint32_t(dy));
    }
    case Function::ParseButton: {
        uint8_t button = ButtonSentinel;
        bool down = c.downStart;
        const bool ok = InjectParseButton(s, &button, &down);
        return record.Bool(c.downStart).Bool(ok).U8(button).Bool(down);
    }
    }
    return record;
}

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
}

}  // namespace brook::inject_corpus
