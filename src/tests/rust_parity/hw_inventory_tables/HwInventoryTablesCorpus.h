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

// The C++ original, called the way the Implementation interface of RunWith wants. Each text operation
// returns true: the C++ writer cannot refuse (the facade's bool is false only for a refused call).
struct CppImplementation {
    static HwText Make(char* buffer, uint32_t capacity) { return HwText(buffer, capacity); }
    static bool Ch(HwText& t, char c) { t.ch(c); return true; }
    static bool Str(HwText& t, const char* s) { t.str(s); return true; }
    static bool Raw(HwText& t, const char* s, uint32_t n) { t.raw(s, n); return true; }
    static bool Hex(HwText& t, uint64_t v, unsigned digits) { t.hex(v, digits); return true; }
    static bool Hx(HwText& t, uint64_t v, unsigned digits) { t.hx(v, digits); return true; }
    static bool Dec(HwText& t, uint64_t v) { t.dec(v); return true; }
    static bool Size(HwText& t, uint64_t v) { t.size(v); return true; }
    static bool End(HwText& t) { t.end(); return true; }
    static uint32_t ParseMcfg(const uint8_t* table, uint32_t bytes, HwMcfgEntry* out, uint32_t capacity) {
        return HwParseMcfg(table, bytes, out, capacity);
    }
    static bool FormatDmar(HwText& t, const uint8_t* table, uint32_t bytes) { HwFormatDmar(t, table, bytes); return true; }
    static const char* MemoryTypeName(uint32_t type) { return HwMemoryTypeName(type); }
    static const char* PciClassName(uint8_t cls, uint8_t sub) { return HwPciClassName(cls, sub); }
    static const char* PcieTypeName(uint32_t type) { return HwPcieTypeName(type); }
    static const char* ExtCapName(uint32_t id) { return HwExtCapName(id); }
    static const char* CapName(uint32_t id) { return HwCapName(id); }
    static uint64_t Le(const uint8_t* p, uint32_t n) { return HwLe(p, n); }
};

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

inline golden::Record Run(const Case& c) { return RunWith<CppImplementation>(c, false); }

// ---- table builders ----

inline void Put(Bytes& b, std::initializer_list<uint8_t> bytes) { b.insert(b.end(), bytes); }

inline Bytes McfgTable(uint32_t entries) {
    Bytes t(McfgHeaderBytes, 0);
    t[4] = uint8_t(McfgHeaderBytes + entries * McfgEntryBytes);
    for (uint32_t i = 0; i < entries; i++) {
        const uint64_t base = 0xe0000000ull + uint64_t(i) * 0x10000000ull;
        for (int k = 0; k < 8; k++) t.push_back(uint8_t(base >> (8 * k)));
        t.push_back(uint8_t(i)); t.push_back(0);        // segment
        t.push_back(uint8_t(i * 16)); t.push_back(uint8_t(i * 16 + 15));  // start and end bus
        t.insert(t.end(), 4, 0);
    }
    return t;
}

// DMAR header (host address width 39, flags as given) followed by the given remapping structures.
inline Bytes DmarTable(uint8_t flags, const Bytes& body) {
    Bytes t(DmarHeaderBytes, 0);
    t[36] = 38;
    t[37] = flags;
    t.insert(t.end(), body.begin(), body.end());
    return t;
}

inline Bytes DmarBodyFull() {
    Bytes b;
    Put(b, {0, 0, 24, 0, 0, 0, 0, 0, 0x00, 0x00, 0xd9, 0xfe, 0, 0, 0, 0, 1, 8, 0, 0, 0, 0, 2, 0});                  // DRHD with an endpoint scope
    Put(b, {0, 0, 16, 0, 1, 0, 0, 0, 0x00, 0x10, 0xd9, 0xfe, 0, 0, 0, 0});                                        // DRHD include-all
    Put(b, {1, 0, 32, 0, 0, 0, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0, 0, 0xff, 0xff, 0x9f, 0x3e, 0, 0, 0, 0,
            1, 8, 0, 0, 0, 0, 0x14, 0});                                                                           // RMRR
    Put(b, {2, 0, 8, 0, 1, 0, 3, 0});                                                                              // ATSR without scopes
    Put(b, {2, 0, 20, 0, 1, 0, 3, 0, 2, 12, 0, 0, 5, 7, 0x1c, 3, 0x1d, 4, 0, 0});                                  // ATSR with bridge scope, two path entries
    Put(b, {3, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0xd9, 0xfe, 0, 0, 0, 0, 7, 0, 0, 0});                                  // RHSA
    Put(b, {4, 0, 16, 0, 0, 0, 0, 5, 'A', 'C', 'P', 'I', '\x01', 'x', 0xff, 'z'});                               // ANDD with unprintable name bytes
    Put(b, {5, 0, 12, 0, 0, 0, 0, 0, 1, 2, 3, 4});                                                                 // type 5 (SATC-like): generic
    Put(b, {0, 0, 40, 0, 0, 0, 0, 0, 0, 0, 0xda, 0xfe, 0, 0, 0, 0,
            3, 8, 0, 0, 1, 0, 0x1f, 7, 4, 8, 0, 0, 2, 0, 0x1e, 6, 9, 6, 0, 0, 0, 0, 0, 0});                       // DRHD with ioapic, hpet and an unknown scope type
    return b;
}

inline const std::vector<uint64_t>& EdgeU64() {
    static const std::vector<uint64_t> v = {0, 1, 9, 10, 15, 16, 17, 99, 100, 255, 256, 999, 1000, 1023, 1024, 1025, 4095, 4096, 4097,
        0xffff, 0x10000, 0xfffff, 0x100000, 0xffffffffull, 0x100000000ull, 0x40000000ull, 0x10000000000ull,
        0x10000000001ull, 0x400000000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~uint64_t{0} - 1, ~uint64_t{0}};
    return v;
}

template <class Visit>
void ForEachCase(Visit visit) {
    golden::SplitMix64 random(CorpusSeed);
    Case c;

    // ---- HwText on its own ----
    c.function = Function::Text;
    const std::vector<uint32_t> capacities = {0, 1, 2, 3, 4, 5, 8, 9, 16, 17, 18, 24, 25, 32, 64, FullCapacity};
    const std::vector<std::string> strings = {"", "a", "0123456789", "tab\there", "bell\a\x7f\x80\xff", "\x1f ~\x7e\x7f"};
    for (uint32_t capacity : capacities) {
        c.capacity = capacity;
        for (uint64_t value : EdgeU64())
            for (Op op : {Op::Hex, Op::Hx, Op::Dec, Op::Size}) {
                for (uint32_t digits : {UINT32_MAX, 0u, 1u, 4u, 8u, 16u, 17u, 20u}) {
                    if ((op == Op::Dec || op == Op::Size) && digits != UINT32_MAX) continue;
                    c.steps = {{op, value, digits, ""}, {Op::End, 0, 0, ""}};
                    visit(c);
                }
            }
        for (const std::string& s : strings) {
            c.steps = {{Op::Str, 0, 0, s}, {Op::End, 0, 0, ""}};
            visit(c);
            c.steps = {{Op::Raw, 0, 0, s}, {Op::Ch, 'Z', 0, ""}};
            visit(c);
        }
        for (uint32_t ch : {0u, 1u, 0x41u, 0x7fu, 0x80u, 0xffu}) { c.steps = {{Op::Ch, ch, 0, ""}, {Op::Ch, ch, 0, ""}}; visit(c); }
    }
    // Random sequences of operations.
    for (unsigned i = 0; i < RandomCasesPerFunction; i++) {
        c.capacity = capacities[random.NextBelow(capacities.size())];
        c.steps.clear();
        const uint32_t length = 1 + uint32_t(random.NextBelow(8));
        for (uint32_t k = 0; k < length; k++) {
            const Op op = Op(random.NextBelow(8));
            const uint64_t pick = random.NextBelow(EdgeU64().size());
            const uint64_t draw = random.Next();
            const uint32_t digitPick = uint32_t(random.NextBelow(4));
            const uint32_t stringPick = uint32_t(random.NextBelow(strings.size()));
            const uint64_t value = random.NextBelow(3) == 0 ? draw : EdgeU64()[pick];
            c.steps.push_back({op, value, digitPick == 0 ? UINT32_MAX : digitPick * 4, strings[stringPick]});
        }
        visit(c);
    }

    // ---- MCFG ----
    c = Case{};
    c.function = Function::ParseMcfg;
    for (uint32_t entries : {0u, 1u, 2u, 4u}) {
        const Bytes base = McfgTable(entries);
        for (uint32_t length : {0u, 1u, 43u, 44u, 45u, 59u, 60u, 61u, 75u, 76u, 77u, 108u, uint32_t(base.size())}) {
            c.data = base;
            c.data.resize(length, 0);
            c.bytes = length;
            for (uint32_t outCapacity : {0u, 1u, 2u, 3u, 8u}) { c.outCapacity = outCapacity; visit(c); }
        }
        c.data = base; c.bytes = uint32_t(base.size()); c.outCapacity = 8;
        c.nullData = true; visit(c); c.nullData = false;
        // End bus below start bus is skipped; edit each entry byte of the first entry.
        for (uint32_t offset = McfgHeaderBytes; offset < base.size() && offset < McfgHeaderBytes + McfgEntryBytes; offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{0x7f}, uint8_t{0x80}, uint8_t{0xff}}) {
                c.data = base; c.data[offset] = value; c.bytes = uint32_t(c.data.size()); visit(c);
            }
    }
    for (unsigned i = 0; i < RandomCasesPerFunction / 3; i++) {
        const uint32_t entries = uint32_t(random.NextBelow(5));
        c.data = McfgTable(entries);
        const uint32_t edits = uint32_t(random.NextBelow(4));
        for (uint32_t e = 0; e < edits && !c.data.empty(); e++) {
            const uint32_t offset = uint32_t(random.NextBelow(c.data.size()));
            const uint32_t draw = random.NextU32();
            c.data[offset] = uint8_t(draw);
        }
        c.bytes = uint32_t(c.data.size());
        c.outCapacity = uint32_t(random.NextBelow(6));
        visit(c);
    }

    // ---- DMAR ----
    c = Case{};
    c.function = Function::FormatDmar;
    const Bytes full = DmarTable(0x07, DmarBodyFull());
    std::vector<Bytes> templates = {DmarTable(0, {}), DmarTable(0x05, {}), DmarTable(0x02, DmarBodyFull()), full};
    for (size_t templateIndex = 0; templateIndex < templates.size(); templateIndex++) {
        const Bytes& table = templates[templateIndex];
        c.data = table; c.bytes = uint32_t(table.size());
        // Output capacity swept over every value that matters, including one past the full text.
        c.capacity = 0;
        std::vector<char> probe(FullCapacity);
        HwText measured(probe.data(), FullCapacity);
        HwFormatDmar(measured, table.data(), uint32_t(table.size()));
        // Capacities: every value up to 64, then the boundaries around each line end (where one more byte
        // lets the next line start or the terminator fit), and around the full text.
        std::vector<uint32_t> sweep;
        for (uint32_t capacity = 0; capacity <= SweepAllUpTo; capacity++) sweep.push_back(capacity);
        for (uint32_t at = 0; at < measured.length(); at++)
            if (probe[at] == '\n')
                for (uint32_t delta : {0u, 1u, 2u, 3u}) sweep.push_back(at + delta - 1);
        for (uint32_t delta = 0; delta <= SweepExtra + 1; delta++) sweep.push_back(measured.length() - 1 + delta);
        for (uint32_t capacity : sweep) {
            if (capacity > measured.length() + SweepExtra) continue;
            c.capacity = capacity;
            visit(c);
        }
        c.capacity = FullCapacity;
        c.nullData = true; visit(c); c.nullData = false;
        // Truncated inputs: every length up to the table size.
        // (every length up to 64, then one either side of every structure start; the 16-byte units after
        // the header give the structure boundaries of the templates).
        for (uint32_t length = 0; length <= table.size(); length++) {
            if (length > SweepAllUpTo && length % 4 > 1 && length + 1 != table.size()) continue;
            c.data = Bytes(table.begin(), table.begin() + length); c.bytes = length; c.capacity = FullCapacity; visit(c);
        }
        // Every byte edited.
        // (the two small templates have no structures; the one with flags 0x02 repeats the full body)
        for (size_t offset = 0; offset < table.size() && templateIndex != 2 && table.size() > DmarHeaderBytes; offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{0xff}}) {
                c.data = table; c.data[offset] = value; c.bytes = uint32_t(table.size()); c.capacity = FullCapacity; visit(c);
            }
    }
    for (unsigned i = 0; i < RandomCasesPerFunction; i++) {
        c.data = full;
        const uint32_t edits = 1 + uint32_t(random.NextBelow(4));
        for (uint32_t e = 0; e < edits; e++) {
            const uint32_t offset = uint32_t(random.NextBelow(c.data.size()));
            const uint32_t draw = random.NextU32();
            c.data[offset] = uint8_t(draw);
        }
        const uint32_t cut = uint32_t(random.NextBelow(c.data.size() + 1));
        if (random.NextBelow(3) == 0) c.data.resize(cut);
        c.bytes = uint32_t(c.data.size());
        const uint32_t capacityPick = uint32_t(random.NextBelow(4));
        c.capacity = capacityPick == 0 ? uint32_t(random.NextBelow(200)) : FullCapacity;
        visit(c);
    }

    // ---- name lookups and HwLe ----
    c = Case{};
    c.function = Function::MemoryTypeName;
    for (uint32_t type = 0; type < 20; type++) { c.number = type; visit(c); }
    for (uint32_t type : {0x7fffffffu, 0x80000000u, 0xffffffffu}) { c.number = type; visit(c); }
    c.function = Function::PciClassName;
    for (uint32_t cls = 0; cls < 256; cls++)
        for (uint32_t sub : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 8u, 0x80u, 0xffu}) { c.number = cls; c.second = sub; visit(c); }
    c.function = Function::PcieTypeName;
    for (uint32_t type = 0; type < 20; type++) { c.number = type; visit(c); }
    c.number = 0xffffffffu; visit(c);
    for (Function function : {Function::ExtCapName, Function::CapName}) {
        c.function = function;
        for (uint32_t id = 0; id < 0x40; id++) { c.number = id; visit(c); }
        for (uint32_t id : {0x7fu, 0x80u, 0xffu, 0x100u, 0xffffu, 0xffffffffu}) { c.number = id; visit(c); }
    }
    c = Case{};
    c.function = Function::Le;
    for (uint32_t count = 0; count <= 8; count++)
        for (unsigned variant = 0; variant < 3; variant++) {
            c.data.assign(count, variant == 0 ? 0 : variant == 1 ? 0xff : 0x81);
            c.number = count;
            visit(c);
        }
}

}  // namespace brook::hw_tables_corpus
