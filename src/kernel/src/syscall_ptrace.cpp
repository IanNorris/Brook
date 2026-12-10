// syscall_ptrace.cpp -- ptrace(2) on a kernel that permits no tracing.
//
// Brook has no tracer support. Rather than ENOSYS (a kernel built without the
// syscall), answer as Linux does when tracing is administratively disabled
// (Yama ptrace_scope=3), the failure that ptrace users already handle:
//   PTRACE_TRACEME              -> EPERM  (yama_ptrace_traceme)
//   PTRACE_ATTACH, PTRACE_SEIZE -> ESRCH for a task the caller cannot see,
//                                  otherwise EPERM (ptrace_attach)
//   every other request         -> ESRCH for any pid: nothing is ever our
//                                  tracee, so ptrace_check_attach() fails.
// wineserver's suspend_for_ptrace() treats ESRCH on ATTACH as "the thread
// died" and forgets its unix tid, so ATTACH must not answer ESRCH for a live
// thread. EPERM maps to STATUS_ACCESS_DENIED in file_set_error().
// Chromium's crashpad and BG3's crash handler likewise log and continue.

#include "pid_namespace.h"
#include "process.h"
#include "scheduler.h"
#include "syscall_internal.h"
#include "syscall_handlers.h"

namespace brook {

enum : uint64_t {
    PtraceTraceMe = 0,
    PtraceAttach = 16,
    PtraceSeize = 0x4206,
};

int64_t sys_ptrace(uint64_t request, uint64_t pid, uint64_t, uint64_t, uint64_t, uint64_t)
{
    Process* self = ProcessCurrent();
    if (!self) return -ESRCH;
    const uint64_t op = request & 0xffffffffull; // long request, but values are int-sized
    if (op == PtraceTraceMe) return -EPERM;
    const int32_t target = static_cast<int32_t>(pid);
    if (target <= 0) return -ESRCH;
    if (op != PtraceAttach && op != PtraceSeize) return -ESRCH;
    SchedulerKernelRegionEnter(self);
    Process* task = SchedulerFindVisibleProcessReference(ProcessPidView(self), static_cast<uint32_t>(target));
    if (task) ProcessUnref(task);
    SchedulerKernelRegionLeave(self);
    return task ? -EPERM : -ESRCH;
}

} // namespace brook
