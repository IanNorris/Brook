// Parity for the pure part of panic_journal.h (PanicJournalWritable and the little-endian field
// accessors, task #119): the C++ original against the Rust port through the facade
// (src/kernel/src/rust_facade/PanicJournalFormat.h), and the facade against the golden captured from the
// C++.
//
// Every call gets its own heap copy of each buffer with a guard byte after the lent width, so a facade
// that lends or writes one byte too many or too few changes the result instead of going unnoticed. A
// writer's buffer starts at a sentinel and is recorded after the call; a refused call or an overrun of
// its guard byte adds a marker byte the golden never has. The facade's refusals (null buffer) are in
// test_panic_journal_boundary, as the C++ original never fails and parity has no failing case.
#include <cstdint>

#include "PanicJournalPureCorpus.h"
#include "Parity.h"
#include "rust_facade/PanicJournalFormat.h"

using namespace brook::panic_journal_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

// The same calls through the Rust facade.
struct FacadeImplementation {
    static bool Writable(const brook::PanicJournalRecord& a, const brook::PanicJournalRecord& b) {
        return brook::rust_facade::PanicJournalWritable(a, b);
    }
    static bool Put32(uint8_t* out, uint32_t value) { return brook::rust_facade::PanicJournalPut32(out, value); }
    static bool Put64(uint8_t* out, uint64_t value) { return brook::rust_facade::PanicJournalPut64(out, value); }
    static uint32_t Get32(const uint8_t* in) { return brook::rust_facade::PanicJournalGet32(in); }
    static uint64_t Get64(const uint8_t* in) { return brook::rust_facade::PanicJournalGet64(in); }
};

void Compare(brook::parity::ParityRun& run) {
    const auto compare = [&](const Case& c) {
        CHECK_PARITY(run, InputsRecord(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    };
    ForEachCase(compare);
    ForEachLiveCase(brook::parity::CaseCount(), compare);
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case c = DecodeCase(reader);
    return RunWith<FacadeImplementation>(c, true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"panic_journal_pure", Compare, Replay});
}
