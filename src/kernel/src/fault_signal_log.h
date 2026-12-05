#pragma once

#include <stdint.h>

namespace brook {

struct Process;

enum class FaultSignalSource : uint8_t { Exception, LegacyException, Delivery, DefaultSelf, DefaultSample };

constexpr bool IsFaultClassSignal(int signal)
{
    return signal == 4 || signal == 5 || signal == 7 || signal == 8 || signal == 11;
}

// Called at delivery with the original user RIP. The deferred printer may
// run after the task has exited, so the queue stores only owned values.
void QueueFaultSignalLog(Process*, int signal, int32_t code, uint64_t rip, uint64_t address,
                         bool handler, bool altstack, FaultSignalSource);
void QueueDefaultAbortLog(Process*, int32_t code);

// --- User-fault diagnostics policy -----------------------------------------
// By default a user fault costs the faulting CPU no UART time: a handled signal
// produces only the rate-limited FAULT_SIG pair above, and a fatal fault adds
// one compact, machine-wide rate-limited summary written after interrupts are
// back on. The long forensic dumps (register/stack/page-table dumps, BRO-179
// poison origin, BRO-194 address-space map, [SIG] delivery lines) are a debug
// switch, off at boot: `fault dump verbose on` on the debug bridge. Even then
// they go to the deferred serial tail, never to the polled UART.
bool FaultDumpVerbose();
void FaultDumpSetVerbose(bool);
struct FaultSummaryAdmission {
    bool admitted;
    uint32_t suppressed; // summaries refused since the last admitted window
};
FaultSummaryAdmission FaultFatalSummaryAdmit();
struct FaultDumpStatus {
    bool verbose;
    uint64_t signalLogged, signalSuppressed, queueLost, fatalSummaries, fatalSuppressed;
};
FaultDumpStatus FaultDumpStatusRead();
void StartFaultSignalLog();

} // namespace brook
