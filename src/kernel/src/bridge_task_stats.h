#pragma once
#include "task_capacity.h"

namespace brook {

// Aggregate-only pressure telemetry. Existing process_count remains a count
// of registry entries and can be smaller than the number of occupied IDs.
template<class Reply>
void WriteBridgeTaskStats(Reply& reply, const TaskIdStats& ids, const TaskAllocationFailures& failures,
                          uint32_t idleContexts, uint64_t kernelStackBytes)
{
    reply.text("{"); reply.field("capacity", ids.capacity);
    reply.text(","); reply.field("occupied", ids.occupied);
    reply.text(","); reply.field("peak_occupied", ids.peakOccupied);
    reply.text(","); reply.field("unpublished", ids.unpublished);
    reply.text(","); reply.field("live", ids.live);
    reply.text(","); reply.field("peak_live", ids.peakLive);
    reply.text(","); reply.field("live_kernel", ids.liveKernel);
    reply.text(","); reply.field("live_user", ids.live - ids.liveKernel);
    reply.text(","); reply.field("terminated_retained", ids.terminated);
    reply.text(","); reply.field("idle_contexts", idleContexts);
    reply.text(","); reply.field("kernel_stack_bytes_per_task", kernelStackBytes);
    reply.text(",\"allocation_refusals\":{"); reply.field("pid_exhausted", ids.exhausted);
    reply.text(","); reply.field("user_birth_closed", ids.birthClosed);
    reply.text(","); reply.field("job_limit", ids.jobLimit);
    reply.text(","); reply.field("invalid_job", ids.invalidJob);
    reply.text(","); reply.field("process_struct", failures.processStruct);
    reply.text(","); reply.field("kernel_stack", failures.kernelStack);
    reply.text(","); reply.field("address_space", failures.addressSpace);
    reply.text("}}");
}

} // namespace brook
