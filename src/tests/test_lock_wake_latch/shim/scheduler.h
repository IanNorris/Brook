#pragma once
namespace brook {
struct Process;
void SchedulerBlock(Process*);
void SchedulerUnblock(Process*);
// Lock-grant wake (KMutex/KRwLock): see scheduler_unblock.inc.
void SchedulerUnblockGrant(Process*);
void SchedulerKernelRegionEnter(Process*);
void SchedulerKernelRegionLeave(Process*);
}  // namespace brook
