#pragma once

#include <stdint.h>

namespace brook {

struct Process;
void DebugPairingStartCheckedWorker();
void DebugPairingWorkerExiting(const Process* worker);
void DebugPairingCancelWorkerCode();
int64_t sys_brook_debug_pairing_worker(uint64_t operation, uint64_t userAddress,
                                       uint64_t size, uint64_t, uint64_t, uint64_t);

} // namespace brook
