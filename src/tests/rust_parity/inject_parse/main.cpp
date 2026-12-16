// Parity for inject_parse.h: the C++ original against the Rust port through its facade
// (src/kernel/src/rust_facade/InjectParse.h), and the facade against the golden captured from C++.
// The C-string example (#103): the facade measures a NUL-terminated string with a bound, so every
// call reads its text from the end of a readable page followed by an inaccessible one.
//   - Text within the bound is placed as text, NUL, then guard digits: a facade that lends the NUL,
//     or reads on past it, sees bytes the C++ never read and parses differently.
//   - Text longer than the bound is lent to the facade as exactly bound + 1 bytes with no NUL
//     anywhere, ending at the inaccessible page: a facade that reads one byte past the bound, or
//     scans for a NUL without one, faults. (The C++ original reads to the NUL, so it gets the whole
//     text, terminated.)
//
// Declared deviations from the C++ original, applied to the C++ outcome in compare mode and to the
// golden record in replay (both callers in net.cpp ignore the outputs of a failed call):
//   D1  a failed call leaves every out-parameter as it found it. The original wrote InjectParseRel's
//       dx (and dy) and InjectParseButton's button before it knew the call would fail.
//   D2  text longer than BrookRustInjectParseMaximumTextBytes is refused. The original parsed any
//       length; no debug command line is that long.
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "InjectParseCorpus.h"
#include "Parity.h"
#include "inject_parse.h"
#include "rust_facade/InjectParse.h"

using namespace brook::inject_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

constexpr size_t MaximumTextBytes = BrookRustInjectParseMaximumTextBytes;

// Written after the NUL. Digits, so a facade that lends "5 6\0" or "5 6\077" changes the result.
constexpr char GuardDigits[] = "77";

// Seed for the random cases compare mode adds to the golden corpus ("inject02").
constexpr uint64_t CompareSeed = 0x696e6a6563743032ULL;

// The corpus's long-text cases sit around the facade's bound.
static_assert(TextBoundBytes == MaximumTextBytes, "InjectParseCorpus.h TextBoundBytes must be the Rust bound");

// One readable page followed by one the process cannot touch. Placed bytes end at the last
// readable byte, so any read past them faults instead of reading leftovers.
class GuardedPage {
public:
    GuardedPage() : pageBytes_(static_cast<size_t>(sysconf(_SC_PAGESIZE))) {
        void* mapping = mmap(nullptr, 2 * pageBytes_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) brook::parity::Fail("cannot map the guarded page");
        mapping_ = static_cast<char*>(mapping);
        if (mprotect(mapping_ + pageBytes_, pageBytes_, PROT_NONE) != 0) {
            brook::parity::Fail("cannot protect the guard page");
        }
    }
    ~GuardedPage() { munmap(mapping_, 2 * pageBytes_); }
    GuardedPage(const GuardedPage&) = delete;
    GuardedPage& operator=(const GuardedPage&) = delete;

    // Copies `bytes` so that its last byte is the last readable one; valid until the next Place.
    const char* Place(const std::string& bytes) {
        if (bytes.size() > pageBytes_) brook::parity::Fail("case text is longer than a page");
        char* start = mapping_ + pageBytes_ - bytes.size();
        std::memcpy(start, bytes.data(), bytes.size());
        return start;
    }

private:
    size_t pageBytes_;
    char* mapping_ = nullptr;
};

GuardedPage& Page() {
    static GuardedPage page;
    return page;
}

// The text as a C string, with the guard digits after its NUL.
std::string Terminated(const Case& c) {
    std::string bytes = c.text;
    bytes.push_back('\0');
    bytes += GuardDigits;
    return bytes;
}

// What the facade is lent: text within the bound as the C++ gets it; longer text cut to exactly
// bound + 1 bytes, with no NUL (see the top of the file).
std::string FacadeBytes(const Case& c) {
    if (c.text.size() > MaximumTextBytes) return c.text.substr(0, MaximumTextBytes + 1);
    return Terminated(c);
}

Outcome CallFacade(const Case& c, const char* text) {
    Outcome outcome;
    outcome.outputs = StartingOutputs(c);
    Outputs& out = outcome.outputs;
    switch (c.function) {
    case Function::ParseInt: outcome.result = uint32_t(brook::rust_facade::InjectParseInt(text, &out.first)); break;
    case Function::ParseRel: outcome.result = brook::rust_facade::InjectParseRel(text, &out.first, &out.second); break;
    case Function::ParseButton:
        outcome.result = brook::rust_facade::InjectParseButton(text, &out.button, &out.down);
        break;
    }
    return outcome;
}

// D1 and D2 (top of the file) applied to what the C++ original did.
Outcome WithDeclaredDeviations(const Case& c, Outcome original) {
    if (c.text.size() > MaximumTextBytes) original.result = 0;
    if (original.result == 0) original.outputs = StartingOutputs(c);
    return original;
}

Record CppOutcome(const Case& c) {
    return Encode(c, WithDeclaredDeviations(c, CallOriginal(c, Page().Place(Terminated(c)))));
}

Record FacadeOutcome(const Case& c) { return Encode(c, CallFacade(c, Page().Place(FacadeBytes(c)))); }

void CheckCase(brook::parity::ParityRun& run, const Case& c) {
    CHECK_PARITY(run, InputsRecord(c), CppOutcome(c), FacadeOutcome(c));
}

// CaseCount() more random cases, drawn as the golden corpus draws its own but from another seed.
void ForEachRandomCase(brook::parity::ParityRun& run) {
    brook::golden::SplitMix64 random(CompareSeed);
    static const Function functions[] = {Function::ParseInt, Function::ParseRel, Function::ParseButton};
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; index++) {
        Case c;
        c.function = functions[index % 3];
        c.text = (index / 3) % 2 ? RandomString(random) : RandomShaped(random, c.function);
        c.downStart = (index / 6) % 2;
        CheckCase(run, c);
    }
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) { CheckCase(run, c); });
    ForEachRandomCase(run);
}

struct DecodedRecord {
    Case c;
    Outcome outcome;
};

// Encode's inverse (InjectParseCorpus.h), for golden replay.
DecodedRecord Decode(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    DecodedRecord decoded;
    const uint8_t tag = reader.U8();
    if (tag > uint8_t(Function::ParseButton)) brook::parity::Fail("golden record with an unknown function tag");
    decoded.c.function = Function(tag);
    const uint32_t length = reader.U32();
    for (uint32_t position = 0; position < length; position++) decoded.c.text.push_back(char(reader.U8()));
    Outcome& outcome = decoded.outcome;
    Outputs& out = outcome.outputs;
    switch (decoded.c.function) {
    case Function::ParseInt:
        outcome.result = reader.U32();
        out.first = int32_t(reader.U32());
        break;
    case Function::ParseRel:
        outcome.result = reader.Bool();
        out.first = int32_t(reader.U32());
        out.second = int32_t(reader.U32());
        break;
    case Function::ParseButton:
        decoded.c.downStart = reader.Bool();
        outcome.result = reader.Bool();
        out.button = reader.U8();
        out.down = reader.Bool();
        break;
    }
    if (reader.Remaining() != 0) brook::parity::Fail("golden record longer than its decoder expects");
    return decoded;
}

Record Replay(const Bytes& goldenRecord) { return FacadeOutcome(Decode(goldenRecord).c); }

// The golden record with D1 and D2 applied. The decoder must reproduce the record exactly first, so
// a decoding mistake cannot hide behind the deviations.
Record GoldenWithDeclaredDeviations(const Bytes& goldenRecord) {
    const DecodedRecord decoded = Decode(goldenRecord);
    if (Encode(decoded.c, decoded.outcome).Bytes() != goldenRecord) {
        brook::parity::Fail("golden record does not survive Decode then Encode");
    }
    return Encode(decoded.c, WithDeclaredDeviations(decoded.c, decoded.outcome));
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"inject_parse", Compare, Replay}, GoldenWithDeclaredDeviations);
}
