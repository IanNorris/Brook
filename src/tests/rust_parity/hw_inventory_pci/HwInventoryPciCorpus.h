#pragma once
// Corpus for HwFormatPciFunction (hw_inventory_format.h, task #121): the configuration spaces the golden
// capture (src/tests/goldens/capture/hw_inventory_format.cpp, hw_inventory_pci.cpp) and the parity test
// (src/tests/rust_parity/hw_inventory_pci/main.cpp) run. A space is 1024 configuration words; a reader
// answers each dword offset from it and nothing else, so a case is fully described by its words.
//
// ForEachPciCase keeps the golden hw_inventory_format.bin byte-identical: its order and contents must not
// change. WorstCaseCase is the space that makes the most configuration reads, the one the transcript capacity
// is proven against; the new golden and the parity test run it in addition.
#include <array>
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "hw_inventory_format.h"

namespace brook::pci_corpus {

constexpr uint64_t CorpusSeed = 0x6877696e76656e74ULL;  // "hwinvent"
constexpr unsigned RandomCases = 64;
constexpr unsigned ConfigWords = 1024;
constexpr unsigned FullBuffer = 16384;
constexpr uint8_t FunctionBus = 0x2a;
constexpr uint8_t FunctionDevice = 0x1f;
constexpr uint8_t FunctionNumber = 7;

using Config = std::array<uint32_t, ConfigWords>;

struct Case {
    Config config;
    bool extended;
    unsigned capacity;
};

// The configuration space the worst case is built from: a bridge with a 64-bit prefetch window (the
// most window reads), a PCIe capability list of the maximum visit count, and an extended list of the
// maximum visit count with a six-entry resizable BAR on every visit.
inline Config WorstCaseConfig() {
    Config config{};
    config[0x00 / 4] = 0x220610de;
    config[0x04 / 4] = 0x00100007;  // capabilities list present
    config[0x08 / 4] = 0x060400a1;
    config[0x0c / 4] = 0x00010000;  // bridge header
    config[0x10 / 4] = 0xe000000c;  // 64-bit prefetchable memory BAR, upper half next
    config[0x14 / 4] = 1;
    config[0x18 / 4] = 0x00030100;
    config[0x1c / 4] = 0x0000f101;  // 32-bit I/O window: reads the upper halves
    config[0x20 / 4] = 0xf700f600;
    config[0x24 / 4] = 0xf1f1e001;  // 64-bit prefetch window: reads both upper halves
    config[0x28 / 4] = 1;
    config[0x2c / 4] = 1;
    config[0x30 / 4] = 0x00010001;
    config[0x34 / 4] = 0x40;  // capability pointer
    config[0x3c / 4] = 0x01ff;
    // Capabilities: 0x40 and 0x44 point at each other, so the walk ends only at its visit limit. Each
    // is a PCIe endpoint, which reads its four payload words.
    config[0x40 / 4] = 0x00024410;
    config[0x44 / 4] = 0x00024010;
    // Extended capabilities: 96 resizable BARs at 0x100, 0x110, ... each with six entries.
    for (unsigned visit = 0; visit < 96; ++visit) {
        const uint32_t offset = 0x100 + 0x10 * visit;
        const uint32_t next = offset + 0x10;
        config[offset / 4] = (next << 20) | (1u << 16) | 0x0015u;
        config[(offset + 8) / 4] = 6u << 5;  // six BARs
    }
    return config;
}

// The worst-case space as a case: bridge, extended, full buffer.
inline Case WorstCaseCase() { return Case{WorstCaseConfig(), true, FullBuffer}; }

// The golden and parity cases, in the order the golden hw_inventory_format.bin records them.
template <class Visit>
void ForEachPciCase(Visit visit) {
    Config endpoint{};
    endpoint[0] = 0x220610de;
    endpoint[0x04 / 4] = 0x00100007;
    endpoint[0x08 / 4] = 0x030000a1;
    endpoint[0x0c / 4] = 0x00800000;
    endpoint[0x10 / 4] = 0xe001;
    endpoint[0x14 / 4] = 0x00000002;
    endpoint[0x18 / 4] = 0xf6000000;
    endpoint[0x1c / 4] = 0xe000000c;
    endpoint[0x20 / 4] = 1;
    endpoint[0x24 / 4] = 4; // Final 64-bit BAR has no upper slot.
    endpoint[0x2c / 4] = 0x147e1043;
    endpoint[0x30 / 4] = 0xfff80001;
    endpoint[0x34 / 4] = 0x60;
    endpoint[0x3c / 4] = 0x01ff;
    endpoint[0x60 / 4] = 0x00036801; // PM
    endpoint[0x64 / 4] = 3;
    endpoint[0x68 / 4] = 0x01b17005; // MSI
    endpoint[0x70 / 4] = 0xc0078011u; // MSI-X
    endpoint[0x74 / 4] = 0x2003;
    endpoint[0x78 / 4] = 0x3005;
    endpoint[0x80 / 4] = 0x0102a010; // PCIe endpoint
    endpoint[0x84 / 4] = 1;
    endpoint[0x88 / 4] = 0x2020;
    endpoint[0x8c / 4] = 0x0d04;
    endpoint[0x90 / 4] = 0x01040000;
    endpoint[0xa0 / 4] = 0x0000a80d; // Subsystem IDs
    endpoint[0xa4 / 4] = 0x001000aa;
    endpoint[0xa8 / 4] = 0x27; // Unknown capability
    endpoint[0x100 / 4] = 0x1101000b; // VSEC
    endpoint[0x104 / 4] = 0x02810001;
    endpoint[0x110 / 4] = 0x1202000d; // ACS
    endpoint[0x114 / 4] = 0x1234abcd;
    endpoint[0x120 / 4] = 0x14010010; // SR-IOV
    endpoint[0x12c / 4] = 0x00400008;
    endpoint[0x140 / 4] = 0x16010015; // Resizable BAR
    endpoint[0x144 / 4] = 0x3ff0;
    endpoint[0x148 / 4] = 0x0821;
    endpoint[0x160 / 4] = 0x18010024; // VF Resizable BAR, no entries
    endpoint[0x180 / 4] = 0x19010023; // DVSEC
    endpoint[0x184 / 4] = 0x00820002;
    endpoint[0x190 / 4] = 0x1901beef; // Unknown, self-loop terminates
    visit(Case{endpoint, true, FullBuffer});
    visit(Case{endpoint, false, FullBuffer});
    visit(Case{endpoint, true, 0});
    visit(Case{endpoint, true, 1});
    visit(Case{endpoint, true, 17});

    Config bridge = endpoint;
    bridge[0x0c / 4] = 0x00810000;
    bridge[0x18 / 4] = 0x00030100;
    bridge[0x1c / 4] = 0x0000f101;
    bridge[0x20 / 4] = 0xf700f600;
    bridge[0x24 / 4] = 0xf1f1e001;
    bridge[0x28 / 4] = 1;
    bridge[0x2c / 4] = 1;
    bridge[0x30 / 4] = 0x00010001;
    visit(Case{bridge, true, FullBuffer});
    bridge[0x1c / 4] = 0x000000f0;
    bridge[0x20 / 4] = 0xf600f700;
    bridge[0x24 / 4] = 0xe000f1f0;
    bridge[0x80 / 4] = 0x0092a010; // Root-complex endpoint has no link payload.
    visit(Case{bridge, true, FullBuffer});

    Config cardBus = endpoint;
    cardBus[0x0c / 4] = 0x00020000;
    cardBus[0x14 / 4] = 0x43;
    cardBus[0x40 / 4] = 0x4009; // Conventional list bounded by its visit limit.
    cardBus[0x100 / 4] = UINT32_MAX;
    visit(Case{cardBus, true, FullBuffer});
    cardBus[0x14 / 4] = 0x20; // Pointer below the capability area.
    visit(Case{cardBus, true, FullBuffer});

    golden::SplitMix64 random(CorpusSeed);
    for (unsigned i = 0; i < RandomCases; ++i) {
        Config config{};
        for (unsigned word = 0; word < 64; ++word) config[word] = random.NextU32();
        config[0x0c / 4] = (i % 4) << 16;
        config[0x04 / 4] &= ~(1u << 20); // Payload offsets are exercised by the fixtures above.
        visit(Case{config, i % 2 == 0, FullBuffer});
    }
}


// One configuration read the formatter made: the offset asked for and the value the reader gave.
struct Read {
    uint16_t offset;
    uint32_t value;
};

// A case's record, shared by the capture and the parity test: its inputs, whether the call reported
// success, the text the writer left and every read in order. A reader's answer is the value the golden
// holds for that read, so replay can check the sequence of offsets as well as the text.
inline golden::Record EncodeCase(const Case& c, bool succeeded, const HwText& text, const std::vector<char>& buffer,
                                 const std::vector<Read>& reads) {
    golden::Record record;
    record.Bool(c.extended).U32(c.capacity).Bool(succeeded).Bool(text.overflow()).U32(text.length());
    for (unsigned i = 0; i < text.length(); ++i) record.U8(uint8_t(buffer[i]));
    record.U32(uint32_t(reads.size()));
    for (const Read& read : reads) record.U32(read.offset).U32(read.value);
    return record;
}

// The inputs a golden record starts with, and the reads it holds. Replay answers each read with the value
// the golden recorded for that offset (0 for an offset the golden never read, which then differs).
struct DecodedCase {
    bool extended;
    unsigned capacity;
    std::vector<Read> reads;
};

template <class Reader>
DecodedCase DecodeCase(Reader& reader) {
    DecodedCase decoded;
    decoded.extended = reader.Bool();
    decoded.capacity = reader.U32();
    reader.Bool();  // succeeded
    reader.Bool();  // overflow
    const uint32_t length = reader.U32();
    for (uint32_t i = 0; i < length; ++i) reader.U8();
    const uint32_t count = reader.U32();
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t offset = uint16_t(reader.U32());
        decoded.reads.push_back(Read{offset, reader.U32()});
    }
    return decoded;
}

}  // namespace brook::pci_corpus
