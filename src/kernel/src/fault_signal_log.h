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
void StartFaultSignalLog();

} // namespace brook
