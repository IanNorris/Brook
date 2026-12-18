// Parity for HwFormatPciFunction (hw_inventory_format.h, task #121): the C++ template against the Rust
// replay through the facade (src/kernel/src/rust_facade/HwInventoryFormat.h), over every configuration space
// of HwInventoryPciCorpus.h and the worst case. A record holds the inputs, whether the call succeeded, the
// text and every configuration read in order (offset and value), so equal records mean the same text AND the
// same ordered list of reads. The reads the C++ made are the only reads: a snapshot of the space would fail.
//
// Replay runs the facade over the golden hw_inventory_pci.bin: each read answers with the value the golden
// recorded for its offset, so a read sequence that differs from the golden's shows as a different record.
//
// The worst case must make exactly PciReadTranscriptCapacity reads (the bound is tight), and the facade must
// succeed on it: that proves the transcript holds every read one call can make.
#include <cassert>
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

Record Inputs(const Case& c) {
    Record inputs;
    inputs.Bool(c.extended).U32(c.capacity);
    return inputs;
}

// The C++ template over a case's space; every read it makes is recorded with its value.
Record RunCpp(const Case& c) {
    std::vector<char> buffer(c.capacity + 1);
    std::vector<Read> reads;
    brook::HwText text(buffer.data(), c.capacity);
    brook::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        const uint32_t value = c.config[offset / 4];
        reads.push_back(Read{offset, value});
        return value;
    }, c.extended);
    return EncodeCase(c, true, text, buffer, reads);
}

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

// The number of reads the C++ template makes over a case's space.
size_t CountCppReads(const Case& c) {
    size_t count = 0;
    std::vector<char> buffer(c.capacity + 1);
    brook::HwText text(buffer.data(), c.capacity);
    brook::HwFormatPciFunction(text, FunctionBus, FunctionDevice, FunctionNumber, [&](uint16_t offset) {
        ++count;
        return c.config[offset / 4];
    }, c.extended);
    return count;
}

void Compare(brook::parity::ParityRun& run) {
    ForEachPciCase([&](const Case& c) {
        CHECK_PARITY(run, Inputs(c), RunCpp(c), RunFacade(c, [&](uint16_t offset) { return c.config[offset / 4]; }));
    });
    const Case worst = WorstCaseCase();
    // The capacity is proven against the C++ worst case: it makes exactly that many reads, and the facade
    // holds them all (it would return false otherwise).
    assert(CountCppReads(worst) == brook::rust_facade::PciReadTranscriptCapacity);
    CHECK_PARITY(run, Inputs(worst), RunCpp(worst), RunFacade(worst, [&](uint16_t offset) { return worst.config[offset / 4]; }));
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
    return brook::parity::Main(argc, argv, {"hw_inventory_pci", Compare, Replay});
}
