// golden-source: src/kernel/src/hw_inventory_format.h
#include <cassert>
#include <cstdint>
#include <vector>
#include "GoldenWriter.h"
#include "hw_inventory_format.h"
#include "../../rust_parity/hw_inventory_pci/HwInventoryPciCorpus.h"

using namespace brook;
using namespace brook::golden;
using namespace brook::pci_corpus;

namespace {

void Capture(GoldenWriter& writer, const Case& c) {
    char buffer[16384];
    std::vector<uint16_t> offsets;
    HwText text(buffer, c.capacity);
    HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        assert(offset % 4 == 0 && offset / 4 < c.config.size());
        offsets.push_back(offset);
        return c.config[offset / 4];
    }, c.extended);
    // Reader calls are observable even when the output buffer is full.
    Record record;
    record.Bool(c.extended).U32(c.capacity).Bool(text.overflow()).U32(text.length());
    for (unsigned i = 0; i < text.length(); ++i) record.U8(buffer[i]);
    record.U32(static_cast<uint32_t>(offsets.size()));
    for (uint16_t offset : offsets) record.U32(offset);
    writer.Add(record);
}
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter writer(argv[1], CorpusSeed);
    ForEachPciCase([&](const Case& c) { Capture(writer, c); });
    writer.WriteTo(argv[2]);
}
