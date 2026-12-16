// Parity for the hardware inventory text writer, name lookups and MCFG and DMAR readers
// (hw_inventory_format.h): the C++ original against the Rust port through the facade
// (src/kernel/src/rust_facade/HwInventoryFormat.h), and the facade against the golden captured from the
// C++ (hw_inventory_tables.bin, 15222 cases). The facade is built to be the same operations on the same
// HwText: the writer is constructed with the BufferIsZeroed constructor and started by Rust, so the
// constructor's first-byte write is covered too.
//
// Every call gets its own heap buffers with one guard byte after each declared size; a refused call or
// an overrun adds a marker byte the golden never has. The facade's refusals (null buffers, overlap, a
// table longer than the format allows) are in test_hw_inventory_boundary: the C++ never fails, so
// parity has no failing case.
#include <cstdint>
#include <cstdlib>

#include "HwInventoryTablesCorpus.h"
#include "Parity.h"
#include "rust_facade/HwInventoryFormat.h"

using namespace brook::hw_tables_corpus;
using brook::parity::Bytes;
using brook::parity::Record;

namespace {

struct FacadeImplementation {
    // The writer starts through Rust; Begin must succeed for a valid buffer.
    static brook::HwText Make(char* buffer, uint32_t capacity) {
        brook::HwText text(buffer, capacity, brook::HwText::BufferIsZeroed{});
        if (!brook::rust_facade::HwTextBegin(text)) std::abort();
        return text;
    }
    static bool Ch(brook::HwText& t, char c) { return brook::rust_facade::HwTextCh(t, c); }
    static bool Str(brook::HwText& t, const char* s) { return brook::rust_facade::HwTextStr(t, s); }
    static bool Raw(brook::HwText& t, const char* s, uint32_t n) { return brook::rust_facade::HwTextRaw(t, s, n); }
    static bool Hex(brook::HwText& t, uint64_t v, unsigned digits) { return brook::rust_facade::HwTextHex(t, v, digits); }
    static bool Hx(brook::HwText& t, uint64_t v, unsigned digits) { return brook::rust_facade::HwTextHx(t, v, digits); }
    static bool Dec(brook::HwText& t, uint64_t v) { return brook::rust_facade::HwTextDec(t, v); }
    static bool Size(brook::HwText& t, uint64_t v) { return brook::rust_facade::HwTextSize(t, v); }
    static bool End(brook::HwText& t) { return brook::rust_facade::HwTextEnd(t); }
    static uint32_t ParseMcfg(const uint8_t* table, uint32_t bytes, brook::HwMcfgEntry* out, uint32_t capacity) {
        return brook::rust_facade::HwParseMcfg(table, bytes, out, capacity);
    }
    static bool FormatDmar(brook::HwText& t, const uint8_t* table, uint32_t bytes) {
        return brook::rust_facade::HwFormatDmar(t, table, bytes);
    }
    static const char* MemoryTypeName(uint32_t type) { return brook::rust_facade::HwMemoryTypeName(type); }
    static const char* PciClassName(uint8_t cls, uint8_t sub) { return brook::rust_facade::HwPciClassName(cls, sub); }
    static const char* PcieTypeName(uint32_t type) { return brook::rust_facade::HwPcieTypeName(type); }
    static const char* ExtCapName(uint32_t id) { return brook::rust_facade::HwExtCapName(id); }
    static const char* CapName(uint32_t id) { return brook::rust_facade::HwCapName(id); }
    static uint64_t Le(const uint8_t* p, uint32_t n) { return brook::rust_facade::HwLe(p, n); }
};

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) {
        CHECK_PARITY(run, Run(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
}

// The golden's input half is reconstructed by running the case, so replay decodes the inputs from the
// record and runs the facade.
template <class Reader>
Case Decode(Reader& reader) {
    Case c;
    c.function = Function(reader.U8());
    auto readBytes = [&]() {
        Bytes data;
        const uint32_t length = reader.U32();
        for (uint32_t i = 0; i < length; i++) data.push_back(reader.U8());
        return data;
    };
    switch (c.function) {
    case Function::Text: {
        c.capacity = reader.U32();
        const uint32_t steps = reader.U32();
        for (uint32_t i = 0; i < steps; i++) {
            Step s{};
            s.op = Op(reader.U8());
            s.value = reader.U64();
            s.digits = reader.U32();
            const uint32_t length = reader.U32();
            for (uint32_t k = 0; k < length; k++) s.text.push_back(char(reader.U8()));
            c.steps.push_back(s);
        }
        break;
    }
    case Function::ParseMcfg:
        c.data = readBytes();
        c.nullData = reader.Bool();
        c.bytes = reader.U32();
        c.outCapacity = reader.U32();
        break;
    case Function::FormatDmar:
        c.data = readBytes();
        c.nullData = reader.Bool();
        c.bytes = reader.U32();
        c.capacity = reader.U32();
        break;
    case Function::MemoryTypeName: case Function::PcieTypeName: case Function::ExtCapName: case Function::CapName:
        c.number = reader.U32();
        break;
    case Function::PciClassName:
        c.number = reader.U8();
        c.second = reader.U8();
        break;
    case Function::Le:
        c.data = readBytes();
        c.number = reader.U32();
        break;
    }
    return c;
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    return RunWith<FacadeImplementation>(Decode(reader), true);
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"hw_inventory_tables", Compare, Replay});
}
