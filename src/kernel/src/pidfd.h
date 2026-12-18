#pragma once
// pidfd.h -- Linux pidfd(2): a descriptor naming one process (or one thread),
// usable with poll/epoll (readable once it has exited), waitid(P_PIDFD),
// pidfd_send_signal and pidfd_getfd. Also clone(CLONE_PIDFD).
//
// A pidfd stores the scheduler's global task id plus the incarnation counter
// instead of a Process pointer. Task ids are recycled, so the pair is what
// stops a stale pidfd from signalling or waiting on an unrelated new process,
// and nothing here keeps a dead Process alive.
#include <stdint.h>
#include "pidfd_policy.h"

namespace brook {

struct Process;

struct PidfdHandle {
    volatile uint32_t refs;
    uint16_t pid;          // global task id (Process::pid)
    uint64_t incarnation;  // Process::incarnation of that task
    bool thread;           // PIDFD_THREAD: tracks one thread, not its group
};


PidfdHandle* PidfdNew(const Process* target, bool thread);
void PidfdRef(PidfdHandle* handle);
void PidfdUnref(PidfdHandle* handle);
// POLLIN once the task (the whole group, unless PIDFD_THREAD) has exited,
// including after it was reaped. Never blocks; safe from poll scans.
uint32_t PidfdReady(const PidfdHandle* handle, uint32_t events);
// Publish a new pidfd in the caller's table. Returns the fd or -EMFILE/-ENOMEM;
// on failure nothing is left allocated.
int PidfdPublish(Process* owner, const Process* target, bool thread, uint32_t statusFlags, bool closeOnExec);

} // namespace brook
