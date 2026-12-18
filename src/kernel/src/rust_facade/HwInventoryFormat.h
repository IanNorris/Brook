#pragma once
// C++ facade for the hardware inventory text writer, the name lookups and the MCFG and DMAR readers,
// implemented in Rust (rust/kernel/src/diagnostics/hardware_inventory/, exports in
// rust/kernel/src/exports/HwInventoryExports.rs). HwFormatPciFunction, which reads configuration
// registers through a callback, follows in task #121. Until the cutover (M2, with hw_inventory.cpp) the
// C++ original in hw_inventory_format.h stays, so the facade lives in brook::rust_facade; the cutover
// deletes the original bodies and re-exports these.
//
// The C++ HwText object stays the owner of the text buffer and of its length and overflow flag. Each
// call lends Rust the buffer (HwText's capacity bytes, possibly uninitialized, as an output-only
// buffer), passes the current length and overflow by value, and stores the new ones back. The only change
// to the C++ original is a `friend` for HwTextAccess below, which is how the facade reads and writes
// those private fields.
//
// The text operations returned void; the Rust port can refuse a call the original could not report (a
// null buffer with a capacity, a table that overlaps the text buffer), so they return [[nodiscard]]
// bool, true for every valid call (Fable ruling N788, #104). A refused call leaves the HwText unchanged.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "hw_inventory_format.h"

namespace brook::rust_facade {

// Access to HwText's private state, for the facade only (the friend declared in hw_inventory_format.h).
struct HwTextAccess {
    static uint8_t* Buffer(HwText& text) { return reinterpret_cast<uint8_t*>(text.buffer_); }
    static uint32_t Capacity(const HwText& text) { return text.capacity_; }
    static BrookRustHwTextStateIn State(const HwText& text) {
        return BrookRustHwTextStateIn{text.length_, text.overflow_ ? uint8_t{1} : uint8_t{0}};
    }
    static void Store(HwText& text, const BrookRustHwTextOutcome& outcome) {
        text.length_ = outcome.length;
        text.overflow_ = outcome.overflow;
    }
};

namespace hw_inventory_detail {

inline BrookRustForeignBytesMut Output(HwText& text) {
    return BrookRustForeignBytesMut{HwTextAccess::Buffer(text), size_t{HwTextAccess::Capacity(text)}};
}

// Stores the new state only for a call Rust did not refuse.
inline bool Finish(HwText& text, const BrookRustHwTextOutcome& outcome) {
    if (!outcome.succeeded) return false;
    HwTextAccess::Store(text, outcome);
    return true;
}

inline BrookRustForeignBytes Nothing() { return BrookRustForeignBytes{nullptr, 0}; }

// The bytes of a C string up to its NUL, unbounded as the original's loop was; Rust never scans.
inline BrookRustForeignBytes LendText(const char* text) {
    if (text == nullptr) return Nothing();
    size_t length = 0;
    while (text[length] != '\0') length++;
    return BrookRustForeignBytes{reinterpret_cast<const uint8_t*>(text), length};
}

}  // namespace hw_inventory_detail

// Starts a writer, as the constructor `HwText(buffer, capacity)` does: empty, terminated when the capacity
// is not zero. (The constexpr BufferIsZeroed constructor leaves the buffer alone; this is what a
// cutover constructor would call.)
[[nodiscard]] inline bool HwTextBegin(HwText& text) {
    const BrookRustHwTextOutcome outcome = brook_rust_diagnostics_hw_inventory_text_begin(hw_inventory_detail::Output(text));
    return hw_inventory_detail::Finish(text, outcome);
}

[[nodiscard]] inline bool HwTextCh(HwText& text, char c) {
    return hw_inventory_detail::Finish(text, brook_rust_diagnostics_hw_inventory_text_char(
                                                 hw_inventory_detail::Output(text), HwTextAccess::State(text), uint8_t(c)));
}

[[nodiscard]] inline bool HwTextEnd(HwText& text) { return HwTextCh(text, '\n'); }

// A null string appends nothing, as the original's `s &&` check did.
[[nodiscard]] inline bool HwTextStr(HwText& text, const char* s) {
    return hw_inventory_detail::Finish(
        text, brook_rust_diagnostics_hw_inventory_text_string(hw_inventory_detail::Output(text), HwTextAccess::State(text),
                                                              hw_inventory_detail::LendText(s), 0));
}

// `n` bytes of `s`, printable ASCII only. The original read exactly n bytes.
[[nodiscard]] inline bool HwTextRaw(HwText& text, const char* s, uint32_t n) {
    const BrookRustForeignBytes bytes{reinterpret_cast<const uint8_t*>(s), size_t{n}};
    return hw_inventory_detail::Finish(
        text, brook_rust_diagnostics_hw_inventory_text_string(hw_inventory_detail::Output(text), HwTextAccess::State(text),
                                                              n ? bytes : hw_inventory_detail::Nothing(), 1));
}

[[nodiscard]] inline bool HwTextHex(HwText& text, uint64_t value, unsigned digits = 0) {
    return hw_inventory_detail::Finish(text, brook_rust_diagnostics_hw_inventory_text_hex(
                                                 hw_inventory_detail::Output(text), HwTextAccess::State(text), value, digits, 0));
}

[[nodiscard]] inline bool HwTextHx(HwText& text, uint64_t value, unsigned digits = 0) {
    return hw_inventory_detail::Finish(text, brook_rust_diagnostics_hw_inventory_text_hex(
                                                 hw_inventory_detail::Output(text), HwTextAccess::State(text), value, digits, 1));
}

[[nodiscard]] inline bool HwTextDec(HwText& text, uint64_t value) {
    return hw_inventory_detail::Finish(text, brook_rust_diagnostics_hw_inventory_text_decimal(
                                                 hw_inventory_detail::Output(text), HwTextAccess::State(text), value, 0));
}

[[nodiscard]] inline bool HwTextSize(HwText& text, uint64_t bytes) {
    return hw_inventory_detail::Finish(text, brook_rust_diagnostics_hw_inventory_text_decimal(
                                                 hw_inventory_detail::Output(text), HwTextAccess::State(text), bytes, 1));
}

// The Rust MCFG output is an array of 16-byte entries in this layout; a change on either side fails the build.
static_assert(sizeof(HwMcfgEntry) == 16, "HwMcfgEntry must stay 16 bytes: Rust writes the array by offset");
static_assert(offsetof(HwMcfgEntry, base) == 0 && offsetof(HwMcfgEntry, segment) == 8 &&
                  offsetof(HwMcfgEntry, startBus) == 10 && offsetof(HwMcfgEntry, endBus) == 11,
              "HwMcfgEntry field offsets must stay 0, 8, 10, 11");

// Contract (the export's # Safety): `table` is readable for `bytes` bytes and nobody writes them during the
// call; `out` is writable for `capacity` entries. The original read the table only when it was non-null and
// at least the 44-byte header long, so anything else is lent as nothing; a table of that length is lent
// whole (the original stopped reading early once `capacity` entries were found). A refused call returns 0
// and writes nothing.
inline uint32_t HwParseMcfg(const uint8_t* table, uint32_t bytes, HwMcfgEntry* out, uint32_t capacity) {
    constexpr uint32_t HeaderBytes = 44;
    const bool reads = table != nullptr && bytes >= HeaderBytes;
    const BrookRustForeignBytes lent = reads ? BrookRustForeignBytes{table, size_t{bytes}} : hw_inventory_detail::Nothing();
    const BrookRustHwMcfgOutcome outcome = brook_rust_diagnostics_hw_inventory_parse_mcfg(
        BrookRustForeignBytesMut{reinterpret_cast<uint8_t*>(out), size_t{capacity} * sizeof(HwMcfgEntry)}, lent);
    return outcome.succeeded ? outcome.count : 0;
}

inline uint64_t HwLe(const uint8_t* p, unsigned n) {
    return brook_rust_diagnostics_hw_inventory_le(BrookRustForeignBytes{p, size_t{n}});
}

// The original read the table only when it was non-null and at least the 48-byte header long.
[[nodiscard]] inline bool HwFormatDmar(HwText& text, const uint8_t* table, uint32_t bytes) {
    constexpr uint32_t HeaderBytes = 48;
    const bool reads = table != nullptr && bytes >= HeaderBytes;
    return hw_inventory_detail::Finish(
        text, brook_rust_diagnostics_hw_inventory_format_dmar(
                  hw_inventory_detail::Output(text), HwTextAccess::State(text),
                  reads ? BrookRustForeignBytes{table, size_t{bytes}} : hw_inventory_detail::Nothing()));
}

// A name returned by value, because Rust has no static string to point at across the boundary without an
// unsafe export: the characters, then zeros. It converts to `const char*` for the original callers'
// `t.str(HwPciClassName(...))`: the temporary lives to the end of that full expression, so the pointer is
// valid exactly as long as the callers use it. Do not keep the pointer past the statement.
struct HwName {
    char text[16];
    operator const char*() const { return text; }
};
static_assert(sizeof(HwName) == sizeof(BrookRustHwName), "the name array differs between C++ and Rust");

inline HwName FromRust(const BrookRustHwName& name) {
    HwName result{};
    for (unsigned index = 0; index < sizeof result.text; ++index) result.text[index] = static_cast<char>(name.bytes[index]);
    return result;
}

inline HwName HwPciClassName(uint8_t cls, uint8_t sub) {
    return FromRust(brook_rust_diagnostics_hw_inventory_pci_class_name(cls, sub));
}
inline HwName HwPcieTypeName(unsigned type) { return FromRust(brook_rust_diagnostics_hw_inventory_pcie_type_name(type)); }
inline HwName HwExtCapName(unsigned id) { return FromRust(brook_rust_diagnostics_hw_inventory_ext_cap_name(id)); }
inline HwName HwCapName(unsigned id) { return FromRust(brook_rust_diagnostics_hw_inventory_cap_name(id)); }
inline HwName HwMemoryTypeName(uint32_t type) { return FromRust(brook_rust_diagnostics_hw_inventory_memory_type_name(type)); }

// HwFormatPciFunction (task #121): the formatter reads configuration registers through `read`, so Rust
// replays it over the reads so far instead of holding the reader (design notes/rust-port/design/123-io-template.md,
// section #121). Each call answers with the next register it needs or its finish; this loop reads exactly the
// register asked for, appends it to the transcript, and calls again. The HwText state is stored only on
// Finished. The C++ original (hw_inventory_format.h) stays until the cutover.
//
// The transcript's size is the most reads one call can make, computed by the Rust side (PciReadTranscriptCapacity
// in HwPciTranscript.rs, from the visit limits). The parity test makes exactly this many reads in its worst case.
constexpr uint32_t PciReadTranscriptCapacity = BrookRustPciReadTranscriptCapacity;

// Same signature as the C++ template. Returns false when the Rust side refuses the call, or when the
// formatter needs more reads than the transcript holds (no read is made past PciReadTranscriptCapacity).
template <class Read>
[[nodiscard]] bool HwFormatPciFunction(HwText& text, uint8_t bus, uint8_t dev, uint8_t fn, Read read, bool extended) {
    uint32_t transcript[PciReadTranscriptCapacity];
    uint32_t count = 0;
    for (;;) {
        const BrookRustForeignBytes values{reinterpret_cast<const uint8_t*>(transcript), size_t{count} * sizeof(uint32_t)};
        const BrookRustHwPciFormatStep step = brook_rust_diagnostics_hw_inventory_format_pci_function(
            hw_inventory_detail::Output(text), HwTextAccess::State(text), bus, dev, fn, extended ? uint8_t{1} : uint8_t{0},
            values);
        if (step.action == BrookRustPciFormatFinished) return hw_inventory_detail::Finish(text, step.text);
        if (count == PciReadTranscriptCapacity) return false;
        transcript[count++] = read(step.offset);
    }
}

}  // namespace brook::rust_facade
