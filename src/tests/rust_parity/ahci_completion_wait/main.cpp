// Compare the exact I/O transcript, final result and trace with the C++ original;
// replay the same original transcript from the golden after the C++ is cut over.
#include "AhciCompletionWaitCorpus.h"
#include "Parity.h"
#include "rust_facade/AhciCompletion.h"

using namespace brook::ahci_wait_corpus;
namespace {
Record RunRust(const Case& c) {
    return Run(c, [](auto& io, const Case& input, auto& trace) {
        return brook::rust_facade::AhciWaitCommand(io, input.timeout, input.spin, input.maximum, trace);
    });
}

// Corrupt inputs are outside the C++ template's contract. Check the real C ABI refuses them.
void CheckInvalidAnswers() {
    auto step = brook_rust_storage_ahci_commands_wait_begin(10, 0, 3);
    auto corrupted = step.cursor;
    corrupted.phase = UINT32_MAX;
    auto result = brook_rust_storage_ahci_commands_wait_advance(corrupted, 0);
    if (result.request != BrookRustAhciWaitRequest_Finished || result.result != BrookRustAhciWaitResult_Timeout)
        brook::parity::Fail("invalid wait phase was accepted");
    // From valid start clocks, a busy CI and a nonexpired tick deadline, reach ReadMode.
    step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, 100);
    step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, 100);
    step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, Busy);
    step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, 100);
    step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, 100);
    if (step.request != BrookRustAhciWaitRequest_ReadMode) brook::parity::Fail("missing mode request");
    for (uint64_t invalid : std::vector<uint64_t>{3, 1ULL << 32, UINT64_MAX}) {
        result = brook_rust_storage_ahci_commands_wait_advance(step.cursor, invalid);
        if (result.request != BrookRustAhciWaitRequest_Finished || result.result != BrookRustAhciWaitResult_Timeout)
            brook::parity::Fail("invalid wait mode was accepted");
    }
}

void Compare(brook::parity::ParityRun& run) {
    CheckInvalidAnswers();
    auto check = [&](const Case& c) {
        CHECK_PARITY(run, EncodeInputs(c), RunCpp(c), RunRust(c));
    };
    Edges(check);
    brook::golden::SplitMix64 random(CorpusSeed + 1);
    const auto count = brook::parity::CaseCount();
    for (uint64_t i = 0; i < count; ++i) check(RandomCase(random));
}

Record Replay(const brook::parity::Bytes& bytes) {
    brook::parity::RecordReader reader(bytes);
    Case c;
    c.timeout = reader.U64(); c.spin = reader.U64(); c.maximum = reader.U64();
    c.startTick = reader.U64(); c.startNs = reader.U64();
    const uint32_t count = reader.U32();
    if (count > ScriptPolls) brook::parity::Fail("oversized AHCI wait script");
    c.polls.resize(count);
    for (Poll& p : c.polls) {
        p.ci = reader.U32(); p.ticks = reader.U64(); p.ns = reader.U64();
        const auto mode = reader.U8();
        if (mode > uint8_t(brook::AhciWaitMode::Spin)) brook::parity::Fail("invalid AHCI wait mode in golden");
        p.mode = brook::AhciWaitMode(mode);
    }
    return RunRust(c);
}
} // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ahci_completion_wait", Compare, Replay});
}
