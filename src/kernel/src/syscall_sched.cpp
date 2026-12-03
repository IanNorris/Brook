// syscall_sched.cpp -- scheduler syscalls: yield, affinity, policy, priority, membarrier.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "pid_namespace.h"
#include "process.h"
#include "apic.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_handlers.h"

namespace brook {

// ---------------------------------------------------------------------------
// sys_sched_yield (24)
// ---------------------------------------------------------------------------

int64_t sys_sched_yield(uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t)
{
    SchedulerUserYield();
    return 0;
}

int64_t sys_brook_sched_run_probe(uint64_t operation, uint64_t address, uint64_t size,
                                 uint64_t arg4, uint64_t arg5, uint64_t arg6)
{
    if (arg4 || arg5 || arg6) return -EINVAL;
    if (operation == BROOK_SCHED_RUN_SLOTS) {
        if (address || size) return -EINVAL;
        const auto* caller = ProcessCurrent();
        if (!caller) return -ESRCH;
        return SchedulerAvailableTaskSlots(caller);
    }
    if (operation == BROOK_SCHED_RUN_READ) {
        brook_sched_run_sample sample{};
        if (!address || size != sizeof(sample)) return -EINVAL;
        const int result = SchedulerRunProbeControl(ProcessCurrent(), BROOK_SCHED_RUN_READ, &sample);
        if (result) return result;
        return CopyToUser(address, &sample, sizeof(sample)) ? 0 : -EFAULT;
    }
    if (address || size || (operation != BROOK_SCHED_RUN_START && operation != BROOK_SCHED_RUN_STOP))
        return -EINVAL;
    return SchedulerRunProbeControl(ProcessCurrent(), unsigned(operation), nullptr);
}

// Linux x86-64 membarrier(324). Only private expedited barriers and their
// registration are advertised; sync-core, rseq and global commands stay EINVAL.
int64_t sys_membarrier(uint64_t command,uint64_t flags,uint64_t,
                       uint64_t,uint64_t,uint64_t)
{
    constexpr uint32_t expedited=1u<<3, registration=1u<<4;
    // Linux arguments are int/unsigned int: ignore upper register halves.
    if(static_cast<uint32_t>(flags))return -EINVAL;
    const uint32_t cmd=static_cast<uint32_t>(command);
    if(!cmd)return expedited|registration;
    auto* proc=SchedulerCurrentProcess();
    auto* space=proc ? proc->addressSpace : nullptr;
    if(!space || space->kernel)return -EINVAL;
    if(cmd==registration) {
        __atomic_store_n(&space->membarrierPrivateRegistered,1u,__ATOMIC_RELEASE);
        return 0;
    }
    if(cmd!=expedited)return -EINVAL;
    if(!__atomic_load_n(&space->membarrierPrivateRegistered,__ATOMIC_ACQUIRE))
        return -EPERM;
    return ApicMemoryBarrierAllCpus() ? 0 : -ETIMEDOUT;
}

// These compatibility calls expose fixed values. A PID outside the
// caller's namespace must still fail lookup.
static int CheckSchedTarget(uint64_t argument)
{
    auto* caller = ProcessCurrent();
    const auto* view = ProcessPidView(caller);
    if (!view) return 0;
    const int32_t pid = static_cast<int32_t>(argument);
    if (pid < 0) return -EINVAL;
    if (!pid) return 0;
    auto* target = SchedulerFindVisibleProcessReference(view, pid);
    if (!target) return -ESRCH;
    ProcessUnref(target);
    return 0;
}

// ---------------------------------------------------------------------------
// sys_sched_getaffinity (204) — get CPU affinity mask
// ---------------------------------------------------------------------------

int64_t sys_sched_getaffinity(uint64_t pid, uint64_t cpusetsize,
                               uint64_t maskAddr, uint64_t, uint64_t, uint64_t)
{
    if (const int error = CheckSchedTarget(pid)) return error;
    if (cpusetsize < 8) return -EINVAL;
    // Report all 8 CPUs available
    const uint64_t mask = 0xFF; // 8 CPUs
    if (!CopyToUser(maskAddr, &mask, sizeof(mask))) return -EFAULT;
    return 8; // size of mask in bytes
}

// ---------------------------------------------------------------------------
// sys_sched_setaffinity (203) — set CPU affinity mask (stub: succeed)
// ---------------------------------------------------------------------------

int64_t sys_sched_setaffinity(uint64_t pid, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t)
{
    if (const int error = CheckSchedTarget(pid)) return error;
    return 0; // no-op
}

// Linux scheduler policy and priority ABIs.
namespace {
constexpr uint32_t LegacyResetOnFork = 0x40000000;
constexpr uint64_t AttrResetOnFork = 1, AttrKeepPolicy = 8, AttrKeepParams = 16;
constexpr uint32_t AttrMinimumSize = 48;

struct SchedAttr {
    uint32_t size, policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t utilMin, utilMax;
};
static_assert(sizeof(SchedAttr) == 56);

struct SchedTarget {
    Process* caller = ProcessCurrent();
    Process* task = nullptr;
    bool referenced = false;
    int error = 0;

    explicit SchedTarget(uint64_t argument)
    {
        const int32_t pid = static_cast<int32_t>(argument);
        if (pid < 0) { error = -EINVAL; return; }
        task = pid ? SchedulerFindVisibleProcessReference(ProcessPidView(caller), pid) : caller;
        referenced = pid && task;
        if (!task || task->isKernelThread || task->state == ProcessState::Terminated) error = -ESRCH;
    }

    ~SchedTarget() { if (referenced) ProcessUnref(task); }
};
} // namespace

int64_t sys_sched_setparam(uint64_t pid, uint64_t paramAddr, uint64_t,
                           uint64_t, uint64_t, uint64_t)
{
    SchedTarget target(pid);
    if (target.error) return target.error;
    if (!paramAddr) return -EINVAL;
    int32_t priority;
    if (!CopyFromUser(&priority, paramAddr, sizeof(priority))) return -EFAULT;
    if (priority < 0 || priority > 99) return -EINVAL;
    return SchedulerSetUserPolicy(target.caller, target.task, {0, uint8_t(priority), 0, false},
                                  UserSchedChange::Param);
}

int64_t sys_sched_getparam(uint64_t pid, uint64_t paramAddr, uint64_t,
                           uint64_t, uint64_t, uint64_t)
{
    SchedTarget target(pid);
    if (target.error) return target.error;
    if (!paramAddr) return -EINVAL;
    const int32_t priority = SchedulerGetUserPolicy(target.task).priority;
    return CopyToUser(paramAddr, &priority, sizeof(priority)) ? 0 : -EFAULT;
}

int64_t sys_sched_setscheduler(uint64_t pid, uint64_t rawPolicy, uint64_t paramAddr,
                               uint64_t, uint64_t, uint64_t)
{
    SchedTarget target(pid);
    if (target.error) return target.error;
    const auto policy = uint32_t(rawPolicy) & ~LegacyResetOnFork;
    if (!paramAddr || !UserSchedValidPolicy(policy)) return -EINVAL;
    int32_t priority;
    if (!CopyFromUser(&priority, paramAddr, sizeof(priority))) return -EFAULT;
    if (priority < 0 || priority > 99) return -EINVAL;
    return SchedulerSetUserPolicy(target.caller, target.task,
        {uint8_t(policy), uint8_t(priority), 0, bool(uint32_t(rawPolicy) & LegacyResetOnFork)},
        UserSchedChange::Policy);
}

int64_t sys_sched_getscheduler(uint64_t pid, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t)
{
    SchedTarget target(pid);
    if (target.error) return target.error;
    const auto config = SchedulerGetUserPolicy(target.task);
    return config.policy | (config.resetOnFork ? LegacyResetOnFork : 0);
}

int64_t sys_sched_get_priority_max(uint64_t argument, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t)
{
    const auto policy = uint32_t(argument);
    if (!UserSchedValidPolicy(policy)) return -EINVAL;
    return UserSchedRealtime(uint8_t(policy)) ? 99 : 0;
}

int64_t sys_sched_get_priority_min(uint64_t argument, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t)
{
    const auto policy = uint32_t(argument);
    if (!UserSchedValidPolicy(policy)) return -EINVAL;
    return UserSchedRealtime(uint8_t(policy)) ? 1 : 0;
}

int64_t sys_sched_rr_get_interval(uint64_t pid, uint64_t address, uint64_t,
                                 uint64_t, uint64_t, uint64_t)
{
    SchedTarget target(pid);
    if (target.error) return target.error;
    const auto policy = SchedulerGetUserPolicy(target.task).policy;
    const uint64_t ns = policy == UserSchedRr ? UserSchedRrNs :
        policy == UserSchedFifo ? 0 : UserSchedFairQuantumNs;
    const uint64_t timespec[2] = {0, ns};
    return CopyToUser(address, timespec, sizeof(timespec)) ? 0 : -EFAULT;
}

int64_t sys_sched_setattr(uint64_t pid, uint64_t address, uint64_t rawFlags,
                          uint64_t, uint64_t, uint64_t)
{
    if (!address || uint32_t(rawFlags)) return -EINVAL;
    SchedTarget target(pid);
    if (target.error) return target.error;
    uint32_t size;
    if (!CopyFromUser(&size, address, sizeof(size))) return -EFAULT;
    if (!size) size = AttrMinimumSize;
    const auto sizeError = [&]() -> int64_t {
        const uint32_t supported = sizeof(SchedAttr);
        return CopyToUser(address, &supported, sizeof(supported)) ? -E2BIG : -EFAULT;
    };
    if (size < AttrMinimumSize || size > 4096) return sizeError();
    SchedAttr attr{};
    if (!CopyFromUser(&attr, address, size < sizeof(attr) ? size : sizeof(attr))) return -EFAULT;
    if (size > sizeof(attr)) {
        for (uint32_t offset = sizeof(attr); offset < size;) {
            uint8_t tail[64];
            const uint32_t bytes = size - offset < sizeof(tail) ? size - offset : sizeof(tail);
            if (!CopyFromUser(tail, address + offset, bytes)) return -EFAULT;
            for (uint32_t i = 0; i < bytes; ++i) if (tail[i]) return sizeError();
            offset += bytes;
        }
    }
    if (attr.flags & ~(AttrResetOnFork | AttrKeepPolicy | AttrKeepParams)) return -EINVAL;
    const bool keepPolicy = attr.flags & AttrKeepPolicy;
    const bool keepParams = attr.flags & AttrKeepParams;
    if ((!keepPolicy && !UserSchedValidPolicy(attr.policy)) || (!keepParams && attr.priority > 99))
        return -EINVAL;
    return SchedulerSetUserPolicy(target.caller, target.task,
        {uint8_t(attr.policy), uint8_t(attr.priority), UserSchedClampNice(attr.nice),
         bool(attr.flags & AttrResetOnFork)},
        UserSchedChange::Attributes, keepPolicy, keepParams);
}

int64_t sys_sched_getattr(uint64_t pid, uint64_t address, uint64_t rawSize,
                          uint64_t rawFlags, uint64_t, uint64_t)
{
    const uint32_t size = uint32_t(rawSize);
    if (!address || size < AttrMinimumSize || size > 4096 || uint32_t(rawFlags)) return -EINVAL;
    SchedTarget target(pid);
    if (target.error) return target.error;
    const auto config = SchedulerGetUserPolicy(target.task);
    SchedAttr attr{};
    attr.size = size < sizeof(attr) ? size : sizeof(attr);
    attr.policy = config.policy;
    attr.flags = config.resetOnFork ? AttrResetOnFork : 0;
    attr.nice = config.nice;
    attr.priority = config.priority;
    attr.utilMax = 1024;
    if (!CopyToUser(address, &attr, attr.size)) return -EFAULT;
    constexpr uint8_t zeros[64]{};
    for (uint32_t offset = attr.size; offset < size;) {
        const uint32_t bytes = size - offset < sizeof(zeros) ? size - offset : sizeof(zeros);
        if (!CopyToUser(address + offset, zeros, bytes)) return -EFAULT;
        offset += bytes;
    }
    return 0;
}

int64_t sys_getpriority(uint64_t which, uint64_t who, uint64_t,
                        uint64_t, uint64_t, uint64_t)
{
    return SchedulerUserPriority(ProcessCurrent(), uint32_t(which), uint32_t(who), false, 0);
}

int64_t sys_setpriority(uint64_t which, uint64_t who, uint64_t nice,
                        uint64_t, uint64_t, uint64_t)
{
    return SchedulerUserPriority(ProcessCurrent(), uint32_t(which), uint32_t(who),
                                 true, UserSchedClampNice(static_cast<int32_t>(nice)));
}

} // namespace brook
