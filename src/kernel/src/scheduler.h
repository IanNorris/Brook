#pragma once

#include "process.h"
#include "sched_ops.h"
#include "ready_latency.h"
#include "runtime_accounting.h"
#include "sched_cpu_select.h"
#include "scheduler_proc_stats.h"

struct KernelCpuEnv;

namespace brook {

// ---------------------------------------------------------------------------
// Scheduler — preemptive with pluggable policy and SMP support
// ---------------------------------------------------------------------------

// Initialise the scheduler. Creates the idle process for the BSP.
void SchedulerInit();

// Create an idle process for an AP. Must be called from BSP before AP starts.
void SchedulerInitApIdle(uint32_t cpuIndex);

// Set the KernelCpuEnv pointer for a CPU (for syscall stack updates).
void SchedulerSetCpuEnv(uint32_t cpuIndex, KernelCpuEnv* env);

// Add a process to the ready queue.
void SchedulerAddProcess(Process* proc);
bool SchedulerAddProcessWithSeccomp(Process* proc, Process* parent);
struct SeccompFilter;
int SchedulerAttachSeccomp(Process* process, SeccompFilter* filter, bool synchronize);

// Remove a process from the ready queue.
void SchedulerRemoveProcess(Process* proc);

// Block the current process. Triggers an immediate reschedule.
void SchedulerBlock(Process* proc);
// The existing uninterruptible wait path, tagged for an actual block-device
// completion. Do not use for throttling, settling or ownership waits.
void SchedulerBlockIo(Process* proc);
// Current-thread wait with terminal-cancellation wakeup. Caller must unregister
// its wait records and unwind resources after return, then reach the ordinary
// kernel-operation boundary. Never use for mutex/ownership-grant waits.
void SchedulerBlockInterruptible(Process* proc);
// An exact absolute monotonic deadline, with a legacy tick hint for disabled
// clock-event admission, transient clock failure or a saturated local queue.
void SchedulerBlockInterruptibleUntil(Process* proc, uint64_t deadline, uint64_t fallbackTick);
uint64_t SchedulerHighresEarliest(uint32_t cpu);
bool SchedulerHighresExpire(uint32_t cpu, uint64_t now);
bool SchedulerHighresClockFallback(uint32_t cpu);
void SchedulerHighresDispatchIdle(uint32_t cpu);
#if defined(BROOK_HIGHRES_TRANSIENT)
enum class HighresModeResult : uint8_t;
struct HighresModeStatus;
HighresModeResult SchedulerRequestHighresMode(bool on, const uint64_t* expectedEpoch = nullptr,
                                             uint64_t* admittedEpoch = nullptr);
HighresModeStatus SchedulerHighresModeStatus();
#endif

// Like SchedulerBlockInterruptible, but a pending ordinary signal does not
// refuse the wait (senders still wake it). Only group termination (SIGKILL,
// a fatal default signal, exit_group) cancels admission and resumes it. For
// waits that check signals themselves or must not return EINTR; callers must
// recheck ProcessFatalPending() (process.h) after every return.
void SchedulerBlockKillable(Process* proc);

// Unblock a process — move it from Blocked back to Ready queue.
void SchedulerUnblock(Process* proc);
// Wake for a KMutex/KRwLock grant or KSemaphore permit. The granter sets proc->syncGrantWakeup under
// the lock's guard first. Unlike SchedulerUnblock it never touches pendingWakeup,
// so an outer wake latched on the same task survives the lock wait.
void SchedulerUnblockGrant(Process* proc);
void SchedulerContinue(Process* proc);

// Called from the LAPIC timer ISR on each CPU. `allowPreempt` should be true
// only when the interrupted context was preemptible user mode; wakeups and idle
// dispatch still run when false.
struct TimerWakeToken;
struct TimerIrqSchedulerStages;
void SchedulerTimerTick(bool allowPreempt, const TimerWakeToken* timerProbe=nullptr,bool periodicTimer=false,uint64_t interruptedRip=0,TimerIrqSchedulerStages* stages=nullptr);

// Diagnostic commit generation; saturated/out-of-range returns UINT64_MAX.
uint64_t SchedulerContextSwitchGeneration(unsigned cpu);

// Yield the current timeslice voluntarily.
extern "C" void SchedulerYield();
// syscallThread is the issuing thread when already known by the caller.
void SchedulerUserYield(const Process* syscallThread = nullptr);
struct UserSchedConfig;
uint8_t SchedulerUserPiRank(const Process* task);
enum class UserSchedChange : uint8_t { Nice, Param, Policy, Attributes };
int SchedulerSetUserPolicy(Process* caller, Process* target, UserSchedConfig requested,
                           UserSchedChange change, bool keepPolicy = false, bool keepParams = false);
int SchedulerUserPriority(Process* caller, uint32_t which, uint32_t who, bool set, int8_t nice);

// Most recent context switch on `cpu`: the process switched away from and
// how long (TSC ticks) it had held the CPU since the previous switch. Read
// on the same CPU right after being switched in, it names who ran meanwhile.
struct SchedulerSwitchInfo { uint64_t sequence = 0, fromRanTsc = 0; uint32_t fromPid = 0; bool fromKernel = false, fromIdle = false; };
SchedulerSwitchInfo SchedulerLastSwitch(uint32_t cpu);

// True once the BSP has dispatched its first process; blocking or yielding
// before then must not be attempted by drivers that also run during boot.
bool SchedulerIsRunning();

// Block the current process for approximately `ms` milliseconds.  Uses the
// same wakeup-tick path as sys_nanosleep so other CPUs / processes can run
// while we wait.  Safe to call from kernel/driver context that has a
// current Process; no-op in early boot before the scheduler is ready.
extern "C" void SchedulerSleepMs(uint32_t ms);

// Trampoline for kernel threads — drains requeue, enables interrupts,
// reads fn/arg from the kernel stack, and calls fn(arg).
void KernelThreadTrampoline();

// Start the scheduler on the BSP — picks the first ready process and enters user mode.
[[noreturn]] void SchedulerStart();

// Start the scheduler on an AP — enters the scheduling loop.
[[noreturn]] void SchedulerStartAp();

// Terminate the current process and reschedule. Never returns.
[[noreturn]] void SchedulerExitCurrentProcess(int status, int terminationSignal = 0);
// reimage: execve's de-thread (the caller lives on as the new program), not a group exit.
void SchedulerKillThreadGroup(uint16_t tgid, Process* caller, int exitStatus,
                              int terminationSignal = 0, bool reimage = false);
int SchedulerChildSubreaperControl(Process* proc,bool set,bool enabled);
// Serialize terminal state publication against block/wake/dispatch transitions.
// Enter before taking a sleeping-lock guard; leave after releasing it. Entry
// and fatal-state publication are serialized by readyLock, never a lock guard.
void SchedulerKernelRegionEnter(Process* proc);
void SchedulerKernelRegionLeave(Process* proc);
// Only at a completed syscall/user-fault boundary, user-mode tick, or final exit.
// Returns true if terminal delivery was committed; caller must not return to user.
bool SchedulerKernelOperationBoundary();
// Completed user-return boundary, with no outstanding kernel lock ownership.
void SchedulerRespectCurrentAffinity(Process* task = nullptr);
int SchedulerGetTaskAffinity(Process* task, uint64_t& mask);
int SchedulerSetTaskAffinity(Process* caller, Process* task, uint64_t requested);

// IRQ/lock-safe fatal signal request. Latches birth, marks all generation-matched
// members and releases snapshot holds without waiting for peer quiescence.
// Caller keeps anchor alive for this call; cooperative cancellation drains waits.
void SchedulerRequestFatalSignal(Process* anchor, int signal);
void SchedulerMarkTerminated(Process* proc, int waitStatus);
// Cleanup worker, after a forced-exit victim is off-CPU: when its whole thread
// group is now terminated and quiesced, close the group's shared descriptors.
// Linux releases files when the last task exits, not when the parent reaps.
void SchedulerReleaseDeadGroupFiles(Process* member);
// Request a stop without yielding (for the syscall signal-return path).
void SchedulerMarkStopped(Process* proc, int signal = 19);
// Drop an owned wait reference and notify a parent if this made it reapable.
void SchedulerReleaseWaitReference(Process* proc);
// Registry-pinned lookup; caller must ProcessUnref the returned identity.
Process* SchedulerFindProcessReference(uint16_t pid);
Process* SchedulerFindVisibleProcessReference(const PidNamespace* view, uint32_t tid);
// pidfd readiness: has this exact task (id + incarnation) exited? A task already
// reaped, or whose id was recycled, counts as exited and not present. With
// wholeGroup the task's other threads must have exited too.
struct TaskExitState { bool present; bool exited; };
TaskExitState SchedulerTaskExitState(uint16_t pid, uint64_t incarnation, bool wholeGroup);
uint32_t SchedulerVisibleParentTid(const Process* process, const PidNamespace* view);
uint32_t SchedulerTranslateProcessGroup(const Process* process, uint32_t group, bool toGlobal);
uint32_t SchedulerCollectVisibleSignalTargets(Process* caller, int32_t selector,
                                               Process** targets, uint32_t capacity);
int SchedulerGetProcessGroup(Process* caller, uint32_t tid, bool session);
int SchedulerSetProcessGroup(Process* caller, uint32_t tid, uint32_t destination);
int SchedulerCreateSession(Process* caller);
// True only after every task, including terminated but not-yet-reaped tasks,
// of this exact non-reused group has left the scheduler registry.
bool SchedulerThreadGroupGone(uint16_t tgid,uint64_t incarnation);
#ifdef BROOK_REGISTER_TEST_HOOKS
bool SchedulerTestTargetApic(Process* actor,uint16_t pid,uint8_t* apic);
#endif
// Recovery worker only. Successful enumeration owns both refs; caller drops
// them with ProcessUnref/AddressSpaceUnref. Selection performs no allocation.
bool SchedulerNextOomCandidate(uint16_t after,Process**,AddressSpaceState**);
bool SchedulerOomCommitVictim(Process*,AddressSpaceState*,uint64_t incarnation);
bool SchedulerOomGroupPresent(uint16_t tgid,uint64_t incarnation);
bool SchedulerOomEpisodePresent(uint64_t episode);
// PI caller pins proc, serializes donation updates and never calls under a
// scheduler lock. 255 withdraws donation; 0..3 are internal scheduler ranks.
void SchedulerSetPiDonation(Process* proc, uint8_t rank);
// Registry lock serializes a foreign reader's AS pin with exec replacement.
AddressSpaceState* SchedulerReferenceProcessAddressSpace(uint16_t pid, uint64_t incarnation, bool* exists);
void SchedulerReplaceProcessAddressSpace(Process* process, AddressSpaceState* replacement);

// Resolve a timer target under the process registry lock; returns only a token.
bool SchedulerTimerTargetIncarnation(Process* owner, int32_t tid, uint16_t* globalTid, uint64_t* incarnation);

// Get the current process running on this CPU (nullptr if none).
Process* SchedulerCurrentProcess();

// Get the number of processes in the run queue.
uint32_t SchedulerReadyCount();

// Allocate a unique PID.
TaskIdStats SchedulerTaskIdStats();
uint16_t SchedulerAllocPid(); // Kernel/internal allocation; returns zero on exhaustion.
uint16_t SchedulerAllocUserPid(); // Holds a birth lease until publish or free.
uint16_t SchedulerAllocDebugUserPid(uint64_t tag);
bool SchedulerRegisterDebugJobBudget(uint64_t tag,uint32_t limit);
bool SchedulerForgetDebugJobBudget(uint64_t tag);
struct DebugJobBudgetSnapshot { uint32_t limit,reserved,peak,denied; };
bool SchedulerDebugJobBudgetSnapshot(uint64_t tag,DebugJobBudgetSnapshot& snapshot);
uint32_t SchedulerAvailableTaskSlots(const Process* caller);
// Lifecycle coordinator only: close after app-save/close handling, before the
// final user-task census. pending==0 alone does NOT imply users have exited.
uint32_t SchedulerSetUserBirthClosed(bool closed);
void SchedulerUserBirthStatus(bool* closed,uint32_t* pending);
void SchedulerFreePid(uint16_t pid);

// Snapshot a selected child event. Return 1 for an event, 0 for eligible
// children without an event, or -ECHILD. Options use Linux W* bit values.
// Consumption detaches a zombie atomically; destruction finishes before return.
struct ChildWaitSnapshot {
    int32_t pid, status, code;
    uint32_t uid;
    uint64_t userTicks, sysTicks;
    uint64_t incarnation;
};
int SchedulerWaitChild(Process* caller, int selector, uint32_t id,
                       uint32_t options, ChildWaitSnapshot* result);
void SchedulerDumpChildState(uint16_t parentPid, uint16_t targetPid);
// A job tag cannot match a reused PID. Counts include all descendant process
// groups; originalGroupTasks separately describes the initial POSIX group.
struct DebugJobSnapshot {
    uint32_t liveTasks, originalGroupTasks;
    bool leaderPresent, leaderExited;
};
DebugJobSnapshot SchedulerDebugJobSnapshot(uint64_t job, uint16_t leaderPid,
                                          uint64_t leaderIncarnation);
void SchedulerStop(Process* proc, int signal = 19);

// Find a non-terminated process whose name (basename, possibly suffixed
// by SpawnProcess with `_NN`) matches the given basename.  Used by the
// shell to make `run-once` idempotent — re-sourced launcher scripts
// must not double-spawn long-running helpers like waylandd.  Returns
// nullptr if no live match is found.
Process* SchedulerFindProcessByBaseName(const char* basename);

// Complete a destroyed thread's shared-AS hold and notify a now-waitable parent.
void SchedulerReleaseThreadAddressSpace(Process* thread);

// Snapshot of a process for procfs.
struct ProcessSnapshot {
    uint32_t uid,euid,gid,egid,suid,sgid;
    uint16_t pid;
    uint16_t parentPid;
    uint16_t tgid;
    uint64_t incarnation;
    uint64_t groupIncarnation;
    uint32_t threadCount;
    uint16_t pgid;
    uint16_t sid;
    ProcessState state;
    char name[32];
    uint64_t stackBase;
    uint64_t stackTop;
    uint64_t programBreak;
    int32_t runningOnCpu;
    int8_t nice;
    uint8_t schedulingPolicy, realtimePriority;
    uint64_t userTicks;
    uint64_t sysTicks;
    char exePath[256];
    char cwd[256];
    // Syscall/wait diagnostics (/proc/<pid>/syscall, wchan, `proc blocked`).
    bool kernelThread;
    bool blockedOnRwLock;
    bool noNewPrivs;
    bool seccompFiltered;
    uint64_t syscallNr;
    uint64_t syscallArgs[6];
    uint64_t syscallSp, syscallPc;
    uint64_t nofileSoft, nofileHard; // RLIMIT_NOFILE of the thread group (/proc/<pid>/limits)
    uint64_t syscallEntryMs;   // thread_diag.h stamp; 0 when not inside a syscall
    char comm[16];             // per-thread comm, empty when unset
    uint64_t blockedSinceMs;
    uint64_t wakeupTick;
    uint64_t blockSites[ProcWaitSiteDepth];
    // Filled for a retained PID namespace view. Internal identity stays above.
    uint32_t viewTid, viewTgid, viewParent, viewGroup, viewSession;
    uint32_t namespaceTids[PidNamespaceIds::MaxDepth + 1];
    unsigned namespaceTidCount;
};

// Retained proc mounts enumerate and look up only this PID view. Numeric
// cursors select the lowest remaining local ID, independently of registry order.
bool SchedulerSnapshotProcView(const PidNamespace* view, uint32_t tid, uint32_t minTid,
                               uint16_t tgid, uint64_t group, bool leadersOnly,
                               ProcessSnapshot* out);

// Take a snapshot of all processes.  Fills `out` with up to `maxCount` entries.
// Returns the number of entries written.
uint32_t SchedulerSnapshotProcesses(ProcessSnapshot* out, uint32_t maxCount);
// The visitor runs under the process-list lock. It must not block or
// attempt process-list operations. Returns the number of visits accepted.
uint32_t SchedulerVisitProcesses(bool (*visit)(Process*, void*), void* context);

// Compact diagnostic snapshot: one registry lock, no pointers, AS locks or
// per-task group scans. Task state/CPU counters may change concurrently.
struct DebugTaskSnapshot {
    uint16_t pid,parentPid,tgid;
    uint64_t incarnation,groupIncarnation,launchId,userTicks,sysTicks;
    uint32_t uid,euid,gid,egid,suid,sgid;
    int32_t runningOnCpu;
    ProcessState state;
    bool kernel,systemService;
    char name[32];
};
uint32_t SchedulerSnapshotDebugTasks(DebugTaskSnapshot* out,uint32_t capacity,
                                   uint32_t* total,uint64_t* beginTick,uint64_t* endTick);

// Snapshot a single process by PID. Returns true if found.
bool SchedulerSnapshotProcess(uint16_t pid, ProcessSnapshot* out);

// Generation-bound live group lookup; tid=0 selects the lowest live TID at
// or above minTid. No Process pointer escapes the registry lock.
bool SchedulerSnapshotTask(uint16_t tgid, uint64_t groupIncarnation,
                           uint16_t tid, uint32_t minTid, ProcessSnapshot* out);
uint32_t SchedulerCountTasks(uint16_t tgid, uint64_t groupIncarnation);

// Read-only thread-group snapshots and a retained matching address space.
AddressSpaceState* SchedulerCoreDumpThreads(uint16_t pid,CoreThreadNote*,uint32_t capacity,
                                             CoreProcessNote&,CoreDumpResult&,uint64_t incarnation,
                                             uint64_t* capturedIncarnation);

// Cumulative scheduler stats for /proc/stat
uint64_t SchedulerGetTotalForks();
SchedulerProcStats SchedulerReadProcStats();
void SchedulerGetReapedTicks(uint64_t& userTicks, uint64_t& sysTicks);

// Get total and running process counts for /proc/loadavg
void SchedulerGetProcessCounts(uint32_t& total, uint32_t& running);

// Get EWMA load averages (each value * 1000 for fixed-point)
void SchedulerGetLoadAvg(uint32_t& avg1, uint32_t& avg5, uint32_t& avg15);

// Snapshot of an open fd for /proc/PID/fd/.
struct FdSnapshot {
    uint8_t  type;      // FdType as uint8_t
    uint32_t flags;     // statusFlags (O_* flags)
    uint64_t seekPos;
    char     path[64];  // dirPath or type name
    // AF_UNIX sockets: bytes queued for this end to read, and written by it but not yet read
    // by the peer. ~0u when not applicable. A racy diagnostic read, not a readiness test.
    uint32_t rxQueued, txQueued;
};

// Get the Nth open fd for a process. Returns the fd number in outFd, info in outSnap.
// cookie is the iteration index (0, 1, 2, ...). Returns false when no more fds.
bool SchedulerGetFdByIndex(uint16_t pid, uint32_t index, int* outFd, FdSnapshot* outSnap, uint64_t incarnation = 0);

// Get info about a specific fd of a process. Returns false if fd not open.
bool SchedulerGetFdInfo(uint16_t pid, int fd, FdSnapshot* outSnap, uint64_t incarnation = 0);

// Get per-CPU tick counters for /proc/stat.
// Writes busy and idle tick counts for CPU `cpuIndex`.
void SchedulerGetCpuTicks(uint32_t cpuIndex, uint64_t& busyTicks, uint64_t& idleTicks);

// Return the process currently running on the given CPU (nullptr if none/invalid).
Process* SchedulerGetCpuProcess(uint32_t cpuIndex);

// Running-interval total; remote siblings are committed at their own timer/
// dispatch boundary. Includes kernel/IRQ work, excludes reported host steal.
bool SchedulerCpuTime(Process* proc, bool group, uint64_t* result);
struct FsContext;
bool SchedulerCanChangeUserNamespace(const Process* task, const FsContext* context);
void SchedulerCommitExecThreadIdentity(Process* proc);
struct RuntimeStatus {
    RuntimeDiagnostics diagnostics{};
    RuntimeDebtStatus debt{};
    uint64_t storageBytes = 0, stealCpuMask = 0;
    bool stableClock = false;
};
void SchedulerRuntimeStatus(RuntimeStatus* output);
bool SchedulerRuntimeHistoryControl(int mode, bool reset);
bool SchedulerRuntimeHistoryRead(unsigned cpu, RuntimeHistorySnapshot* output, bool entries=true);
struct PolicyServiceStatus {
    const char* name = "none";
    uint64_t stateBytes = 0, ledgerSinceSelectionNs = 0;
    SchedDebugInfo debug{};
    bool hasQueueDebug = false;
};
void SchedulerPolicyServiceStatus(PolicyServiceStatus* output);

// Register a scheduling policy. Called by scheduler modules during init().
// Required callbacks and the shared state bound are validated. A different
// table cannot replace an existing name. Registered modules must stay resident;
// the module loader does not yet have an unregister/quiescence contract.
// Providers of the table/name/callbacks are permanently retained before publish.
// Heap-owned tables and policy unregister/hot replacement are not supported.
extern "C" bool SchedulerRegisterPolicy(const SchedOps* ops);

// Switch to a registered policy by name. Returns true on success.
// Serializes policy state replacement with callbacks and task birth. Rebuilds
// only off-CPU Ready entries; running/blocked tasks retain initialized entries.
bool SchedulerSwitchPolicy(const char* name);

// Get the name of the currently active scheduling policy.
const char* SchedulerPolicyName();

// Runtime-off queue-entry-to-dispatch diagnostics. Copies under readyLock;
// callers format/send after release. No blocked-time or wakeup-IPI measurement.
void SchedulerReadyLatency(ReadyLatencyAction action, ReadyLatencySnapshot* output);
bool SchedulerReadyLatencyWatch(uint32_t pid);
int SchedulerRunProbeControl(Process* caller, unsigned operation, brook_sched_run_sample* output);

// int30p sched_yield / wake placement toggles (boot features sched-yield-fast,
// sched-wake-idle; both default on). Mode: -1 query, 0 off, 1 on. Returns the
// resulting mode. SchedulerApplyBootFeatures reads the boot overrides once.
bool SchedulerYieldFastMode(int mode);
bool SchedulerWakeIdleMode(int mode);
void SchedulerApplyBootFeatures();
struct SchedulerYieldStats {
    SchedYieldCounters yield;
    SchedWakeCounters wake;
    uint64_t idleMask = 0, kickPendingMask = 0;
    uint32_t cpus = 0, readyHint = 0;
    uint16_t core[SchedCpuSelectMax]{};
};
void SchedulerYieldStatsRead(SchedulerYieldStats* out, bool reset);

// Panic-safe process enumeration — no locks, assumes all other CPUs halted.
uint32_t PanicGetProcessCount();
Process* PanicGetProcess(uint32_t index);

// Dump all thread states to serial (for debugging hangs).
void SchedulerDumpThreadStates();

// Bounded launch-feedback liveness query; excludes kernel worker threads.
bool SchedulerLaunchHasLiveProcesses(uint64_t launchId);

} // namespace brook
