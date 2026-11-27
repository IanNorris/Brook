#include "agent_status.h"
#include "apic.h"
#include "compositor.h"
#include "spinlock.h"

namespace brook {
namespace {
SpinLock lock;
AgentStatusModel status;
}

AgentStatusView AgentStatusSnapshot() {
    SpinLockAcquire(&lock);
    const auto view = status.Read(ApicTickCount());
    SpinLockRelease(&lock);
    return view;
}

int AgentStatusApply(const AgentStatusCommand& command, AgentStatusView* view) {
    SpinLockAcquire(&lock);
    const auto now = ApicTickCount();
    const auto revision = status.view.revision;
    const int result = status.Run(command, now);
    if (!result) *view = status.Read(now);
    const bool changed = revision != status.view.revision;
    SpinLockRelease(&lock);
    if (changed) { CompositorMarkDirty(); CompositorWake(); }
    return result;
}

bool AgentStatusChoose(uint64_t promptId, bool secondary) {
    SpinLockAcquire(&lock);
    const bool accepted = status.Choose(promptId, secondary, ApicTickCount());
    SpinLockRelease(&lock);
    if (accepted) { CompositorMarkDirty(); CompositorWake(); }
    return accepted;
}

}
