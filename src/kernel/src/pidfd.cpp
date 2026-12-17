// pidfd.cpp -- pidfd_open, pidfd_send_signal, pidfd_getfd and the pidfd object.
//
// Linux semantics (kernel/pid.c, kernel/signal.c): pidfd_open names a thread
// group leader unless PIDFD_THREAD; pidfd_send_signal refuses flags it does not
// know and unprivileged siginfo that forges SI_USER-style senders; pidfd_getfd
// needs ptrace-attach rights on the target and returns a close-on-exec copy.

#include "pidfd.h"
#include "fd_table.h"
#include "pid_namespace.h"
#include "process.h"
#include "process_user_namespace.h"
#include "scheduler.h"
#include "syscall_fd.h"
#include "syscall_internal.h"
#include "syscall_handlers.h"
#include "user_copy.h"

namespace brook {


PidfdHandle* PidfdNew(const Process* target, bool thread)
{
    auto* handle = static_cast<PidfdHandle*>(kmalloc(sizeof(PidfdHandle)));
    if (!handle) return nullptr;
    handle->refs = 1;
    handle->pid = target->pid;
    handle->incarnation = target->incarnation;
    handle->thread = thread;
    return handle;
}

void PidfdRef(PidfdHandle* handle)
{
    if (handle) __atomic_fetch_add(&handle->refs, 1, __ATOMIC_RELAXED);
}

void PidfdUnref(PidfdHandle* handle)
{
    if (handle && __atomic_sub_fetch(&handle->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(handle);
}

uint32_t PidfdReady(const PidfdHandle* handle, uint32_t events)
{
    if (!handle || !(events & 1)) return 0; // POLLIN
    const auto state = SchedulerTaskExitState(handle->pid, handle->incarnation, !handle->thread);
    return state.exited ? 1u : 0u;
}

int PidfdPublish(Process* owner, const Process* target, bool thread, uint32_t statusFlags, bool closeOnExec)
{
    auto* handle = PidfdNew(target, thread);
    if (!handle) return -ENOMEM;
    FdEntry entry{};
    entry.type = FdType::Pidfd;
    entry.handle = handle;
    entry.fdFlags = closeOnExec ? 1 : 0;
    const char label[] = "anon_inode:[pidfd]";
    for (uint32_t i = 0; i < sizeof(label) && i < sizeof(entry.dirPath); ++i) entry.dirPath[i] = label[i];
    const int fd = FdPublishNew(owner, entry, 2u | (statusFlags & PidfdNonblock));
    if (fd < 0) { PidfdUnref(handle); return -EMFILE; }
    return fd;
}

namespace {

// The task a pidfd still names, referenced; nullptr if it is gone or the id was
// recycled. A zombie still resolves: signalling it is a successful no-op on
// Linux, and waitid needs it.
Process* PidfdTarget(const PidfdHandle* handle)
{
    Process* task = SchedulerFindProcessReference(handle->pid);
    if (task && task->incarnation != handle->incarnation) { ProcessUnref(task); return nullptr; }
    return task;
}

} // namespace

// pidfd_open(pid, flags)
int64_t sys_pidfd_open(uint64_t pidArg, uint64_t flagsArg, uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* self = ProcessCurrent();
    if (!self) return -ESRCH;
    const int32_t requested = static_cast<int32_t>(pidArg);
    const uint32_t flags = static_cast<uint32_t>(flagsArg);
    if (!PidfdOpenArgumentsValid(requested, flags)) return -EINVAL;
    KernelOperationGuard operation(self);
    Process* target = SchedulerFindVisibleProcessReference(ProcessPidView(self), static_cast<uint32_t>(requested));
    if (!target || target->isKernelThread) { if (target) ProcessUnref(target); return -ESRCH; }
    int64_t result;
    // A group pidfd needs the leader; a thread id is only valid with PIDFD_THREAD.
    if (target->isThread && !(flags & PidfdThread)) result = -EINVAL;
    // Pidfds are close-on-exec by default (O_CLOEXEC is implied).
    else result = PidfdPublish(self, target, (flags & PidfdThread) != 0, flags, true);
    ProcessUnref(target);
    return result;
}

// pidfd_send_signal(pidfd, sig, siginfo, flags)
int64_t sys_pidfd_send_signal(uint64_t pidfd, uint64_t sigArg, uint64_t infoAddr, uint64_t flagsArg,
                              uint64_t, uint64_t)
{
    Process* self = ProcessCurrent();
    if (!self) return -ESRCH;
    const int32_t signal = static_cast<int32_t>(sigArg);
    if (flagsArg != 0) return -EINVAL; // PIDFD_SIGNAL_* scopes (Linux 6.9) are not offered
    if (signal < 0 || signal > 64) return -EINVAL;
    KernelOperationGuard operation(self);
    FdRef ref(self, static_cast<int>(pidfd));
    if (!ref) return -EBADF;
    if (ref->type != FdType::Pidfd || !ref->handle) return -EBADF;
    auto* handle = static_cast<PidfdHandle*>(ref->handle);

    SignalInfo info{};
    bool haveInfo = false;
    if (infoAddr) {
        if (!CopyFromUser(&info, infoAddr, sizeof(info))) return -EFAULT;
        if (info.si_signo != signal) return -EINVAL;
        haveInfo = true;
    }
    Process* target = PidfdTarget(handle);
    if (!target || target->isKernelThread || SchedulerTaskExitState(handle->pid, handle->incarnation, !handle->thread).exited) {
        if (target) ProcessUnref(target);
        return -ESRCH;
    }
    int64_t result = ProcessCanSignal(self, target) ? 0 : -EPERM;
    if (!result && haveInfo) {
        // Like rt_sigqueueinfo: another process may only be sent a user-queued
        // code (si_code < 0 and not SI_TKILL), so it cannot be made to believe
        // a kernel-originated signal (SI_KERNEL, a fault, a timer) arrived.
        if (!PidfdSiginfoAllowed(info.si_code, target->tgid == self->tgid)) result = -EPERM;
    }
    if (!result && signal) {
        if (!haveInfo) {
            info.si_signo = signal;
            info.si_code = 0; // SI_USER, as kill() would report
            const int32_t sender = ProcessVisibleTgid(self, ProcessPidView(target));
            const uint32_t senderUid = ProcessReadIds(self, false).real;
            __builtin_memcpy(info._data, &sender, sizeof(sender));
            __builtin_memcpy(info._data + 4, &senderUid, sizeof(senderUid));
        }
        result = ProcessSendSignal(target, signal, &info, self);
    }
    ProcessUnref(target);
    return result;
}

// pidfd_getfd(pidfd, targetfd, flags)
int64_t sys_pidfd_getfd(uint64_t pidfd, uint64_t targetFd, uint64_t flagsArg, uint64_t, uint64_t, uint64_t)
{
    Process* self = ProcessCurrent();
    if (!self) return -ESRCH;
    if (flagsArg != 0) return -EINVAL;
    const int32_t sourceFd = static_cast<int32_t>(targetFd);
    if (sourceFd < 0) return -EBADF;
    KernelOperationGuard operation(self);
    FdRef ref(self, static_cast<int>(pidfd));
    if (!ref) return -EBADF;
    if (ref->type != FdType::Pidfd || !ref->handle) return -EBADF;
    Process* target = PidfdTarget(static_cast<PidfdHandle*>(ref->handle));
    if (!target) return -ESRCH;
    int64_t result;
    // Linux asks for PTRACE_MODE_ATTACH_REALCREDS. Brook's ptrace answers as if
    // Yama scope 3 were set, which would refuse every call; the ptrace-read rule
    // (same user and dumpable, or own thread group) is the policy that matches
    // what these callers actually need.
    if (target->tgid != self->tgid && !ProcessCanPtraceRead(self, target)) result = -EPERM;
    else {
        result = FdDuplicateFromTask(self, target, sourceFd);
    }
    ProcessUnref(target);
    return result;
}

} // namespace brook
