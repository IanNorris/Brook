#pragma once
// Corpus and record encoding for the parts of hw_inventory_format.h that the first golden
// (hw_inventory_format, which only drives HwFormatPciFunction) does not reach: the HwText writer on
// its own, the ACPI MCFG parser and DMAR formatter (which read a caller-supplied byte buffer), the
// name lookups, and output-capacity sweeps. Shared by the golden capture
// (src/tests/goldens/capture/hw_inventory_tables.cpp) and, later, the parity test.
//
// A case is one call. Its record is: function tag (u8), every input (byte buffers as length then
// bytes), then the outputs. Output buffers start at a sentinel so a write past the stated capacity
// shows (the text buffer is allocated at exactly its capacity, so a sanitizer run finds it too).
#include <cstdint>
#include <string>
#include <vector>

#include "GoldenWriter.h"
#include "hw_inventory_format.h"

namespace brook::hw_tables_corpus {

using Bytes = std::vector<uint8_t>;

constexpr uint64_t CorpusSeed = 0x6877207461626c65ULL;  // "hw table"
constexpr unsigned RandomCasesPerFunction = 400;
constexpr char SentinelChar = 0x7e;
constexpr uint64_t SentinelU64 = 0x5c5c5c5c5c5c5c5cULL;
constexpr uint8_t SentinelByte = 0x5c;
constexpr uint32_t McfgHeaderBytes = 44;
constexpr uint32_t McfgEntryBytes = 16;
constexpr uint32_t DmarHeaderBytes = 48;
constexpr uint32_t FullCapacity = 4096;
// Capacities swept exhaustively for the template tables; mutated ones use a sample.
constexpr uint32_t SweepExtra = 2;
constexpr uint32_t SweepAllUpTo = 64;

enum class Function : uint8_t { Text = 0, ParseMcfg, FormatDmar, MemoryTypeName, PciClassName, PcieTypeName, ExtCapName, CapName, Le };

// One HwText operation.
enum class Op : uint8_t { Ch, Str, Raw, Hex, Hx, Dec, Size, End };
struct Step { Op op; uint64_t value; uint32_t digits; std::string text; };

struct Case {
    Function function = Function::Text;
    std::vector<Step> steps;
    uint32_t capacity = 0;
    Bytes data;            // ParseMcfg, FormatDmar, Le
    uint32_t bytes = 0;    // ParseMcfg, FormatDmar: declared length (same as data.size() unless a case says otherwise)
    uint32_t outCapacity = 0;  // ParseMcfg
    bool nullData = false;
    uint32_t number = 0, second = 0;  // name lookups
};

inline golden::Record& PutBytes(golden::Record& record, const Bytes& data) {
    record.U32(uint32_t(data.size()));
    for (uint8_t byte : data) record.U8(byte);
    return record;
}

// `capacity` is the text buffer's declared size; the vector may hold one guard byte after it, which is not
// part of the record.
inline golden::Record& PutText(golden::Record& record, const HwText& text, const std::vector<char>& buffer, uint32_t capacity) {
    record.Bool(text.overflow()).U32(text.length());
    // The text and its terminator, then whether every later byte is still the sentinel (so a write past
    // the terminator, or past the capacity, is visible without storing the whole 4 KiB buffer).
    const size_t used = capacity == 0 ? 0 : size_t(text.length()) + 1 < capacity ? size_t(text.length()) + 1 : capacity;
    record.U32(uint32_t(used));
    bool tailUntouched = true;
    for (size_t i = 0; i < capacity; i++) {
        if (i < used) record.U8(uint8_t(buffer[i]));
        else if (buffer[i] != SentinelChar) tailUntouched = false;
    }
    return record.Bool(tailUntouched);
}

inline golden::Record& PutString(golden::Record& record, const char* s) {
    std::string text = s;
    record.U32(uint32_t(text.size()));
    for (char ch : text) record.U8(uint8_t(ch));
    return record;
}


// A byte buffer lent to one call: its own heap copy with an optional guard byte after it. Without the
// guard it is the case's own vector, as the golden capture ran it.
constexpr uint8_t TableGuardByte = 0xa5;
constexpr char TextGuardChar = 0x3c;
constexpr uint8_t FailedMarker = 0xee;

class LentTable {
public:
    LentTable(const Bytes& source, bool null, bool guard) : storage_(source), null_(null), guard_(guard) {
        if (guard) storage_.push_back(TableGuardByte);
    }
    const uint8_t* Pointer() const {
        static const uint8_t EmptyButPresent = 0;
        if (null_) return nullptr;
        return guard_ && storage_.empty() ? &EmptyButPresent : storage_.data();
    }
private:
    Bytes storage_;
    bool null_, guard_;
};

// One call through `Implementation`, recorded. With `guard`, every buffer has one extra byte after its
// declared size that no formatter may touch, and a refused call (false) or an overrun adds a marker byte
// the golden never has; without, the call is exactly what the golden capture ran.
template <class Implementation>
golden::Record RunWith(const Case& c, bool guard) {
    golden::Record record;
    record.U8(uint8_t(c.function));
    bool wrote = true;
    switch (c.function) {
    case Function::Text: {
        std::vector<char> buffer(c.capacity + (guard ? 1 : 0), SentinelChar);
        if (guard) buffer[c.capacity] = TextGuardChar;
        HwText text = Implementation::Make(buffer.data(), c.capacity);
        record.U32(c.capacity).U32(uint32_t(c.steps.size()));
        for (const Step& s : c.steps) {
            record.U8(uint8_t(s.op)).U64(s.value).U32(s.digits).U32(uint32_t(s.text.size()));
            for (char ch : s.text) record.U8(uint8_t(ch));
            const unsigned digits = s.digits == UINT32_MAX ? 0 : s.digits;
            switch (s.op) {
            case Op::Ch: wrote &= Implementation::Ch(text, char(s.value)); break;
            case Op::Str: wrote &= Implementation::Str(text, s.text.c_str()); break;
            case Op::Raw: wrote &= Implementation::Raw(text, s.text.data(), uint32_t(s.text.size())); break;
            case Op::Hex: wrote &= Implementation::Hex(text, s.value, digits); break;
            case Op::Hx: wrote &= Implementation::Hx(text, s.value, digits); break;
            case Op::Dec: wrote &= Implementation::Dec(text, s.value); break;
            case Op::Size: wrote &= Implementation::Size(text, s.value); break;
            case Op::End: wrote &= Implementation::End(text); break;
            }
        }
        PutText(record, text, buffer, c.capacity);
        if (!wrote || (guard && buffer[c.capacity] != TextGuardChar)) record.U8(FailedMarker);
        return record;
    }
    case Function::ParseMcfg: {
        const LentTable table(c.data, c.nullData, guard);
        std::vector<HwMcfgEntry> out(c.outCapacity + (guard ? 1 : 0), HwMcfgEntry{SentinelU64, 0x5c5c, SentinelByte, SentinelByte});
        PutBytes(record, c.data).Bool(c.nullData).U32(c.bytes).U32(c.outCapacity);
        const uint32_t count = Implementation::ParseMcfg(table.Pointer(), c.bytes, out.data(), c.outCapacity);
        record.U32(count);
        for (uint32_t i = 0; i < c.outCapacity; i++) record.U64(out[i].base).U32(out[i].segment).U8(out[i].startBus).U8(out[i].endBus);
        if (guard && (out[c.outCapacity].base != SentinelU64 || out[c.outCapacity].segment != 0x5c5c ||
                      out[c.outCapacity].startBus != SentinelByte || out[c.outCapacity].endBus != SentinelByte))
            record.U8(FailedMarker);
        return record;
    }
    case Function::FormatDmar: {
        const LentTable table(c.data, c.nullData, guard);
        std::vector<char> buffer(c.capacity + (guard ? 1 : 0), SentinelChar);
        if (guard) buffer[c.capacity] = TextGuardChar;
        HwText text = Implementation::Make(buffer.data(), c.capacity);
        PutBytes(record, c.data).Bool(c.nullData).U32(c.bytes).U32(c.capacity);
        wrote = Implementation::FormatDmar(text, table.Pointer(), c.bytes);
        PutText(record, text, buffer, c.capacity);
        if (!wrote || (guard && buffer[c.capacity] != TextGuardChar)) record.U8(FailedMarker);
        return record;
    }
    case Function::MemoryTypeName: record.U32(c.number); return PutString(record, Implementation::MemoryTypeName(c.number));
    case Function::PciClassName:
        record.U8(uint8_t(c.number)).U8(uint8_t(c.second));
        return PutString(record, Implementation::PciClassName(uint8_t(c.number), uint8_t(c.second)));
    case Function::PcieTypeName: record.U32(c.number); return PutString(record, Implementation::PcieTypeName(c.number));
    case Function::ExtCapName: record.U32(c.number); return PutString(record, Implementation::ExtCapName(c.number));
    case Function::CapName: record.U32(c.number); return PutString(record, Implementation::CapName(c.number));
    case Function::Le: {
        const LentTable data(c.data, false, guard);
        PutBytes(record, c.data).U32(c.number);
        return record.U64(Implementation::Le(data.Pointer(), c.number));
    }
    }
    return record;
}


}  // namespace brook::hw_tables_corpus
