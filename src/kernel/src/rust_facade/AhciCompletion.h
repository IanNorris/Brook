#pragma once
// Sans-I/O facade for AhciWaitCommand. The original stays live until cutover.
// The Rust frame has returned before each Io call, including sleep and yield.
#include "ahci_completion.h"
#include "brook_rust.h"

namespace brook::rust_facade {

template<class Io> AhciWaitResult AhciWaitCommand(Io& io, uint64_t timeoutTicks, uint64_t spinNs,
                                                 uint64_t maxPolls, AhciWaitTrace& trace) {
    trace = {};
    auto step = brook_rust_storage_ahci_commands_wait_begin(timeoutTicks, spinNs, maxPolls);
    for (;;) {
        uint64_t answer = 0;
        switch (step.request) {
        case BrookRustAhciWaitRequest_ReadTicks: answer = io.ticks(); break;
        case BrookRustAhciWaitRequest_ReadNanoseconds: answer = io.nowNs(); break;
        case BrookRustAhciWaitRequest_ReadCommandIssue: answer = io.ci(); break;
        case BrookRustAhciWaitRequest_ReadMode: answer = uint8_t(io.mode()); break;
        case BrookRustAhciWaitRequest_Pause: io.pause(); break;
        case BrookRustAhciWaitRequest_Sleep: io.sleep(); break;
        case BrookRustAhciWaitRequest_Yield: io.yield(); break;
        case BrookRustAhciWaitRequest_Finished:
            trace = {step.cursor.spins, step.cursor.sleeps, step.cursor.yields, step.cursor.spun_out != 0};
            switch (step.result) {
            case BrookRustAhciWaitResult_Complete: return AhciWaitResult::Complete;
            case BrookRustAhciWaitResult_Absent: return AhciWaitResult::Absent;
            case BrookRustAhciWaitResult_Timeout: return AhciWaitResult::Timeout;
            }
            return AhciWaitResult::Timeout;
        }
        step = brook_rust_storage_ahci_commands_wait_advance(step.cursor, answer);
    }
}

} // namespace brook::rust_facade
