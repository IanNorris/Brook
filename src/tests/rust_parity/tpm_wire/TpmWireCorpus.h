#pragma once
// Corpus and record encoding for tpm_wire.h, shared by the golden capture
// (src/tests/goldens/capture/tpm_wire.cpp) and, later, the parity test, so a parity case and a golden
// record are the same bytes.
//
// A case is one call. Its record is: function tag (u8), every input (byte buffers as length, then the
// bytes), the outputs' starting values, the result, then the outputs after the call. Each buffer is
// allocated at exactly the size the C++ may read, so a sanitizer run of the capture or of a port
// finds an out-of-bounds read. Counts the C++ cannot take (GetLe with more than 8 bytes shifts past
// 64 bits) are not in the corpus.
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "tpm_wire.h"

namespace brook::tpm_corpus {

using Bytes = std::vector<uint8_t>;
using tpm::Property;

constexpr uint64_t CorpusSeed = 0x74706d7769726531ULL;  // "tpmwire1"
constexpr unsigned RandomCasesPerFunction = 2500;
constexpr uint32_t SentinelU32 = 0x5c5c5c5cu;
constexpr uint64_t SentinelU64 = 0x5c5c5c5c5c5c5c5cULL;
constexpr uint8_t SentinelByte = 0xa5;
constexpr uint32_t Tpm2PrefixBytes = 52;
// Offsets into a TPM2 ACPI table prefix (revision byte, control area, start method).
constexpr uint32_t Tpm2RevisionOffset = 8;
constexpr uint32_t Tpm2ControlOffset = 40;
constexpr uint32_t Tpm2StartMethodOffset = 48;
// Random byte flips per mutated command or response.
constexpr uint32_t MaxMutations = 3;

enum class Function : uint8_t {
    GetBe = 0, GetLe, PutBe, AllowedProperty, AllowedCommand, Header, MakeGet, MakeShutdown, ResponseSize,
    ParseResponse, FixedLocalityZero, ParseTpm2Prefix
};

struct Case {
    Function function = Function::GetBe;
    Bytes a, b;                 // GetBe/GetLe/PutBe/AllowedCommand/ResponseSize: a. ParseResponse: a response, b command.
    uint32_t count = 0, value = 0, size = 0, code = 0;  // PutBe: count, value. Header: size, code. MakeGet: value = property.
    uint32_t method = 0;        // FixedLocalityZero; ParseTpm2Prefix: length in `size`
    uint64_t control = 0;
};

inline golden::Record& PutBytes(golden::Record& record, const Bytes& data) {
    record.U32(uint32_t(data.size()));
    for (uint8_t byte : data) record.U8(byte);
    return record;
}

inline bool IsWriter(Function function) {
    switch (function) {
    case Function::PutBe: case Function::Header: case Function::MakeGet: case Function::MakeShutdown: return true;
    default: return false;
    }
}

// The bytes a writer is lent: PutBe takes its count, the others a whole command.
inline uint32_t WriterBytes(const Case& c) {
    switch (c.function) {
    case Function::PutBe: return c.count;
    case Function::Header: return tpm::HeaderBytes;
    case Function::MakeGet: return tpm::GetBytes;
    default: return tpm::ShutdownBytes;
    }
}

// A buffer lent to one call: its own heap copy, exactly the case's bytes, with an optional guard byte
// after them so a caller that lends one byte too many reads a value the case did not contain. An empty
// buffer still has a non-null address.
class LentBytes {
public:
    LentBytes(const Bytes& source, uint8_t guardByte, bool guard) : storage_(source) {
        if (guard) storage_.push_back(guardByte);
    }
    const uint8_t* Pointer() const {
        static const uint8_t EmptyButPresent = 0;
        return storage_.empty() ? &EmptyButPresent : storage_.data();
    }
private:
    Bytes storage_;
};
constexpr uint8_t GuardByte = 0xa5;

// The record's input part: function tag, then every input of the call.
inline golden::Record InputsRecord(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function));
    switch (c.function) {
    case Function::GetBe: case Function::GetLe: PutBytes(record, c.a).U32(c.count); break;
    case Function::AllowedProperty: record.U32(c.value); break;
    case Function::AllowedCommand: case Function::ParseTpm2Prefix: PutBytes(record, c.a).U32(c.size); break;
    case Function::ResponseSize: PutBytes(record, c.a); break;
    case Function::ParseResponse: PutBytes(record, c.a); PutBytes(record, c.b).U32(c.size); break;
    case Function::FixedLocalityZero: record.U32(c.method).U64(c.control); break;
    case Function::PutBe: record.U32(c.count).U32(c.value); break;
    case Function::Header: record.U32(c.size).U32(c.code); break;
    case Function::MakeGet: record.U32(c.value); break;
    case Function::MakeShutdown: break;
    }
    return record;
}

// The C++ original, called the way the Implementation interface of RunWith wants.
struct CppImplementation {
    static uint32_t GetBe(const uint8_t* bytes, uint32_t count) { return tpm::GetBe(bytes, count); }
    static uint64_t GetLe(const uint8_t* bytes, uint32_t count) { return tpm::GetLe(bytes, count); }
    static bool AllowedProperty(uint32_t value) { return tpm::AllowedProperty(value); }
    static bool AllowedCommand(const uint8_t* bytes, uint32_t size) { return tpm::AllowedCommand(bytes, size); }
    static bool ResponseSize(const uint8_t* bytes, uint32_t& size) { return tpm::ResponseSize(bytes, size); }
    // The original takes no command length; the facade does, and the buffers are always complete commands.
    static TpmResult ParseResponse(const uint8_t* bytes, uint32_t size, const uint8_t* command, uint32_t,
                                   uint32_t& tpmRc, uint32_t& value) {
        return tpm::ParseResponse(bytes, size, command, tpmRc, value);
    }
    static bool FixedLocalityZero(const tpm::Table& table) { return tpm::FixedLocalityZero(table); }
    static bool ParseTpm2Prefix(const uint8_t* bytes, uint32_t length, tpm::Table& table) {
        return tpm::ParseTpm2Prefix(bytes, length, table);
    }
    // The C++ writers cannot fail; the facade's bool is true for every valid call.
    static bool PutBe(uint8_t* bytes, uint32_t count, uint32_t value) { tpm::PutBe(bytes, count, value); return true; }
    static bool Header(uint8_t* bytes, uint32_t size, uint32_t code) { tpm::Header(bytes, size, code); return true; }
    static bool MakeGet(uint8_t* bytes, tpm::Property property) {
        tpm::MakeGet(*reinterpret_cast<uint8_t (*)[tpm::GetBytes]>(bytes), property);
        return true;
    }
    static bool MakeShutdown(uint8_t* bytes) {
        tpm::MakeShutdown(*reinterpret_cast<uint8_t (*)[tpm::ShutdownBytes]>(bytes));
        return true;
    }
};

// A writer call through `Implementation`: the buffer starts at a sentinel, so a byte not written shows
// as one, and (with `guard`) one more byte after it holds a value the writers never produce.
// The record is the inputs and the buffer after the call. A refused call (false) or an overrun of the
// guard byte appends a marker byte the golden never has, so either fails parity.
constexpr uint8_t WriterGuardByte = 0x3c;
constexpr uint8_t WriterFailedMarker = 0xee;

template <class Implementation>
golden::Record RunWriter(const Case& c, bool guard) {
    golden::Record record = InputsRecord(c);
    const uint32_t size = WriterBytes(c);
    Bytes out(size + (guard ? 1 : 0), SentinelByte);
    if (guard) out[size] = WriterGuardByte;
    bool wrote = false;
    switch (c.function) {
    case Function::PutBe: wrote = Implementation::PutBe(out.data(), c.count, c.value); break;
    case Function::Header: wrote = Implementation::Header(out.data(), c.size, c.code); break;
    case Function::MakeGet: wrote = Implementation::MakeGet(out.data(), Property(c.value)); break;
    default: wrote = Implementation::MakeShutdown(out.data()); break;
    }
    const bool intact = !guard || out[size] == WriterGuardByte;
    PutBytes(record, Bytes(out.begin(), out.begin() + size));
    if (!wrote || !intact) record.U8(WriterFailedMarker);
    return record;
}

// One call through `Implementation`, recorded. With `guard`, every buffer gets its own heap
// copy followed by a guard byte; without, the copy is exact (what the golden capture ran).
template <class Implementation>
golden::Record RunWith(const Case& c, bool guard) {
    if (IsWriter(c.function)) return RunWriter<Implementation>(c, guard);
    golden::Record record = InputsRecord(c);
    const LentBytes a(c.a, GuardByte, guard), b(c.b, GuardByte, guard);
    switch (c.function) {
    case Function::GetBe: return record.U32(Implementation::GetBe(a.Pointer(), c.count));
    case Function::GetLe: return record.U64(Implementation::GetLe(a.Pointer(), c.count));
    case Function::AllowedProperty: return record.Bool(Implementation::AllowedProperty(c.value));
    case Function::AllowedCommand: return record.Bool(Implementation::AllowedCommand(a.Pointer(), c.size));
    case Function::ResponseSize: {
        uint32_t size = SentinelU32;
        const bool ok = Implementation::ResponseSize(a.Pointer(), size);
        return record.Bool(ok).U32(size);
    }
    case Function::ParseResponse: {
        uint32_t tpmRc = SentinelU32, value = SentinelU32;
        const TpmResult result = Implementation::ParseResponse(a.Pointer(), c.size, b.Pointer(), uint32_t(c.b.size()), tpmRc, value);
        return record.U8(uint8_t(result)).U32(tpmRc).U32(value);
    }
    case Function::FixedLocalityZero: return record.Bool(Implementation::FixedLocalityZero(tpm::Table{c.method, c.control}));
    case Function::ParseTpm2Prefix: {
        tpm::Table table{uint32_t(SentinelU32), SentinelU64};
        const bool ok = Implementation::ParseTpm2Prefix(a.Pointer(), c.size, table);
        return record.Bool(ok).U32(table.method).U64(table.control);
    }
    default: return record;  // the writers returned above
    }
}

// Readers of a record's inputs (the outputs after them are ignored), for golden replay.
template <class Reader>
Bytes ReadBytes(Reader& reader) {
    const uint32_t length = reader.U32();
    Bytes data;
    for (uint32_t i = 0; i < length; i++) data.push_back(reader.U8());
    return data;
}

template <class Reader>
Case DecodeCase(Reader& reader) {
    Case c;
    c.function = Function(reader.U8());
    switch (c.function) {
    case Function::GetBe: case Function::GetLe: c.a = ReadBytes(reader); c.count = reader.U32(); break;
    case Function::AllowedProperty: c.value = reader.U32(); break;
    case Function::AllowedCommand: case Function::ParseTpm2Prefix: c.a = ReadBytes(reader); c.size = reader.U32(); break;
    case Function::ResponseSize: c.a = ReadBytes(reader); break;
    case Function::ParseResponse: c.a = ReadBytes(reader); c.b = ReadBytes(reader); c.size = reader.U32(); break;
    case Function::FixedLocalityZero: c.method = reader.U32(); c.control = reader.U64(); break;
    case Function::PutBe: c.count = reader.U32(); c.value = reader.U32(); break;
    case Function::Header: c.size = reader.U32(); c.code = reader.U32(); break;
    case Function::MakeGet: c.value = reader.U32(); break;
    case Function::MakeShutdown: break;
    }
    return c;
}

// The golden capture: every function, run on the C++ with exact-size buffers.
inline golden::Record Run(const Case& c) { return RunWith<CppImplementation>(c, false); }

// ---- builders ----

inline Bytes GetCommand(Property property) {
    uint8_t bytes[tpm::GetBytes];
    tpm::MakeGet(bytes, property);
    return Bytes(bytes, bytes + tpm::GetBytes);
}
inline Bytes ShutdownCommand() {
    uint8_t bytes[tpm::ShutdownBytes];
    tpm::MakeShutdown(bytes);
    return Bytes(bytes, bytes + tpm::ShutdownBytes);
}
inline void PutBe32(Bytes& b, size_t at, uint32_t v) { for (int i = 0; i < 4; i++) b[at + i] = uint8_t(v >> (8 * (3 - i))); }

// A response of `size` bytes: no-session tag, advertised length, response code, and for a property
// response the capability body (more-data flag, capability, one property, its tag and value).
inline Bytes Response(uint32_t advertised, uint32_t rc, uint32_t size, uint8_t more, uint32_t capability, uint32_t count,
                      uint32_t tag, uint32_t value) {
    Bytes r(size, 0);
    if (size >= 2) { r[0] = 0x80; r[1] = 0x01; }
    if (size >= 6) PutBe32(r, 2, advertised);
    if (size >= 10) PutBe32(r, 6, rc);
    if (size >= 11) r[10] = more;
    if (size >= 15) PutBe32(r, 11, capability);
    if (size >= 19) PutBe32(r, 15, count);
    if (size >= 23) PutBe32(r, 19, tag);
    if (size >= 27) PutBe32(r, 23, value);
    return r;
}

inline Bytes Tpm2Prefix(uint8_t revision, uint32_t method, uint64_t control) {
    Bytes t(Tpm2PrefixBytes, 0);
    t[Tpm2RevisionOffset] = revision;
    for (int i = 0; i < 8; i++) t[Tpm2ControlOffset + i] = uint8_t(control >> (8 * i));
    for (int i = 0; i < 4; i++) t[Tpm2StartMethodOffset + i] = uint8_t(method >> (8 * i));
    return t;
}

inline std::vector<uint32_t> EdgeU32() {
    return {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 21, 22, 23, 26, 27, 28, 0x7f, 0x80, 0xff, 0x100, 0x104, 0x105, 0x106, 0x10a, 0x10b,
            0x10c, 0x10d, 0x145, 0x146, 0x17a, 0x17b, 0x1ff, 0x200, 0x201, 0x202, 0x20d, 0x20e, 0x20f, 0x210, 0x211, 0x212,
            0x8001, 0x8002, 0x8000, 0xffff, 0x10000, 0x7fffffffu, 0x80000000u, 0xfffffffeu, 0xffffffffu};
}
inline std::vector<uint64_t> EdgeU64() {
    return {0, 1, 0xfed3ffff, 0xfed40000ull, 0xfed40001ull, 0xfed4003full, 0xfed40040ull, 0xfed40041ull, 0xfed40100ull,
            0x100000000ull, 0xfed4000000000000ull, ~uint64_t{0} - 1, ~uint64_t{0}};
}

template <class Visit>
void ForEachCase(Visit visit) {
    using namespace brook::tpm;
    golden::SplitMix64 random(CorpusSeed);
    Case c;
    // Integer helpers: counts to 8 over edge and random bytes (GetLe stops at 8 bytes by construction).
    for (Function function : {Function::GetBe, Function::GetLe}) {
        c.function = function;
        for (uint32_t count = 0; count <= 8; count++) {
            for (unsigned variant = 0; variant < 4; variant++) {
                c.a.assign(count, variant == 0 ? 0 : variant == 1 ? 0xff : variant == 2 ? 0x80 : 0x01);
                c.count = count;
                visit(c);
            }
            for (unsigned i = 0; i < RandomCasesPerFunction / 20; i++) {
                c.a.assign(count, 0);
                for (auto& byte : c.a) { const uint32_t draw = random.NextU32(); byte = uint8_t(draw); }
                c.count = count;
                visit(c);
            }
        }
    }
    c = Case{};
    c.function = Function::PutBe;
    for (uint32_t count = 0; count <= 8; count++)
        for (uint32_t value : EdgeU32()) { c.count = count; c.value = value; visit(c); }
    for (unsigned i = 0; i < RandomCasesPerFunction / 20; i++) {
        c.count = uint32_t(random.NextBelow(9));
        c.value = random.NextU32();
        visit(c);
    }
    c = Case{};
    c.function = Function::AllowedProperty;
    for (uint32_t value = 0; value <= 0x400; value++) { c.value = value; visit(c); }
    for (uint32_t value : EdgeU32()) { c.value = value; visit(c); }
    for (unsigned i = 0; i < RandomCasesPerFunction / 4; i++) { c.value = random.NextU32(); visit(c); }

    // Commands: the two real ones, every byte edited, then wrong sizes and random edits.
    c = Case{};
    c.function = Function::AllowedCommand;
    std::vector<Bytes> commands = {GetCommand(Property::Manufacturer), GetCommand(Property::LockoutRecovery), ShutdownCommand()};
    for (Property property : {Property::Firmware1, Property::Firmware2, Property::Permanent, Property::StartupClear,
                              Property::LockoutCounter, Property::MaxAuthFail, Property::LockoutInterval})
        commands.push_back(GetCommand(property));
    for (const Bytes& command : commands) {
        c.a = command; c.size = uint32_t(command.size()); visit(c);
        for (size_t offset = 0; offset < command.size(); offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{0x7f}, uint8_t{0x80}, uint8_t{0xff}, uint8_t(command[offset] ^ 1), uint8_t(command[offset] + 1)}) {
                c.a = command; c.a[offset] = value; c.size = uint32_t(c.a.size()); visit(c);
            }
        // The size argument disagrees with the buffer (the C++ reads only what the size selects).
        for (uint32_t size : {0u, 1u, 11u, 12u, 13u, 21u, 22u, 23u}) {
            c.a = command;
            c.a.resize(size > c.a.size() ? size : c.a.size(), 0);  // keep the buffer big enough for any size the C++ accepts
            c.size = size;
            visit(c);
        }
    }
    for (unsigned i = 0; i < RandomCasesPerFunction; i++) {
        const uint32_t pick = uint32_t(random.NextBelow(commands.size()));
        c.a = commands[pick];
        const uint32_t mutations = 1 + uint32_t(random.NextBelow(MaxMutations));
        for (uint32_t m = 0; m < mutations; m++) {
            const uint32_t offset = uint32_t(random.NextBelow(c.a.size()));
            const uint32_t draw = random.NextU32();
            c.a[offset] = uint8_t(draw);
        }
        c.size = uint32_t(c.a.size());
        visit(c);
    }

    c = Case{};
    c.function = Function::Header;
    for (uint32_t size : EdgeU32()) for (uint32_t code : {0u, 0x145u, 0x17au, 0xffffffffu}) { c.size = size; c.code = code; visit(c); }
    for (unsigned i = 0; i < RandomCasesPerFunction / 10; i++) { c.size = random.NextU32(); c.code = random.NextU32(); visit(c); }
    c = Case{};
    c.function = Function::MakeGet;
    for (uint32_t value : EdgeU32()) { c.value = value; visit(c); }
    for (uint32_t value = 0x100; value <= 0x220; value++) { c.value = value; visit(c); }
    c.function = Function::MakeShutdown;
    visit(c);

    // Responses. ResponseSize reads at least six bytes.
    c = Case{};
    c.function = Function::ResponseSize;
    for (uint32_t advertised : EdgeU32())
        for (uint32_t tag : {0x8001u, 0x8002u, 0x8000u, 0x0001u, 0u}) {
            c.a = Response(advertised, 0, 10, 0, 0, 0, 0, 0);
            c.a[0] = uint8_t(tag >> 8); c.a[1] = uint8_t(tag);
            visit(c);
        }
    // ParseResponse: shutdown and property commands × responses of every length around the limits,
    // advertised lengths that agree or not, return codes, and each body field wrong in turn.
    c = Case{};
    c.function = Function::ParseResponse;
    for (const Bytes& command : commands) {
        const uint32_t property = uint32_t(command.size()) == GetBytes ? uint32_t(command[14]) << 24 | uint32_t(command[15]) << 16 | uint32_t(command[16]) << 8 | command[17] : 0;
        c.b = command;
        for (uint32_t size : {0u, 1u, 5u, 6u, 9u, 10u, 11u, 12u, 22u, 26u, 27u, 28u, 30u})
            for (uint32_t advertised : {0u, 9u, 10u, 11u, 12u, 26u, 27u, 28u, 0xffffffffu, size})
                for (uint32_t rc : {0u, 1u, 0x100u, 0x101u, 0x9a2u, 0xffffffffu}) {
                    c.a = Response(advertised, rc, size, 0, 6, 1, property, 0x12345678u);
                    c.size = size;
                    visit(c);
                }
        const Bytes good = Response(27, 0, 27, 0, 6, 1, property, 0xdeadbeefu);
        c.a = good; c.size = 27; visit(c);
        for (size_t offset = 0; offset < good.size(); offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{0x80}, uint8_t{0xff}, uint8_t(good[offset] ^ 1)}) {
                c.a = good; c.a[offset] = value; c.size = 27; visit(c);
            }
        const Bytes ok10 = Response(10, 0, 10, 0, 0, 0, 0, 0);
        c.a = ok10; c.size = 10; visit(c);
        for (size_t offset = 0; offset < ok10.size(); offset++)
            for (uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{0xff}}) { c.a = ok10; c.a[offset] = value; c.size = 10; visit(c); }
    }
    for (unsigned i = 0; i < RandomCasesPerFunction; i++) {
        const uint32_t pick = uint32_t(random.NextBelow(commands.size()));
        c.b = commands[pick];
        const uint32_t property = uint32_t(c.b.size()) == GetBytes ? uint32_t(c.b[14]) << 24 | uint32_t(c.b[15]) << 16 | uint32_t(c.b[16]) << 8 | c.b[17] : 0;
        const uint32_t sizePick = uint32_t(random.NextBelow(4));
        const uint32_t size = sizePick == 0 ? 10 : sizePick == 1 ? 27 : uint32_t(random.NextBelow(32));
        const uint32_t rcPick = uint32_t(random.NextBelow(4));
        const uint32_t rcDraw = random.NextU32();
        c.a = Response(size, rcPick == 0 ? rcDraw : 0, size, uint8_t(random.NextBelow(3)), 6, 1, property, random.NextU32());
        const uint32_t mutations = uint32_t(random.NextBelow(3));
        for (uint32_t m = 0; m < mutations && !c.a.empty(); m++) {
            const uint32_t offset = uint32_t(random.NextBelow(c.a.size()));
            const uint32_t draw = random.NextU32();
            c.a[offset] = uint8_t(draw);
        }
        c.size = uint32_t(c.a.size());
        visit(c);
    }

    // The fixed locality-zero aperture.
    c = Case{};
    c.function = Function::FixedLocalityZero;
    for (uint32_t method : {0u, 1u, 2u, 5u, 6u, 7u, 8u, 0x100u, 0xffffffffu})
        for (uint64_t control : EdgeU64()) { c.method = method; c.control = control; visit(c); }
    // The ACPI TPM2 prefix: length, revision and the method and control fields at their offsets.
    c = Case{};
    c.function = Function::ParseTpm2Prefix;
    for (uint32_t length : {0u, 1u, 51u, 52u, 53u, 0xffffffffu})
        for (uint8_t revision : {uint8_t{0}, uint8_t{2}, uint8_t{3}, uint8_t{4}, uint8_t{6}, uint8_t{7}, uint8_t{0xff}})
            for (uint32_t method : {0u, 2u, 6u, 7u, 0xffffffffu})
                for (uint64_t control : {uint64_t{0}, uint64_t{0xfed40000}, uint64_t{0xfed40040}, ~uint64_t{0}}) {
                    c.a = Tpm2Prefix(revision, method, control);
                    c.size = length;
                    visit(c);
                }
    for (unsigned i = 0; i < RandomCasesPerFunction / 4; i++) {
        c.a.assign(Tpm2PrefixBytes, 0);
        for (auto& byte : c.a) { const uint32_t draw = random.NextU32(); byte = uint8_t(draw); }
        c.a[Tpm2RevisionOffset] = uint8_t(random.NextBelow(9));
        const bool exact = random.NextBelow(4) != 0;
        c.size = exact ? Tpm2PrefixBytes : uint32_t(random.NextBelow(80));
        visit(c);
    }
}

}  // namespace brook::tpm_corpus
