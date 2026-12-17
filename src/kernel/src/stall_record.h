#pragma once
// Stall record: a RAM region that survives a warm reset (stall_record_model.h).
// The stall watchdog fills it from timer/NMI context; the next boot copies the
// newest valid slot out before anything else can touch it, and lastlog and the
// bridge (`sched watchdog previous`) report it.
#include <stdint.h>
#include "stall_record_model.h"

namespace brook {

// Boot, right after the direct map is installed: copy the previous boot's
// newest valid slot (if any) into kernel memory, then invalidate the region.
void StallRecordBootLoad();
bool StallRecordAvailable();
uint64_t StallRecordPhysBase();

// Interrupt-safe writer. Begin claims the writer and returns the next slot's
// payload (PayloadMax bytes, 8-byte aligned), or nullptr if the region is
// unavailable or another CPU is writing. Commit publishes `bytes` of it.
// `force` is only for a caller that has halted every other CPU.
uint8_t* StallRecordBegin(bool force = false);
void StallRecordCommit(stallrec::Reason reason, uint32_t bytes);

// The previous boot's record, if one was found at this boot.
bool StallRecordPrevious(stallrec::Header& header, const uint8_t*& payload);

} // namespace brook
