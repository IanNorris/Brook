// Parity for HwFormatPciFunction (hw_inventory_format.h, task #121) on a text that already holds output: the
// C++ template against the Rust replay through the facade (src/kernel/src/rust_facade/HwInventoryFormat.h),
// over every scenario of HwInventoryPciResumeCorpus.h. Each scenario writes a prefix into one HwText, makes
// its calls on that text, and records the text, the success flag and every read of every call, in order.
// Equal records therefore mean the same text, the same success and the same read sequence for each call.
//
// Replay runs the facade over the golden hw_inventory_pci_resume.bin: each call's read answers with the value
// the golden recorded for that call at that offset, so a read sequence that differs shows as a different record.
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

Record Inputs(const Scenario& s) { return EncodeInputs(s); }

// The C++ template on a scenario: prefix, then each call on the same text, recording every read.
Record RunCpp(const Scenario& s) {
    std::vector<char> buffer(s.capacity + 1);
    std::vector<CallReads> reads(s.calls.size());
    brook::HwText text(buffer.data(), s.capacity);
    text.str(s.prefix.c_str());
    for (size_t i = 0; i < s.calls.size(); ++i) {
        const Call& call = s.calls[i];
        brook::HwFormatPciFunction(text, brook::pci_corpus::FunctionBus, brook::pci_corpus::FunctionDevice,
                                   brook::pci_corpus::FunctionNumber, [&](uint16_t offset) {
                                       assert(offset % 4 == 0);
                                       const uint32_t value = ReadConfigWord(call.config, offset);
                                       reads[i].push_back(ReadTrace{Read{offset, value}, text.data()[text.length()] == 0});
                                       return value;
                                   },
                                   call.extended);
    }
    return EncodeScenario(s, true, text, buffer, reads);
}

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

void CheckParity(brook::parity::ParityRun& run, const Scenario& s) {
    CHECK_PARITY(run, Inputs(s), RunCpp(s), RunFacade(s, [&](size_t call, uint16_t offset) {
                     return ReadConfigWord(s.calls[call].config, offset);
                 }));
}

// The golden corpus, then BROOK_PARITY_CASES live random-walk scenarios: a count that scales the comparison,
// drawn from a seed the golden does not use, so the stress depth adds cases without changing the record.
void Compare(brook::parity::ParityRun& run) {
    ForEachResumeScenario([&](const Scenario& s) { CheckParity(run, s); });
    brook::golden::SplitMix64 live(LiveResumeSeed);
    const uint64_t count = brook::parity::CaseCount();
    for (uint64_t index = 0; index < count; ++index) {
        CheckParity(run, WalkScenario(live, unsigned(index)));
    }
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
    return brook::parity::Main(argc, argv, {"hw_inventory_pci_resume", Compare, Replay});
}
