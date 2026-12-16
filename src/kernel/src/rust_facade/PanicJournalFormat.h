#pragma once
// C++ facade for the panic journal's record format, implemented in Rust
// (rust/kernel/src/diagnostics/panic_journal/PanicJournalFormat.rs, exports in
// rust/kernel/src/exports/PanicJournalExports.rs; task #119). The Io-driven functions (Inspect,
// ReadRanked, ReadLatest, Write) are task #124 and stay in panic_journal.h.
//
// Until the cutover (M2, with panic_journal.h) the C++ original stays, so the facade lives in
// brook::rust_facade; the cutover deletes the original bodies and adds the using-declarations.
//
// Contract of every function (each export's # Safety): each buffer is exactly the width of the field
// (four or eight bytes), the caller owns it and is blocked here, and nobody else touches it during the
// call. The writers lend an output-only buffer (it may be uninitialized) and write it only after Rust
// has checked the width, so a refused call leaves it untouched. The original writers returned void;
// the Rust port can refuse a buffer the original would have crashed on (a null pointer), so they
// return [[nodiscard]] bool, true for every valid call (Fable ruling N788, #104).
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "panic_journal.h"

namespace brook::rust_facade {

namespace panic_journal_detail {
constexpr size_t Word32Bytes = 4;
constexpr size_t Word64Bytes = 8;

inline BrookRustPanicSlotIn Slot(const PanicJournalRecord& record) {
    return BrookRustPanicSlotIn{record.sequence, static_cast<uint8_t>(record.valid ? 1 : 0),
                                static_cast<uint8_t>(record.blank ? 1 : 0),
                                static_cast<uint8_t>(record.recognized ? 1 : 0)};
}
}  // namespace panic_journal_detail

inline bool PanicJournalWritable(const PanicJournalRecord& first, const PanicJournalRecord& second) {
    return brook_rust_diagnostics_panic_journal_writable(panic_journal_detail::Slot(first),
                                                         panic_journal_detail::Slot(second));
}

[[nodiscard]] inline bool PanicJournalPut32(uint8_t* bytes, uint32_t value) {
    return brook_rust_diagnostics_panic_journal_put_u32(
               BrookRustForeignBytesMut{bytes, panic_journal_detail::Word32Bytes}, value)
        .succeeded;
}

[[nodiscard]] inline bool PanicJournalPut64(uint8_t* bytes, uint64_t value) {
    return brook_rust_diagnostics_panic_journal_put_u64(
               BrookRustForeignBytesMut{bytes, panic_journal_detail::Word64Bytes}, value)
        .succeeded;
}

inline uint32_t PanicJournalGet32(const uint8_t* bytes) {
    return brook_rust_diagnostics_panic_journal_get_u32(BrookRustForeignBytes{bytes, panic_journal_detail::Word32Bytes});
}

inline uint64_t PanicJournalGet64(const uint8_t* bytes) {
    return brook_rust_diagnostics_panic_journal_get_u64(BrookRustForeignBytes{bytes, panic_journal_detail::Word64Bytes});
}

}  // namespace brook::rust_facade
