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
#include <array>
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
    static auto MemoryTypeName(uint32_t type) { return brook::rust_facade::HwMemoryTypeName(type); }
    static auto PciClassName(uint8_t cls, uint8_t sub) { return brook::rust_facade::HwPciClassName(cls, sub); }
    static auto PcieTypeName(uint32_t type) { return brook::rust_facade::HwPcieTypeName(type); }
    static auto ExtCapName(uint32_t id) { return brook::rust_facade::HwExtCapName(id); }
    static auto CapName(uint32_t id) { return brook::rust_facade::HwCapName(id); }
    static uint64_t Le(const uint8_t* p, uint32_t n) { return brook::rust_facade::HwLe(p, n); }
};

// Live-only, independently seeded cases. The capture's fixed corpus, record
// schema and capacity sweeps stay byte-identical. Each budget draw emits one
// complete normal writer/table/name operation using initialized buffers.
constexpr uint64_t LiveSeed = 0x68777461626c7631ULL; // "hwtablv1"
constexpr std::array<uint32_t, 9> LiveCapacities{0, 1, 8, 17, 32, 64, 256, 1024, FullCapacity};

Case LiveCase(brook::golden::SplitMix64& random, uint64_t index) {
    Case c{};
    c.function = Function(index % 9);
    switch (c.function) {
    case Function::Text: {
        c.capacity = LiveCapacities[random.NextBelow(LiveCapacities.size())];
        const unsigned steps = 1u + unsigned(random.NextBelow(6));
        constexpr std::array<uint32_t, 5> Digits{0, 2, 4, 8, 16};
        for (unsigned step = 0; step < steps; ++step) {
            const Op op = Op(random.NextBelow(7)); // End terminates the sequence below.
            const uint64_t value = op == Op::Ch ? 32u + random.NextBelow(95) : random.Next();
            const uint32_t digits = Digits[random.NextBelow(Digits.size())];
            std::string text;
            const unsigned length = unsigned(random.NextBelow(24));
            for (unsigned ch = 0; ch < length; ++ch) text.push_back(char(32u + random.NextBelow(95)));
            c.steps.push_back({op, value, digits, text});
        }
        c.steps.push_back({Op::End, 0, 0, ""});
        break;
    }
    case Function::ParseMcfg: {
        const uint32_t entries = uint32_t(random.NextBelow(5));
        c.data = McfgTable(entries);
        for (uint32_t entry = 0; entry < entries; ++entry) {
            const uint32_t offset = McfgHeaderBytes + entry * McfgEntryBytes;
            const uint64_t base = 0xe0000000ull + uint64_t(random.NextBelow(64)) * 0x100000ull;
            for (unsigned byte = 0; byte < 8; ++byte) c.data[offset + byte] = uint8_t(base >> (8 * byte));
            c.data[offset + 8] = uint8_t(random.NextBelow(16));
            const uint8_t firstBus = uint8_t(random.NextBelow(240));
            c.data[offset + 10] = firstBus;
            c.data[offset + 11] = uint8_t(firstBus + random.NextBelow(16));
        }
        c.bytes = uint32_t(c.data.size());
        c.outCapacity = uint32_t(random.NextBelow(9));
        break;
    }
    case Function::FormatDmar: {
        // Choose a whole-structure prefix of the existing initialized normal
        // body, varying its header and output capacity independently.
        constexpr std::array<size_t, 10> BodyEnds{0, 24, 40, 72, 80, 100, 120, 136, 148, 188};
        Bytes body = DmarBodyFull();
        body.resize(BodyEnds[random.NextBelow(BodyEnds.size())]);
        if (!body.empty()) body[6] = uint8_t(random.NextBelow(16));
        c.data = DmarTable(uint8_t(random.NextBelow(8)), body);
        c.data[36] = uint8_t(31u + random.NextBelow(16));
        c.bytes = uint32_t(c.data.size());
        c.capacity = LiveCapacities[random.NextBelow(LiveCapacities.size())];
        break;
    }
    case Function::MemoryTypeName:
        c.number = uint32_t(random.NextBelow(20));
        break;
    case Function::PciClassName:
        c.number = uint32_t(random.NextBelow(32));
        c.second = uint32_t(random.NextBelow(32));
        break;
    case Function::PcieTypeName:
        c.number = uint32_t(random.NextBelow(16));
        break;
    case Function::ExtCapName:
        c.number = uint32_t(random.NextBelow(0x40));
        break;
    case Function::CapName:
        c.number = uint32_t(random.NextBelow(0x40));
        break;
    case Function::Le:
        c.number = uint32_t(random.NextBelow(9));
        c.data.resize(c.number);
        for (auto& byte : c.data) byte = uint8_t(random.NextU32());
        break;
    }
    return c;
}

void Compare(brook::parity::ParityRun& run) {
    ForEachCase([&](const Case& c) {
        CHECK_PARITY(run, Run(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    });
    brook::golden::SplitMix64 random(LiveSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; ++index) {
        const Case c = LiveCase(random, index);
        CHECK_PARITY(run, Run(c), RunWith<CppImplementation>(c, true), RunWith<FacadeImplementation>(c, true));
    }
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
