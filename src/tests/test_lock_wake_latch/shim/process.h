#pragma once
// Process as the real scheduler block/unblock bodies and the real KMutex/KRwLock
// code see it: only the fields they touch.
#include <stdint.h>
namespace brook {
struct KRwLock;
enum class ProcessState { Running, Ready, Blocked, Stopped, Terminated };
constexpr uint64_t PROCESS_MAGIC = 0x50524f43;
struct Process {
    uint64_t magic = PROCESS_MAGIC;
    uint32_t pid = 0;
    uint64_t incarnation = 0;
    ProcessState state = ProcessState::Running;
    int runningOnCpu = -1;
    bool wakeAfterSwitch = false, waitingForBlockIo = false, interruptibleWait = false;
    bool terminalPending = false, resumePending = false, continuedPending = false, stopReported = false;
    volatile uint32_t pendingWakeup = 0;
    volatile uint32_t syncGrantWakeup = 0;
    uint64_t sigPending = 0, sigMask = 0, wakeupTick = 0;
    Process* syncNext = nullptr;
    KRwLock *blockedOnRwLock = nullptr, *heldWriteLock = nullptr, *heldReadLock = nullptr;
    bool blockedAsWriter = false;
    int refCount = 0;
    unsigned depth = 0;
};
inline void ProcessRef(Process* p) { __atomic_add_fetch(&p->refCount, 1, __ATOMIC_ACQ_REL); }
inline void ProcessUnref(Process* p) { __atomic_sub_fetch(&p->refCount, 1, __ATOMIC_ACQ_REL); }
}  // namespace brook
