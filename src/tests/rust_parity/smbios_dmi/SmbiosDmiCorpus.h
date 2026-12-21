#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "GoldenWriter.h"
#include "smbios_dmi.h"

namespace brook::smbios_corpus {
using golden::Record;
using Buffer = std::vector<uint8_t>;
constexpr uint64_t CorpusSeed = 0x736d62696f73646dULL;
constexpr unsigned CaptureCases = 512;
enum class Function : uint8_t { Entry, Table, Field, Revision };
struct Case {
    Function function = Function::Table;
    Buffer bytes;
    uint16_t count = 0;
    bool absent = false;
    bool expectedAbsent = false;
    std::string value, expected;
};

inline void Structure(Buffer& table, Buffer formatted, const std::vector<std::string>& strings) {
    table.insert(table.end(), formatted.begin(), formatted.end());
    for (const auto& text : strings) {
        table.insert(table.end(), text.begin(), text.end());
        table.push_back(0);
    }
    if (strings.empty()) table.push_back(0);
    table.push_back(0);
}

inline Buffer LaptopTable(const std::string& product = "XPS 13 9343", const std::string& bios = "A15") {
    Buffer table;
    Structure(table, {0, 0x18, 0, 0, 1, 2, 0, 0xf0, 3, 0x7f, 0x80, 0x98, 0x8b, 0x7f, 1, 0, 0, 0, 0, 0, 0x41, 0x0f, 0xff, 0xff},
              {"Dell Inc.", bios, "01/23/2018"});
    Structure(table, {1, 0x1b, 1, 0, 1, 2, 3, 4, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 6, 5, 6},
              {"Dell Inc.   ", product, "  ", "SERIAL", "SKU", "Laptop"});
    Structure(table, {2, 0x0f, 2, 0, 1, 2, 3, 4, 5, 0, 0, 0, 0, 0, 0}, {"Dell Inc.", "0310JH", "A00", "BOARDSN", "asset"});
    Structure(table, {32, 0x0b, 3, 0, 0, 0, 0, 0, 0, 0, 0}, {});
    Structure(table, {127, 4, 4, 0}, {});
    return table;
}

inline void Checksum(Buffer& bytes, size_t start, size_t length, size_t field) {
    bytes[field] = 0;
    uint8_t sum = 0;
    for (size_t i = start; i < start + length; ++i) sum = uint8_t(sum + bytes[i]);
    bytes[field] = uint8_t(-sum);
}
inline Buffer Entry(bool newer) {
    Buffer bytes(newer ? 0x18 : 0x1f);
    if (newer) {
        std::memcpy(bytes.data(), "_SM3_", 5);
        bytes[6] = 0x18; bytes[7] = 3; bytes[0x0d] = 0x10;
        const uint64_t address = 0x1234567000ULL;
        for (unsigned i = 0; i < 8; ++i) bytes[0x10 + i] = uint8_t(address >> (8 * i));
        Checksum(bytes, 0, bytes.size(), 5);
    } else {
        std::memcpy(bytes.data(), "_SM_", 4);
        bytes[5] = 0x1f; bytes[6] = 2; bytes[7] = 8;
        std::memcpy(bytes.data() + 0x10, "_DMI_", 5);
        bytes[0x16] = 0x34; bytes[0x17] = 0x12;
        bytes[0x19] = 0xf0; bytes[0x1a] = 0x0e; bytes[0x1c] = 5;
        Checksum(bytes, 0x10, 0x0f, 0x15);
        Checksum(bytes, 0, bytes.size(), 4);
    }
    return bytes;
}

inline Record& Bytes(Record& record, const Buffer& bytes) {
    record.U32(uint32_t(bytes.size()));
    for (auto byte : bytes) record.U8(byte);
    return record;
}
inline Record Inputs(const Case& c) {
    Record r;
    r.U8(uint8_t(c.function)).Bool(c.absent).Bool(c.expectedAbsent).U32(c.count);
    Bytes(r, c.bytes);
    Bytes(r, Buffer(c.value.begin(), c.value.end()));
    Bytes(r, Buffer(c.expected.begin(), c.expected.end()));
    return r;
}
inline void EncodeEntry(Record& r, const SmbiosEntry& e) {
    r.U64(e.tableAddress).U32(e.tableBytes).U32(e.structureCount).U8(e.major).U8(e.minor).Bool(e.is64);
}
inline void EncodeTable(Record& r, const DmiInfo& d) {
    r.Bool(d.valid).U8(d.smbiosMajor).U8(d.smbiosMinor);
    for (const char* field : {d.biosVendor, d.biosVersion, d.biosDate, d.sysVendor, d.productName, d.productVersion, d.boardVendor, d.boardName})
        for (unsigned i = 0; i < DmiFieldBytes; ++i) r.U8(uint8_t(field[i]));
}
struct Cpp {
    static bool ParseEntry(const uint8_t* bytes, size_t size, SmbiosEntry& out) { return SmbiosParseEntry(bytes, size, out); }
    static bool ParseTable(const uint8_t* bytes, size_t size, uint16_t count, DmiInfo& out) { return SmbiosParseTable(bytes, size, count, out); }
    static bool Field(const char* value, const char* expected) { return DmiFieldIs(value, expected); }
    static bool Revision(const char* value, uint32_t& revision) { return DmiDellBiosRevision(value, revision); }
};
template<class Implementation> Record Run(const Case& c) {
    Record record = Inputs(c);
    const uint8_t* bytes = c.absent ? nullptr : c.bytes.data();
    const char* value = c.absent ? nullptr : c.value.c_str();
    const char* expected = c.expectedAbsent ? nullptr : c.expected.c_str();
    switch (c.function) {
    case Function::Entry: {
        SmbiosEntry out{}; out.major = 9; out.tableAddress = 1;
        record.Bool(Implementation::ParseEntry(bytes, c.bytes.size(), out)); EncodeEntry(record, out); break;
    }
    case Function::Table: {
        DmiInfo out{}; out.valid = true; out.biosVendor[0] = 'x'; out.smbiosMajor = 9;
        record.Bool(Implementation::ParseTable(bytes, c.bytes.size(), c.count, out)); EncodeTable(record, out); break;
    }
    case Function::Field: record.Bool(Implementation::Field(value, expected)); break;
    case Function::Revision: {
        uint32_t revision = 99;
        record.Bool(Implementation::Revision(value, revision)).U32(revision); break;
    }
    }
    return record;
}

template<class Visit> void Edges(Visit visit) {
    Case c;
    c.function = Function::Entry;
    for (bool newer : {false, true}) {
        c.bytes = Entry(newer); visit(c);
        c.absent = true; visit(c); c.absent = false;
        for (size_t length = 0; length < c.bytes.size(); ++length) {
            Case cut = c; cut.bytes.resize(length); visit(cut);
        }
        c.bytes[1] ^= 1; visit(c);
    }
    c.bytes = Entry(false); c.bytes[5] = 0x1e; Checksum(c.bytes, 0, 0x1e, 4); visit(c);
    c.bytes = Entry(false); c.bytes[0x18] ^= 1; visit(c); Checksum(c.bytes, 0, 0x1f, 4); visit(c);
    c.bytes = Entry(false); c.bytes[6] ^= 1; visit(c);
    c.bytes = Entry(true); c.bytes[0x11] ^= 0xff; visit(c);
    c = Case{}; c.bytes = LaptopTable(); visit(c);
    for (uint16_t count : {1, 2, 3, 5, 6}) { c.count = count; visit(c); }
    c.count = 0;
    for (size_t length = 0; length < c.bytes.size(); ++length) {
        Case cut = c; cut.bytes.resize(length); visit(cut);
    }
    c.absent = true; visit(c); c.absent = false;
    c.bytes = LaptopTable("XPS 13 9343 "); visit(c);
    c.bytes = LaptopTable("XPS 13 93430"); visit(c);
    c.bytes.clear(); Structure(c.bytes, {1, 8, 1, 0, 1, 7, 0, 0}, {"Vendor"}); visit(c);
    c.bytes.clear(); Structure(c.bytes, {1, 8, 1, 0, 1, 0, 0, 0}, {"Bad\x01Name"}); visit(c);
    c.bytes = {1, 2, 0, 0, 0, 0}; visit(c);
    c.bytes.clear(); Structure(c.bytes, {1, 8, 1, 0, 1, 2, 3, 0}, {"Synthetic Workstation", std::string(90, 'P'), "v2"}); visit(c);
    c.bytes.clear(); Structure(c.bytes, {0, 9, 0, 0, 1, 2, 0, 0, 3}, {"Vendor", "A001", "Date"});
    Structure(c.bytes, {0, 9, 0, 0, 1, 2, 0, 0, 3}, {"V", "A1", "D"}); visit(c);
    c.bytes.assign(SmbiosTableMaxBytes + 1, 0); visit(c);
    c = Case{}; c.function = Function::Field;
    for (const auto& text : {"XPS 13 9343", "XPS 13 93430", "", "XPS 13 9343 "}) {
        c.value = text; c.expected = "XPS 13 9343"; visit(c);
    }
    c.absent = true; visit(c); c.expectedAbsent = true; visit(c); c.absent = false; visit(c);
    c = Case{}; c.function = Function::Revision;
    for (const auto& text : {"", "A", "A09", "B15", "A1x", "A00000", "A99999", "A100000", "A0042"}) { c.value = text; visit(c); }
    c.absent = true; visit(c);
}

// Deterministic synthetic structures, independent of actual machine identity.
inline Case RandomTable(golden::SplitMix64& random) {
    Case c;
    const unsigned structures = 1 + unsigned(random.NextBelow(7));
    for (unsigned i = 0; i < structures; ++i) {
        constexpr uint8_t Types[]{0, 1, 2, 32};
        const uint8_t type = Types[random.NextBelow(4)];
        const uint8_t length = type == 0 ? 9 : type == 1 ? 8 : type == 2 ? 6 : 4;
        Buffer formatted(length, 0);
        formatted[0] = type; formatted[1] = length; formatted[2] = uint8_t(i);
        const unsigned strings = unsigned(random.NextBelow(5));
        for (unsigned j = 4; j < length; ++j) formatted[j] = uint8_t(random.NextBelow(strings + 2));
        std::vector<std::string> text;
        for (unsigned j = 0; j < strings; ++j) {
            std::string field;
            const unsigned n = 1 + unsigned(random.NextBelow(75));
            for (unsigned k = 0; k < n; ++k) field.push_back(char(1 + random.NextBelow(126)));
            text.push_back(field);
        }
        Structure(c.bytes, formatted, text);
    }
    Structure(c.bytes, {127, 4, 0, 0}, {});
    if (random.NextBelow(4) == 0) c.bytes.resize(random.NextBelow(c.bytes.size()));
    c.count = uint16_t(random.NextBelow(structures + 3));
    return c;
}
} // namespace brook::smbios_corpus
