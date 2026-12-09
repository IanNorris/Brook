#pragma once
// Why a fork/clone/clone3 could not create its task, the errno Linux returns
// for it, and a rate limiter for the serial line that names it. Pure; host-tested.
//
// 9 Dec (Bugsnax under Proton): Wine reported error 8 for CreateThread and
// CreateProcess when the system-wide task-ID pool (TaskIdCapacity, 1023 usable)
// was full, but clone returned -ENOMEM for every failure and only fork logged
// anything, so the hardware log could not tell ID exhaustion from memory.
#include <stdint.h>

namespace brook {

enum class TaskBirthFailure : uint8_t {
    None,
    TaskId,        // global ID pool full, user births closed or debug job budget
    ProcessStruct, // kmalloc of the task struct
    KernelStack,   // guarded vmalloc kernel stack
    AddressSpace,  // fork's new address space, page tables or mapping copy
    Setup,         // fs context, fd table or another construction step
};

// Linux copy_process: -EAGAIN when the PID space, threads-max or RLIMIT_NPROC
// is exhausted, -ENOMEM when an allocation fails.
constexpr int TaskBirthErrno(TaskBirthFailure failure)
{
    return failure == TaskBirthFailure::TaskId ? -11 : -12;
}

constexpr const char* TaskBirthFailureName(TaskBirthFailure failure)
{
    switch (failure) {
    case TaskBirthFailure::None: return "none";
    case TaskBirthFailure::TaskId: return "task-id";
    case TaskBirthFailure::ProcessStruct: return "process-struct";
    case TaskBirthFailure::KernelStack: return "kernel-stack";
    case TaskBirthFailure::AddressSpace: return "address-space";
    case TaskBirthFailure::Setup: return "setup";
    }
    return "unknown";
}

// Records a failure only when none is recorded yet, so the first cause wins.
inline void TaskBirthNote(TaskBirthFailure* out, TaskBirthFailure failure)
{
    if (out && *out == TaskBirthFailure::None) *out = failure;
}

// The first 16 failures are logged, then the 32nd, 64th, 128th and so on, so
// a creation loop at the cap cannot flood the UART. `ordinal` counts from 1.
constexpr bool TaskBirthFailureLogged(uint64_t ordinal)
{
    return ordinal && (ordinal <= 16 || (ordinal & (ordinal - 1)) == 0);
}

} // namespace brook
