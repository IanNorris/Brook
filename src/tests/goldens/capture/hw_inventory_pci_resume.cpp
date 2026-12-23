// golden-source: src/kernel/src/hw_inventory_format.h
#include <cassert>
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "hw_inventory_format.h"
#include "../../rust_parity/hw_inventory_pci_resume/HwInventoryPciResumeCorpus.h"

using namespace brook;
using namespace brook::golden;
using namespace brook::pci_resume_corpus;

namespace {

// The C++ formatter on one scenario: the prefix first, then each call on the same text, recording every read.
Record Run(const Scenario& s) {
    std::vector<char> buffer(s.capacity + 1);
    std::vector<CallReads> reads(s.calls.size());
    HwText text(buffer.data(), s.capacity);
    text.str(s.prefix.c_str());
    for (size_t i = 0; i < s.calls.size(); ++i) {
        const Call& call = s.calls[i];
        HwFormatPciFunction(text, pci_corpus::FunctionBus, pci_corpus::FunctionDevice, pci_corpus::FunctionNumber,
                            [&](uint16_t offset) {
                                assert(offset % 4 == 0);
                                const uint32_t value = ReadConfigWord(call.config, offset);
                                reads[i].push_back(ReadTrace{Read{offset, value}, text.data()[text.length()] == 0});
                                return value;
                            },
                            call.extended);
    }
    return EncodeScenario(s, true, text, buffer, reads);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    GoldenWriter writer(argv[1], ResumeSeed);
    ForEachResumeScenario([&](const Scenario& s) { writer.Add(Run(s)); });
    writer.WriteTo(argv[2]);
    return 0;
}
