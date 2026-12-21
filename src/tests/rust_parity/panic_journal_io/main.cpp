// C++ against the Rust facade, using only synthetic sectors. Every write argument
// (including padding), call order, output byte and result field goes into the comparison.
#include "PanicJournalIoCorpus.h"
#include "Parity.h"
#include "rust_facade/PanicJournalIo.h"

namespace brook::journal_io {
struct Facade {
    static PanicJournalResult Call(const Case& c, MemoryDisk& disk, uint8_t* buffer, PanicJournalRecord& record) {
        switch (c.operation) {
        case Inspect: return rust_facade::PanicJournalInspect(disk, c.index, record);
        case Ranked: return rust_facade::PanicJournalReadRanked(disk, buffer, c.length, record, c.index);
        case Latest: return rust_facade::PanicJournalReadLatest(disk, buffer, c.length, record);
        case Write: return rust_facade::PanicJournalWrite(disk, buffer, c.length);
        }
        std::abort();
    }
};

void CheckBoundary() {
    uint8_t sector[Sector]{};
    auto step = brook_rust_diagnostics_panic_journal_begin_write(1);
    const auto rejected = [](BrookRustPanicJournalStep result) {
        assert(result.action == BrookRustPanicJournalAction_Finished);
        assert(result.outcome == BrookRustPanicJournalOutcome_Invalid);
    };
    rejected(brook_rust_diagnostics_panic_journal_advance(step.cursor, {sector, Sector}, {sector, 1}, {}));
    rejected(brook_rust_diagnostics_panic_journal_advance(step.cursor, {sector, Sector}, {nullptr, 1}, {}));
    // The two exclusive ranges must be checked before either becomes a Rust borrow.
    // Use otherwise valid read cursors and fully allocated ranges, including adjacency.
    uint8_t shared[Sector + 1]{};
    auto read = brook_rust_diagnostics_panic_journal_begin_read(0, 1);
    rejected(brook_rust_diagnostics_panic_journal_advance(read.cursor, {shared, Sector}, {}, {shared, 1}));
    rejected(brook_rust_diagnostics_panic_journal_advance(read.cursor, {shared, Sector}, {}, {shared + Sector - 1, 1}));
    assert(std::all_of(shared, shared + sizeof(shared), [](uint8_t byte) { return byte == 0; }));
    auto adjacent = brook_rust_diagnostics_panic_journal_advance(read.cursor, {shared, Sector}, {}, {shared + Sector, 1});
    assert(adjacent.action == BrookRustPanicJournalAction_ReadSector);
    assert(adjacent.sector == PanicJournalSlotSectors);
    step = brook_rust_diagnostics_panic_journal_begin_inspect(0);
    rejected(brook_rust_diagnostics_panic_journal_advance(step.cursor, {sector, Sector - 1}, {}, {}));
    rejected(brook_rust_diagnostics_panic_journal_advance(step.cursor, {nullptr, Sector}, {}, {}));
    auto cursor = step.cursor;
    cursor.phase = UINT32_MAX;
    rejected(brook_rust_diagnostics_panic_journal_advance(cursor, {sector, Sector}, {}, {}));
    cursor = step.cursor;
    cursor.slot ^= 1;
    rejected(brook_rust_diagnostics_panic_journal_advance(cursor, {sector, Sector}, {}, {}));
    cursor = step.cursor;
    cursor.saved.valid = 2;
    rejected(brook_rust_diagnostics_panic_journal_advance(cursor, {sector, Sector}, {}, {}));

    // No output initialization and no writer methods required for a reader.
    Case example{Latest, First};
    MemoryDisk disk(example);
    struct Reader {
        MemoryDisk& disk;
        bool read(uint32_t address, uint8_t* bytes) { return disk.read(address, bytes); }
    } reader{disk};
    uint8_t data[Sector + 1];
    PanicJournalRecord record;
    // Even a successful Rust result must account for the complete output via the
    // writes reported by each advance. Do not read bytes from the rejected result.
    BrookRustPanicJournalStep malformed{};
    malformed.record.valid = 1;
    malformed.record.bytes = sizeof(data);
    assert(rust_facade::panic_journal_detail::DriveJournal<false>(
        reader, malformed, {}, {data, sizeof(data)}, record) == PanicJournalResult::Invalid);
    assert(rust_facade::PanicJournalReadLatest(reader, data, sizeof(data), record) == PanicJournalResult::Ok);
    assert(record.valid && record.bytes == sizeof(data));
    assert(std::equal(data, data + sizeof(data), disk.slots[0].begin() + Sector));
}

void CheckPublication() {
    // A changed sector in the first readback must prevent *any* header write.
    Case test{Write, Empty, 0, 1, 5, Flip};
    MemoryDisk disk(test);
    const uint8_t payload = 17;
    assert(rust_facade::PanicJournalWrite(disk, &payload, 1) == PanicJournalResult::VerifyFailed);
    assert(disk.calls == test.at);
    assert(std::all_of(disk.slots[0].begin(), disk.slots[0].begin() + Sector,
                       [](uint8_t byte) { return byte == 0; }));
}

void Compare(parity::ParityRun& run) {
    CheckBoundary();
    CheckPublication();
    const auto compare = [&](const Case& c) {
        CHECK_PARITY(run, Inputs(c), Run<Original>(c), Run<Facade>(c));
    };
    Fixtures(compare);

    // Fail every request even for a maximum-size publication, including each possible torn write.
    Case publication{Write, First, 0, Maximum};
    uint32_t calls;
    Run<Original>(publication, &calls);
    for (publication.at = 1; publication.at <= calls; ++publication.at) {
        publication.fault = Fail;
        compare(publication);
        publication.fault = Tear;
        compare(publication);
    }

    golden::SplitMix64 random(Seed);
    const auto count = parity::CaseCount();
    for (uint64_t i = 0; i < count; ++i) {
        Case c{static_cast<Operation>(random.NextBelow(Write + 1)),
               static_cast<Layout>(random.NextBelow(BadHeader + 1))};
        c.index = random.NextBelow(3);
        c.length = random.NextBelow(4 * Sector);
        c.at = random.NextBelow(16);
        c.fault = static_cast<Fault>(random.NextBelow(Flip + 1));
        c.absent = random.NextBelow(16) == 0;
        c.salt = random.NextU32();
        compare(c);
    }
}

Record Replay(const parity::Bytes& bytes) {
    parity::RecordReader reader(bytes);
    Case example{static_cast<Operation>(reader.U8()), static_cast<Layout>(reader.U8()),
                 reader.U32(), reader.U32(), reader.U32(), static_cast<Fault>(reader.U8()),
                 reader.Bool(), reader.U32()};
    return Run<Facade>(example);
}
} // namespace brook::journal_io

int main(int argc, char** argv) {
    using namespace brook::journal_io;
    return brook::parity::Main(argc, argv, {"panic_journal_io", Compare, Replay});
}
