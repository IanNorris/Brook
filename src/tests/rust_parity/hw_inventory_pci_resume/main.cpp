// Golden replay for HwFormatPciFunction on a text that already holds output (bulk review #137 F3; cut over in #61).
// The C++ template was deleted at the cutover, so there is no compare mode: each scenario of
// goldens/rust/hw_inventory_pci_resume.bin, captured from the C++ before it went, writes a prefix into one HwText,
// makes its calls on that text, and records the text, the success flag and every read of every call, in order.
// Replay runs those calls through the facade (src/kernel/src/rust_facade/HwInventoryFormat.h), answering each read
// with the value the golden recorded for that call at that offset, and must return the same records byte for byte.
#include <cassert>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "HwInventoryPciResumeCorpus.h"
#include "Parity.h"
#include "rust_facade/HwInventoryFormat.h"

using namespace brook::pci_resume_corpus;
using brook::parity::Bytes;
using brook::parity::Record;
using brook::parity::RecordReader;

namespace {

// The facade on a scenario. valueOf(call, offset) answers the read the facade makes for that call.
template <class ValueOf>
Record RunFacade(const Scenario& s, ValueOf valueOf) {
    std::vector<char> buffer(s.capacity + 1);
    std::vector<CallReads> reads(s.calls.size());
    brook::HwText text(buffer.data(), s.capacity);
    text.str(s.prefix.c_str());
    bool succeeded = true;
    for (size_t i = 0; i < s.calls.size(); ++i) {
        const bool callSucceeded = brook::rust_facade::HwFormatPciFunction(
            text, brook::pci_corpus::FunctionBus, brook::pci_corpus::FunctionDevice, brook::pci_corpus::FunctionNumber,
            [&, i](uint16_t offset) {
                const uint32_t value = valueOf(i, offset);
                // Asked between two facade steps: the restored terminator must already be in place.
                reads[i].push_back(ReadTrace{Read{offset, value}, text.data()[text.length()] == 0});
                return value;
            },
            s.calls[i].extended);
        succeeded = succeeded && callSucceeded;
    }
    return EncodeScenario(s, succeeded, text, buffer, reads);
}

Record Replay(const Bytes& goldenRecord) {
    RecordReader reader(goldenRecord);
    const DecodedScenario decoded = DecodeScenario(reader);
    std::vector<std::map<uint16_t, uint32_t>> golden(decoded.reads.size());
    for (size_t i = 0; i < decoded.reads.size(); ++i)
        for (const ReadTrace& trace : decoded.reads[i]) golden[i].emplace(trace.read.offset, trace.read.value);
    Scenario replayed;
    replayed.prefix = decoded.prefix;
    replayed.capacity = decoded.capacity;
    for (bool extended : decoded.extended) replayed.calls.push_back(Call{Config{}, extended});
    return RunFacade(replayed, [&](size_t call, uint16_t offset) {
        const auto found = golden[call].find(offset);
        return found == golden[call].end() ? uint32_t{0} : found->second;
    });
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"hw_inventory_pci_resume", nullptr, Replay});
}
