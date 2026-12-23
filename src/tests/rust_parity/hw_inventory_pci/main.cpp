// Golden replay for HwFormatPciFunction (hw_inventory_format.h, task #121, cut over in #61). The C++ template
// was deleted at the cutover, so there is no compare mode: each record of goldens/rust/hw_inventory_pci.bin,
// captured from the C++ before it went (the worst case, which makes the most reads, is among them), is replayed
// through the facade (src/kernel/src/rust_facade/HwInventoryFormat.h). A record holds the inputs, whether the call
// succeeded, the text and every configuration read in order, so the replay must come back byte for byte. The
// succeeded flag makes the worst case prove the transcript holds every read one call can make.
//
// Replay answers each read with the value the golden recorded for its offset, so a read sequence that differs from
// the golden's shows as a different record.
#include <cstdint>
#include <map>
#include <vector>

#include "HwInventoryPciCorpus.h"
#include "Parity.h"
#include "rust_facade/HwInventoryFormat.h"

using namespace brook::pci_corpus;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// The facade over a reader that answers each offset with valueOf(offset), recording every read it gets.
template <class ValueOf>
Record RunFacade(const Case& c, ValueOf valueOf) {
    std::vector<char> buffer(c.capacity + 1);
    std::vector<Read> reads;
    brook::HwText text(buffer.data(), c.capacity);
    const bool succeeded = brook::rust_facade::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        const uint32_t value = valueOf(offset);
        reads.push_back(Read{offset, value});
        return value;
    }, c.extended);
    return EncodeCase(c, succeeded, text, buffer, reads);
}


Record Replay(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    const DecodedCase decoded = DecodeCase(reader);
    std::map<uint16_t, uint32_t> golden;
    for (const Read& read : decoded.reads) golden.emplace(read.offset, read.value);
    Case replayed{Config{}, decoded.extended, decoded.capacity};
    return RunFacade(replayed, [&](uint16_t offset) {
        const auto found = golden.find(offset);
        return found == golden.end() ? uint32_t{0} : found->second;
    });
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"hw_inventory_pci", nullptr, Replay});
}
