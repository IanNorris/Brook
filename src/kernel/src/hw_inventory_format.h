#pragma once
#include <stdint.h>

// Read-only hardware inventory formatting. The formatting itself is Rust (rust/kernel/src/diagnostics/
// hardware_inventory/, reached through rust_facade/HwInventoryFormat.h, included at the end of this file).
// What stays here is the text writer's shape and its MCFG record, which the facade reads and writes.
// Nothing here writes device registers: PCI BARs are decoded from their current values and never sized
// (sizing would require writing all-ones), VPD and MSI-X tables are not read, and ACPI table bodies other
// than MCFG/DMAR are never examined.
namespace brook {

namespace rust_facade { struct HwTextAccess; }

// A bounded text writer. Every text operation runs in Rust; a call Rust refuses (a null buffer with a
// capacity, for example) leaves the text as it was and sets overflow_, the only report a caller gets
// (ruling N1758, claude-coordinator: option d). Each member goes through Append, so that rule lives in one place.
class HwText {
    char* buffer_;uint32_t capacity_;uint32_t length_=0;bool overflow_=false;
    // The Rust port (rust_facade/HwInventoryFormat.h) lends buffer_ to Rust and stores the new length_
    // and overflow_ back; this friend is its only access to the private state.
    friend struct rust_facade::HwTextAccess;
    // A refused call reports itself only through the sticky flag: the text keeps what it had.
    void Append(bool accepted) { if (!accepted) overflow_ = true; }
public:
    HwText(char* buffer,uint32_t capacity);
    // For a global whose buffer is already zero (static storage): constant-initialized, so
    // no static constructor runs, which the kernel never executes (check_kernel_init_array.py).
    struct BufferIsZeroed{};
    constexpr HwText(char* buffer,uint32_t capacity,BufferIsZeroed):buffer_(buffer),capacity_(capacity){}
    void ch(char c);
    // A null string appends nothing, as the original's `s &&` check did; it is not a refusal.
    void str(const char* s);
    // Printable ASCII only; anything else becomes '.'.
    void raw(const char* s,uint32_t n);
    void hex(uint64_t v,unsigned digits=0);
    void hx(uint64_t v,unsigned digits=0);
    void dec(uint64_t v);
    void size(uint64_t bytes);
    void end();
    uint32_t length() const {return length_;}
    bool overflow() const {return overflow_;}
    const char* data() const {return buffer_;}
};

// The MCFG record the Rust MCFG reader writes by offset (the facade's static_asserts check the layout).
struct HwMcfgEntry {uint64_t base;uint16_t segment;uint8_t startBus,endBus;};

}  // namespace brook

#include "rust_facade/HwInventoryFormat.h"

namespace brook {

// Starts the writer as the original constructor did: empty, and terminated when the capacity is not zero.
// A refusal here is reported like any other: the flag is set.
inline HwText::HwText(char* buffer,uint32_t capacity):buffer_(buffer),capacity_(capacity){
    Append(rust_facade::HwTextBegin(*this));
}
inline void HwText::ch(char c) { Append(rust_facade::HwTextCh(*this, c)); }
inline void HwText::str(const char* s) {
    if (s == nullptr) return;
    Append(rust_facade::HwTextStr(*this, s));
}
inline void HwText::raw(const char* s,uint32_t n) { Append(rust_facade::HwTextRaw(*this, s, n)); }
inline void HwText::hex(uint64_t v,unsigned digits) { Append(rust_facade::HwTextHex(*this, v, digits)); }
inline void HwText::hx(uint64_t v,unsigned digits) { Append(rust_facade::HwTextHx(*this, v, digits)); }
inline void HwText::dec(uint64_t v) { Append(rust_facade::HwTextDec(*this, v)); }
inline void HwText::size(uint64_t bytes) { Append(rust_facade::HwTextSize(*this, bytes)); }
inline void HwText::end() { Append(rust_facade::HwTextEnd(*this)); }

// The formatting entry points under their original names; the bodies are in rust_facade/HwInventoryFormat.h.
using rust_facade::HwCapName;
using rust_facade::HwExtCapName;
using rust_facade::HwFormatDmar;
using rust_facade::HwFormatPciFunction;
using rust_facade::HwLe;
using rust_facade::HwMemoryTypeName;
using rust_facade::HwParseMcfg;
using rust_facade::HwPciClassName;
using rust_facade::HwPcieTypeName;

}  // namespace brook
