// golden-source: src/kernel/src/hw_inventory_format.h
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>
#include "GoldenWriter.h"
#include "hw_inventory_format.h"

using namespace brook;
using namespace brook::golden;

namespace {
constexpr uint64_t CorpusSeed = 0x6877696e76656e74ULL; // "hwinvent"
constexpr unsigned RandomCases = 64;
using Config = std::array<uint32_t, 1024>;

void Capture(GoldenWriter& writer, const Config& config, bool extended, unsigned capacity) {
    char buffer[16384];
    std::vector<uint16_t> offsets;
    HwText text(buffer, capacity);
    HwFormatPciFunction(text, 0x2a, 0x1f, 7, [&](uint16_t offset) {
        assert(offset % 4 == 0 && offset / 4 < config.size());
        offsets.push_back(offset);
        return config[offset / 4];
    }, extended);
    // Reader calls are observable even when the output buffer is full.
    Record record;
    record.Bool(extended).U32(capacity).Bool(text.overflow()).U32(text.length());
    for (unsigned i = 0; i < text.length(); ++i) record.U8(buffer[i]);
    record.U32(static_cast<uint32_t>(offsets.size()));
    for (uint16_t offset : offsets) record.U32(offset);
    writer.Add(record);
}
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter writer(argv[1], CorpusSeed);
    constexpr unsigned FullBuffer = 16384;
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
    Capture(writer, endpoint, true, FullBuffer);
    Capture(writer, endpoint, false, FullBuffer);
    Capture(writer, endpoint, true, 0);
    Capture(writer, endpoint, true, 1);
    Capture(writer, endpoint, true, 17);

    Config bridge = endpoint;
    bridge[0x0c / 4] = 0x00810000;
    bridge[0x18 / 4] = 0x00030100;
    bridge[0x1c / 4] = 0x0000f101;
    bridge[0x20 / 4] = 0xf700f600;
    bridge[0x24 / 4] = 0xf1f1e001;
    bridge[0x28 / 4] = 1;
    bridge[0x2c / 4] = 1;
    bridge[0x30 / 4] = 0x00010001;
    Capture(writer, bridge, true, FullBuffer);
    bridge[0x1c / 4] = 0x000000f0;
    bridge[0x20 / 4] = 0xf600f700;
    bridge[0x24 / 4] = 0xe000f1f0;
    bridge[0x80 / 4] = 0x0092a010; // Root-complex endpoint has no link payload.
    Capture(writer, bridge, true, FullBuffer);

    Config cardBus = endpoint;
    cardBus[0x0c / 4] = 0x00020000;
    cardBus[0x14 / 4] = 0x43;
    cardBus[0x40 / 4] = 0x4009; // Conventional list bounded by its visit limit.
    cardBus[0x100 / 4] = UINT32_MAX;
    Capture(writer, cardBus, true, FullBuffer);
    cardBus[0x14 / 4] = 0x20; // Pointer below the capability area.
    Capture(writer, cardBus, true, FullBuffer);

    SplitMix64 random(CorpusSeed);
    for (unsigned i = 0; i < RandomCases; ++i) {
        Config config{};
        for (unsigned word = 0; word < 64; ++word) config[word] = random.NextU32();
        config[0x0c / 4] = (i % 4) << 16;
        config[0x04 / 4] &= ~(1u << 20); // Payload offsets are exercised by the fixtures above.
        Capture(writer, config, i % 2 == 0, FullBuffer);
    }
    writer.WriteTo(argv[2]);
}
