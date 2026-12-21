#pragma once
#include "brook_rust.h"
#include "panic_journal.h"

// As in panic_journal.h the caller exclusively owns the journal. Device requests finish
// synchronously and never retain a pointer or touch the caller's input or output buffer.
namespace brook::rust_facade {
namespace panic_journal_detail {

// DriveJournal converts the returned outcome to the original C++ result by value.
static_assert(static_cast<int32_t>(PanicJournalResult::Ok) == BrookRustPanicJournalOutcome_Ok);
static_assert(static_cast<int32_t>(PanicJournalResult::Invalid) == BrookRustPanicJournalOutcome_Invalid);
static_assert(static_cast<int32_t>(PanicJournalResult::ReadFailed) == BrookRustPanicJournalOutcome_ReadFailed);
static_assert(static_cast<int32_t>(PanicJournalResult::NoValidRecord) == BrookRustPanicJournalOutcome_NoValidRecord);
static_assert(static_cast<int32_t>(PanicJournalResult::Ambiguous) == BrookRustPanicJournalOutcome_Ambiguous);
static_assert(static_cast<int32_t>(PanicJournalResult::Exhausted) == BrookRustPanicJournalOutcome_Exhausted);
static_assert(static_cast<int32_t>(PanicJournalResult::WriteFailed) == BrookRustPanicJournalOutcome_WriteFailed);
static_assert(static_cast<int32_t>(PanicJournalResult::FlushFailed) == BrookRustPanicJournalOutcome_FlushFailed);
static_assert(static_cast<int32_t>(PanicJournalResult::VerifyFailed) == BrookRustPanicJournalOutcome_VerifyFailed);

// Scratch belongs to this frame, separate from the caller's payload or output. Only a
// successful, complete read is lent back to Rust. No Rust borrow survives an Io call.
// Read-only clients need only implement read().
template<bool Writing, class Io>
PanicJournalResult DriveJournal(Io& io, BrookRustPanicJournalStep step, BrookRustForeignBytes payload,
                                BrookRustForeignBytesMut output, PanicJournalRecord& record) {
    uint8_t sector[PanicJournalSector]{};
    size_t initialized = 0;
    for (;;) {
        // Count writes reported by individual advances, independently of inspection
        // offsets or copy progress carried in the cursor.
        if (step.copied_bytes > output.length - initialized) return PanicJournalResult::Invalid;
        initialized += step.copied_bytes;
        const auto& value = step.record;
        if (step.action != BrookRustPanicJournalAction_Finished) {
            if (step.cursor.initialized != initialized) return PanicJournalResult::Invalid;
        } else if (output.pointer && step.outcome == BrookRustPanicJournalOutcome_Ok) {
            if (value.valid != 1 || value.bytes == 0 || value.bytes != initialized)
                return PanicJournalResult::Invalid;
        }
        record = {value.valid != 0, value.blank != 0, value.recognized != 0,
                  value.sequence, value.bytes, value.checksum};
        switch (step.action) {
        case BrookRustPanicJournalAction_Finished:
            return static_cast<PanicJournalResult>(step.outcome);
        case BrookRustPanicJournalAction_ReadSector:
            if (!io.read(step.sector, sector)) return PanicJournalResult::ReadFailed;
            break;
        case BrookRustPanicJournalAction_WriteSector:
            if constexpr (Writing) {
                if (!io.write(step.sector, sector)) return PanicJournalResult::WriteFailed;
            } else return PanicJournalResult::Invalid;
            break;
        case BrookRustPanicJournalAction_Flush:
            if constexpr (Writing) {
                if (!io.flush()) return PanicJournalResult::FlushFailed;
            } else return PanicJournalResult::Invalid;
            break;
        default:
            return PanicJournalResult::Invalid;
        }
        step = brook_rust_diagnostics_panic_journal_advance(
            step.cursor, {sector, sizeof(sector)}, payload, output);
    }
}

} // namespace panic_journal_detail

template<class Io>
PanicJournalResult PanicJournalInspect(Io& io, unsigned slot, PanicJournalRecord& record) {
    const auto step = brook_rust_diagnostics_panic_journal_begin_inspect(slot);
    return panic_journal_detail::DriveJournal<false>(io, step, {}, {}, record);
}

// The caller exclusively owns capacity writable bytes. They may be uninitialized.
// A failed read can leave a prefix written, but only Ok authorizes using the output.
template<class Io>
PanicJournalResult PanicJournalReadRanked(Io& io, uint8_t* output, uint32_t capacity,
                                          PanicJournalRecord& record, unsigned rank) {
    record = {};
    if (!output) return PanicJournalResult::Invalid;
    const auto step = brook_rust_diagnostics_panic_journal_begin_read(rank, capacity);
    const auto length = capacity < PanicJournalPayloadMax ? capacity : PanicJournalPayloadMax;
    return panic_journal_detail::DriveJournal<false>(io, step, {}, {output, length}, record);
}

template<class Io>
PanicJournalResult PanicJournalReadLatest(Io& io, uint8_t* output, uint32_t capacity,
                                          PanicJournalRecord& record) {
    return rust_facade::PanicJournalReadRanked(io, output, capacity, record, 0);
}

// Valid lengths require one immutable initialized payload for the entire operation.
// Rejected lengths finish before the pointer is ever lent.
template<class Io>
PanicJournalResult PanicJournalWrite(Io& io, const uint8_t* payload, uint32_t bytes) {
    if (!payload) return PanicJournalResult::Invalid;
    const auto step = brook_rust_diagnostics_panic_journal_begin_write(bytes);
    PanicJournalRecord ignored{};
    return panic_journal_detail::DriveJournal<true>(io, step, {payload, bytes}, {}, ignored);
}

} // namespace brook::rust_facade
