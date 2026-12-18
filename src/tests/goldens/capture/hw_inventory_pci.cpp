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

// The C++ template run on one case, recording every read the formatter makes, in order.
Record Run(const Case& c) {
    std::vector<char> buffer(c.capacity + 1);
    std::vector<Read> reads;
    HwText text(buffer.data(), c.capacity);
    HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        assert(offset % 4 == 0 && offset / 4 < c.config.size());
        const uint32_t value = c.config[offset / 4];
        reads.push_back(Read{offset, value});
        return value;
    }, c.extended);
    return EncodeCase(c, true, text, buffer, reads);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter writer(argv[1], CorpusSeed);
    ForEachPciCase([&](const Case& c) { writer.Add(Run(c)); });
    writer.Add(Run(WorstCaseCase()));
    writer.WriteTo(argv[2]);
    return 0;
}
