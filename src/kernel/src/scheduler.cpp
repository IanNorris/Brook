#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
#include "debug_pairing_worker.h"
#include "debug_bridge_v3.h"
#endif
#include "core_autodump.h"
#include "sched_watchdog.h"
#include "fault_guard.h"
#include "resource_limits.h"
#include "process_fs.h"
#include "user_copy.h"
#include "scheduler.h"
#include "pipe.h"
#include "seccomp.h"
#include "pid_namespace.h"
#include "cpu_idle.h"
#include "scheduler_affinity.h"
#include "robust_futex.h"
#include "irq_accounting.h"
#include "idle_irq_accounting.h"
#include "sched_decision_trace.h"
#include "sched_lock_trace.h"
#include "sched_lock_owner.h"
#include "sched_lock_stats.h"
#include "lock_watch.h"
#include "sched_lock_claim.h"
#include "kernel_region.h"
#include "timer_irq_arrivals.h"
#include "module.h"
#include "posix_timer.h"
#include "sysv_sem.h"
#include "process.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "rtx_pairing_worker_lease.h"
#endif
#include "panic.h"
#include "cpu.h"
#include "smp.h"
#include "apic.h"
#include "memory/virtual_memory.h"
#include "memory/user_mapping.h"
#include "memory/physical_memory.h"
#include "memory/heap.h"
#include "memory/address.h"
#include "gdt.h"
#include "serial.h"
#include "spinlock.h"
#include "sched_ops.h"
#include "sched_restore.h"
#include "profiler.h"
#include "device.h"
#include "sync/krwlock.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "process_ids.h"
#include "process_user_namespace.h"

#include <stdint.h>
#include "clock_interval.h"
#include "runtime_accounting.h"
#include "wake_scan_handoff.h"
#include "sched_cpu_select.h"
#include "boot_features.h"
#include "highres_deadline.h"


// Context switch — implemented in context_switch.S
extern "C" void context_switch(brook::SavedContext* oldCtx, brook::SavedContext* newCtx,
                                brook::FxsaveArea* oldFx, brook::FxsaveArea* newFx,
                                volatile int32_t* oldRunningOnCpu);

// Futex wake — implemented in syscall.cpp, called for clear_child_tid on thread exit
extern "C" int64_t FutexWake(uint64_t owner, uint64_t uaddr, uint32_t maxWake,
                              uint32_t wake_bitset = 0xFFFFFFFFu);
extern "C" void FutexCancelProcess(brook::Process* proc);

// Ext2 lock state diagnostic — implemented in ext2_vfs.cpp
extern "C" void Ext2DumpLockState();

// FatFS lock state diagnostic — implemented in fatfs_vfs.cpp
extern "C" void FatFsDumpLockState();

// Enter user mode for the first time (existing function in syscall.cpp).
namespace brook { void SwitchToUserMode(uint64_t userRsp, uint64_t userRip); }

namespace brook {

extern "C" int ProcessDumpFreeLog(void* ptr);  // BRO-176 diag (process.cpp)

// ---------------------------------------------------------------------------
// Interrupt-safe spinlock for scheduler
// ---------------------------------------------------------------------------
// This spinlock saves/restores RFLAGS.IF to prevent deadlock when the timer
// ISR fires while a syscall path holds the lock on the same CPU.

struct SchedLock {
    volatile uint32_t next   = 0;
    volatile uint32_t serving = 0;
    bool traced = false;
    bool ownerObserved = false;
    uint8_t statId = 0;          // SchedLockStats row: 0 ready, 1 all-process, 2 pid
    bool publishReady = false;   // publish the lock-free ready hint on release
    // Statistics only, written by the owner: previous release time and the
    // current hold. Both stay zero/invalid while statistics are off.
    uint64_t lastReleaseTsc = 0;
    LockStatHold statHold{};
};

// Unfair claims avoid handing the lock to a descheduled vCPU (see
// sched_lock_claim.h). Selected at boot when CPUID reports a hypervisor;
// `sched lock-mode` switches at runtime (mixed acquirers stay correct).
static uint32_t g_schedLockUnfair = 0;
static constexpr uint64_t SCHEDLOCK_UNFAIR_SPIN_BUDGET = 1ULL << 16;
static SchedLockStats g_lockStats;
static inline uint64_t SchedLockTsc()
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t(hi) << 32) | lo;
}
static inline uint64_t SchedLockSteal(uint32_t cpu)
{
    uint64_t steal = 0;
    if (KvmStealAvailable(cpu) && !KvmStealReadNs(cpu, &steal)) steal = 0;
    return steal;
}
static void PublishReadyHintLocked();

static ReadyLockOwnerObservation g_readyOwner;
void SchedulerReadyLockOwnerMode(bool enabled){g_readyOwner.Mode(enabled);}
bool SchedulerReadyLockYieldMode(bool enabled){return g_readyOwner.YieldMode(enabled);}
void SchedulerReadyLockOwnerRead(ReadyLockOwnerSnapshot* out){g_readyOwner.Read(SmpGetCpuCount(),out);}

static SchedulerLockTrace g_lockTrace;
static RuntimeSample LockTraceNow(uint32_t cpu)
{
    return RuntimeReadSample(KvmStealAvailable(cpu),[](uint64_t* wall){return ReadStableElapsedClockNs(wall);},
        [cpu](uint64_t* steal){return KvmStealReadNs(cpu,steal);});
}
static LockTraceToken LockTraceReserved(SchedLock& lock,uint32_t ticket,const char* caller)
{
    if(!lock.traced || !g_lockTrace.Enabled())return {};
    const auto state=g_lockTrace.State();const auto cpu=SmpCurrentCpuIndex();
    return g_lockTrace.Reserve(cpu,ticket,LockTraceNow(cpu),KvmStealAvailable(cpu),reinterpret_cast<uint64_t>(caller),state);
}
static void LockTraceAcquired(const LockTraceToken& token)
{
    if(token)g_lockTrace.Acquired(token,LockTraceNow(token.cpu));
}
static LockTraceToken LockTraceReleasing(SchedLock& lock)
{
    if(!lock.traced || !g_lockTrace.HasActive())return {};
    const auto cpu=SmpCurrentCpuIndex();
    return g_lockTrace.Releasing(cpu,__atomic_load_n(&lock.serving,__ATOMIC_ACQUIRE),LockTraceNow(cpu));
}
static void LockTraceReleased(const LockTraceToken& token)
{
    if(token)g_lockTrace.Released(token,LockTraceNow(token.cpu));
}

// ~25 million cycles at 2.5GHz ≈ 10ms — generous for any SchedLock
// critical section, which should be <1µs.
static constexpr uint64_t SCHEDLOCK_TIMEOUT_SPINS = 50000000ULL;

// Returns true when the ticket was not already current (the caller waited).
static inline bool SchedLockWaitForTicket(SchedLock& lock,uint32_t ticket,const char* caller)
{
    uint64_t spins = 0,nextOwnerSample=64;bool ownerHintSpent=false;
    const bool observeOwner=lock.ownerObserved && g_readyOwner.Enabled();
    const auto observerCpu=observeOwner?SmpCurrentCpuIndex():0;
    while (__atomic_load_n(&lock.serving, __ATOMIC_ACQUIRE) != ticket)
    {
        if(observeOwner){
            if(!spins)g_readyOwner.Waiting(observerCpu);
            if(spins==nextOwnerSample){
                g_readyOwner.ObserveWait(observerCpu,ticket,ownerHintSpent,[&]{return __atomic_load_n(&lock.serving,__ATOMIC_ACQUIRE);},
                    [](unsigned cpu,uint8_t* hint){return KvmStealReadPreempted(cpu,hint);},
                    [](unsigned cpu,int64_t* result){return KvmSchedYield(cpu,result);},
                    []{uint64_t flags;__asm__ volatile("pushfq; pop %0" : "=r"(flags) :: "memory");return flags;});
                nextOwnerSample*=2;
            }
        }
        __asm__ volatile("pause" ::: "memory");
        if (++spins > SCHEDLOCK_TIMEOUT_SPINS)
        {
            // Keep IF=0: a timer interrupt here would reserve another scheduler
            // ticket on this stack while the original wait is unresolved.
            // SerialPrintf polls the UART and preserves IF; its serial lock is
            // still a dependency, so this does not guarantee panic delivery.
            SerialPrintf("\n*** SCHEDLOCK DEADLOCK: %s waiting for ticket %u, "
                         "serving %u (spun %llu times) ***\n",
                         caller, ticket,
                         __atomic_load_n(&lock.serving, __ATOMIC_RELAXED),
                         (unsigned long long)spins);
            KernelPanic("SchedLock deadlock detected in %s "
                        "(ticket=%u serving=%u)",
                        caller, ticket,
                        __atomic_load_n(&lock.serving, __ATOMIC_RELAXED));
        }
    }
    return spins!=0;
}
// Unfair claim with the same owner observation/yield checkpoints as the FIFO
// wait. Exhausting the budget reserves a FIFO ticket (bounded starvation).
static inline uint32_t SchedLockClaimUnfair(SchedLock& lock,const char* caller,bool* contended)
{
    const bool observeOwner=lock.ownerObserved && g_readyOwner.Enabled();
    const auto observerCpu=observeOwner?SmpCurrentCpuIndex():0;
    uint64_t nextOwnerSample=64;bool ownerHintSpent=false;
    return TicketUnfairAcquire(&lock.next,&lock.serving,SCHEDLOCK_UNFAIR_SPIN_BUDGET,
        [&](uint64_t spins){
            if(observeOwner){
                if(spins==1)g_readyOwner.Waiting(observerCpu);
                if(spins==nextOwnerSample){
                    g_readyOwner.ObserveUnfairWait(observerCpu,ownerHintSpent,[&]{return __atomic_load_n(&lock.serving,__ATOMIC_ACQUIRE);},
                        [](unsigned cpu,uint8_t* hint){return KvmStealReadPreempted(cpu,hint);},
                        [](unsigned cpu,int64_t* result){return KvmSchedYield(cpu,result);},
                        []{uint64_t flags;__asm__ volatile("pushfq; pop %0" : "=r"(flags) :: "memory");return flags;});
                    nextOwnerSample*=2;
                }
            }
            __asm__ volatile("pause" ::: "memory");
        },
        [&](uint32_t ticket){SchedLockWaitForTicket(lock,ticket,caller);},contended);
}
static inline void SchedLockStatsAcquired(SchedLock& lock,const char* caller,uint32_t line,bool contended,
                                          uint32_t cpu,uint64_t startTsc,uint64_t startSteal)
{
    g_lockStats.Acquired(cpu,lock.statId,caller,line,contended,startTsc,startSteal,SchedLockTsc(),
                         SchedLockSteal(cpu),lock.lastReleaseTsc,&lock.statHold);
    lock.lastReleaseTsc=0;
}
// Owner only, before the releasing store.
static inline void SchedLockStatsReleasing(SchedLock& lock)
{
    if(__builtin_expect(lock.statHold.valid,0)){
        const uint32_t cpu=lock.statHold.cpu;const uint64_t now=SchedLockTsc();
        g_lockStats.Released(cpu,lock.statId,&lock.statHold,now,SchedLockSteal(cpu));
        lock.lastReleaseTsc=now;
    }else if(lock.lastReleaseTsc)lock.lastReleaseTsc=0;
}
static inline uint64_t SchedLockAcquire(SchedLock& lock,const char* caller=__builtin_FUNCTION(),
                                        uint32_t line=__builtin_LINE())
{
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    const bool stats=__builtin_expect(g_lockStats.Enabled(),0);
    uint32_t statCpu=0;uint64_t startTsc=0,startSteal=0;
    if(stats){statCpu=SmpCurrentCpuIndex();startTsc=SchedLockTsc();startSteal=SchedLockSteal(statCpu);}
    bool contended=false;uint32_t ticket;LockTraceToken trace{};
    if(__atomic_load_n(&g_schedLockUnfair,__ATOMIC_RELAXED)){
        // The lock trace reserves after the claim here: its wait bracket
        // covers only a fallback/stale FIFO wait, not the unfair spin.
        ticket=SchedLockClaimUnfair(lock,caller,&contended);
        trace=LockTraceReserved(lock,ticket,caller);
    }else{
        ticket=__atomic_fetch_add(&lock.next,1,__ATOMIC_RELAXED);
        trace=LockTraceReserved(lock,ticket,caller);
        contended=SchedLockWaitForTicket(lock,ticket,caller);
    }
    if(lock.ownerObserved && g_readyOwner.Enabled())g_readyOwner.Acquired(SmpCurrentCpuIndex(),ticket);
    LockTraceAcquired(trace);
    if(stats)SchedLockStatsAcquired(lock,caller,line,contended,statCpu,startTsc,startSteal);
    LockWatchAcquire(&lock,LockWatchKind::Scheduler);
    return flags;
}

static inline void SchedLockRelease(SchedLock& lock, uint64_t savedFlags)
{
    if(lock.publishReady)PublishReadyHintLocked();
    SchedLockStatsReleasing(lock);
    const auto trace=LockTraceReleasing(lock);
    if(lock.ownerObserved && g_readyOwner.Owner())g_readyOwner.Releasing(SmpCurrentCpuIndex(),__atomic_load_n(&lock.serving,__ATOMIC_RELAXED));
    LockWatchRelease(&lock);
    __atomic_fetch_add(&lock.serving, 1, __ATOMIC_RELEASE);
    LockTraceReleased(trace);
    if (savedFlags & 0x200)
        __asm__ volatile("sti" ::: "memory");
}

// Release the lock WITHOUT touching RFLAGS.IF. Used by the held-across-pick
// dispatch path (DoSwitch): the scheduler decision holds g_readyLock with IF=0
// from PickNextLocked through the runningOnCpu claim, then drops the lock here
// immediately before context_switch — IF must stay 0 across the switch (the
// resumed thread restores its own IF), exactly as the pre-existing commit path
// did. This closes the BRO-176 lost-enqueue window: previously the lock was
// released (re-enabling IF) BEFORE DoSwitch's claim, leaving a gap in which
// (a) the picked proc was out of the ready queue but not yet claimed, and
// (b) a timer could divert this CPU. Both vanish when pick+claim are one
// IF=0 critical section.
static inline void SchedLockReleaseRaw(SchedLock& lock)
{
    if(lock.publishReady)PublishReadyHintLocked();
    SchedLockStatsReleasing(lock);
    const auto trace=LockTraceReleasing(lock);
    if(lock.ownerObserved && g_readyOwner.Owner())g_readyOwner.Releasing(SmpCurrentCpuIndex(),__atomic_load_n(&lock.serving,__ATOMIC_RELAXED));
    LockWatchRelease(&lock);
    __atomic_fetch_add(&lock.serving, 1, __ATOMIC_RELEASE);
    LockTraceReleased(trace);
}

// ---------------------------------------------------------------------------
// Per-CPU state
// ---------------------------------------------------------------------------

static constexpr uint32_t SCHED_MAX_CPUS = 64;

struct DecisionDispatchTiming {
    uint64_t epoch=0,pid=0,incarnation=0,generation=0;
    RuntimeSample begin{},drain{};
    bool drained=false;
};
struct PerCpuSchedState {
    Process*         currentProcess;
    Process*         idleProcess;
    uint64_t         sliceStartTick;
    KernelCpuEnv*    cpuEnv;
    DecisionDispatchTiming decisionDispatch{};
    uint64_t decisionRip=0;
    bool decisionActive=false,decisionPeriodic=false;
    Process*         pendingRequeue;   // Owns a ProcessRef until post-switch drain
    Process*         pendingRetire;    // Owns a ProcessRef until post-switch retirement
    volatile uint64_t busyTicks;      // ticks spent running non-idle processes
    volatile uint64_t idleTicks;      // ticks spent in idle process
    // Last context switch on this CPU (diagnostics; SchedulerLastSwitch).
    uint64_t switchSeq, lastDispatchTsc, lastFromRanTsc;
    uint32_t lastFromPid; bool lastFromKernel, lastFromIdle;
};

static PerCpuSchedState g_perCpu[SCHED_MAX_CPUS] = {};
// Per-CPU commit generation for diagnostic timer-frame suspension detection.
// Written only by this CPU with IF=0 immediately before all context_switch calls.
struct alignas(64) ContextSwitchGeneration {uint64_t value=0;};
static ContextSwitchGeneration g_contextSwitchGeneration[SCHED_MAX_CPUS]{};
uint64_t SchedulerContextSwitchGeneration(unsigned cpu){
    return cpu<SCHED_MAX_CPUS?__atomic_load_n(&g_contextSwitchGeneration[cpu].value,__ATOMIC_RELAXED):~uint64_t(0);
}
static void ContextSwitchCommitted(unsigned cpu){
    // Every dispatch path (DoSwitch, exit, first dispatch) passes here with IF=0.
    SchedWatchdogProgress();
    const auto old=SchedulerContextSwitchGeneration(cpu);
    if(old!=~uint64_t(0))__atomic_store_n(&g_contextSwitchGeneration[cpu].value,old+1,__ATOMIC_RELAXED);
}


// ---------------------------------------------------------------------------
// Reschedule IPI — kick an idle CPU to pick up a newly-enqueued process
// ---------------------------------------------------------------------------

// Placement hint copied from a task while the caller still pins it (int30p).
static uint64_t ProcessAllowedCpus(const Process* task)
{
    const auto pin = __atomic_load_n(&task->cpuAffinity, __ATOMIC_ACQUIRE);
    const auto mask = __atomic_load_n(&task->userCpuMask, __ATOMIC_ACQUIRE);
    return SchedulerTaskCpuMask(pin, mask);
}

struct WakeHint { uint64_t allowed = ~uint64_t{0}; int prev = -1; };
static WakeHint SchedulerWakeHint(const Process* task)
{
    if (!task) return {};
    return {ProcessAllowedCpus(task),
            int(__atomic_load_n(&task->schedLastCpu, __ATOMIC_RELAXED)) - 1};
}
// Defined after the ready hint (needs the queue length).
static void KickIdleCpu(WakeHint hint = {});

// Helpers
static inline uint32_t ThisCpu() { return SmpCurrentCpuIndex(); }

// Drain per-CPU bookkeeping after context_switch — forward declared, defined below.
static bool DrainPostSwitch(uint32_t cpu);
static bool SchedulerConsumeDeferredWake(Process* proc, uint64_t now, bool afterSwitch);
static void SchedulerMakeReadyLocked(Process* proc);
static void DoSwitch(Process* oldProc, Process* newProc, bool requeueOld, bool holdingReadyLock);

// Update the per-CPU syscall stack pointer.
static inline void SetSyscallStack(uint32_t cpuIdx, uint64_t stackTop)
{
    if (g_perCpu[cpuIdx].cpuEnv)
        g_perCpu[cpuIdx].cpuEnv->syscallStack = stackTop;
}

static void CopyProcessNameForLog(const Process* proc, char out[33])
{
    if (!proc)
    {
        out[0] = '?';
        out[1] = '\0';
        return;
    }

    uint32_t i = 0;
    for (; i < 32 && proc->name[i]; ++i)
    {
        char ch = proc->name[i];
        out[i] = (ch >= 32 && ch <= 126) ? ch : '?';
    }
    out[i] = '\0';
}

// ---------------------------------------------------------------------------
// Scheduler state
// ---------------------------------------------------------------------------

// Pluggable scheduling policy (loaded at init, called through vtable).
static const SchedOps* g_schedOps = nullptr;
static uint8_t g_schedStateStorage[SCHED_POLICY_STATE_CAPACITY] __attribute__((aligned(16)));
static void*   g_schedState = g_schedStateStorage;

// Policy registry — modules register here; we can switch at runtime.
static constexpr uint32_t MAX_SCHED_POLICIES = 8;
static const SchedOps* g_registeredPolicies[MAX_SCHED_POLICIES] = {};
static uint32_t g_registeredPolicyCount = 0;

// PID → Process* lookup (for converting PickNext pid back to Process*).
static Process* g_pidToProcess[SCHED_MAX_PIDS] = {};

// Keep the pluggable queue authoritative for membership. The mirror permits
// priority selection without destructive picks or changes to the policy ABI.
static uint64_t g_userReady[(SCHED_MAX_PIDS + 63) / 64];
static uint32_t g_userShapedCount;
// Separate head and tail insertions preserve FIFO ordering on changes.
static constexpr uint64_t UserSchedOrderStart = uint64_t{1} << 63;
static uint64_t g_userSchedFront = UserSchedOrderStart;
static uint64_t g_userSchedOrder = UserSchedOrderStart;
static uint64_t g_userFairFloor;
static UserSchedRtBudget g_userRtBudgets[SCHED_MAX_CPUS];
static bool UserActualDonationLocked(const Process* task);
static uint8_t PiEffectiveRankLocked(const Process* proc);

uint8_t SchedulerUserPiRank(const Process* task)
{
    if (task->isKernelThread) {
        constexpr uint8_t ranks[] = {0, 115, 120, 125};
        return ranks[task->schedPriority];
    }
    const auto config = SchedulerGetUserPolicy(task);
    if (UserSchedRealtime(config.policy)) return 100 - config.priority;
    if (config.policy == UserSchedIdle) return 191;
    if (config.policy == UserSchedBatch) return 160 + config.nice;
    return 120 + config.nice;
}

static bool UserShaped(UserSchedConfig config)
{
    return config.policy != UserSchedOther || config.nice != 0;
}

static void UserPublishTaskLocked(Process* task)
{
    if (!task->isKernelThread && UserShaped(SchedulerGetUserPolicy(task))) ++g_userShapedCount;
}

static uint64_t UserQueueOrderLocked(bool head)
{
    if (head) {
        if (g_userSchedFront == 1) __builtin_trap(); // Never collide with the unset key.
        return --g_userSchedFront;
    }
    if (g_userSchedOrder == ~uint64_t{0}) __builtin_trap();
    return ++g_userSchedOrder;
}

static void UserReadyMark(Process* task)
{
    if (!task->userSchedOrder) {
        task->userSchedOrder = UserQueueOrderLocked(false);
        if (task->userSchedVruntime < g_userFairFloor)
            task->userSchedVruntime = g_userFairFloor;
    }
    g_userReady[task->pid / 64] |= uint64_t{1} << (task->pid % 64);
}

static void UserReadyUnmark(uint16_t pid)
{
    g_userReady[pid / 64] &= ~(uint64_t{1} << (pid % 64));
}

static uint64_t SchedRunNow()
{
    uint64_t now = 0;
    return ReadStableElapsedClockNs(&now) ? now : 0;
}

static void SchedRunQueue(Process* task)
{
    auto& probe = task->schedRunProbe;
    if (probe.enabled && !probe.readyAt)
        probe.Queue(SchedRunNow());
}

static void PolicyEnqueueLocked(Process* task)
{
    SchedRunQueue(task);
    UserReadyMark(task);
    g_schedOps->Enqueue(g_schedState, task->pid);
}

static void PolicyDequeueLocked(uint16_t pid)
{
    UserReadyUnmark(pid);
    g_schedOps->Remove(g_schedState, pid);
}

// Global scheduler lock (interrupt-safe, protects all policy calls).
static SchedLock g_readyLock{0,0,true,true,0,true};

// Lock-free "anything queued?" hint, published by every ready-lock release
// (all queue mutations hold the lock). A reader can see a stale zero; every
// enqueuer kicks an idle CPU after releasing and each tick rechecks.
static uint32_t g_readyHint = 0;
static void PublishReadyHintLocked()
{
    if (g_schedOps)
        __atomic_store_n(&g_readyHint, g_schedOps->ReadyCount(g_schedState), __ATOMIC_RELAXED);
}
static inline bool ReadyHintEmpty() { return __atomic_load_n(&g_readyHint, __ATOMIC_RELAXED) == 0; }
// Idle ticks with an empty ready hint skip the ready lock (`sched idle-skip`).
static bool g_idleTickSkip = true;

// ---------------------------------------------------------------------------
// int30p: idle-CPU tracking, wake placement and the sched_yield fast path.
//
// BG3's job system spin-waits with sched_yield (~15k/s on the RTX, int30o O3).
// Each yield took the global ready lock twice and switched to another spinner
// whenever anything was queued, so the spinners circulated through the global
// queue (ServerWorker migrated ~13k times in 30 s) and the ready-lock path was
// 30% of BG3's CPU. Linux returns at once when the local runqueue has nothing
// else, and idle CPUs pull waiting tasks. With one global queue the equivalent
// is: return when nothing is queued (lock-free); when something is queued but
// idle CPUs can take all of it, kick one and keep running; rotate only when
// the peer would otherwise wait for this CPU.
// ---------------------------------------------------------------------------
static uint64_t g_idleCpuMask = 0;      // CPUs whose current task is their idle task
static uint64_t g_kickPendingMask = 0;  // reschedule IPIs sent and not yet taken
static SchedCpuTopology g_cpuTopology;  // built once by the BSP in SchedulerStart
static bool g_yieldFast = true;         // boot feature sched-yield-fast
static bool g_wakeIdle = true;          // boot feature sched-wake-idle
static SchedYieldCounters g_yieldCounters;
static SchedWakeCounters g_wakeCounters;
static inline void SchedCount(uint64_t& counter) { __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED); }

static inline void PublishCpuOwner(uint32_t cpu, const Process* owner)
{
    if (cpu >= 64) return;
    const uint64_t bit = uint64_t{1} << cpu;
    const bool idle = owner && owner == g_perCpu[cpu].idleProcess;
    const bool was = __atomic_load_n(&g_idleCpuMask, __ATOMIC_RELAXED) & bit;
    if (idle == was) return;
    if (idle) __atomic_or_fetch(&g_idleCpuMask, bit, __ATOMIC_RELEASE);
    else __atomic_and_fetch(&g_idleCpuMask, ~bit, __ATOMIC_RELEASE);
}

static uint64_t OnlineCpuMask()
{
    return SchedulerCpuMaskForCount(SmpGetCpuCount());
}

static void SendKick(uint32_t cpu)
{
    const CpuInfo* info = SmpGetCpu(cpu);
    if (!info || !info->online) return;
    __atomic_or_fetch(&g_kickPendingMask, uint64_t{1} << cpu, __ATOMIC_RELEASE);
    ApicSendRescheduleIpi(info->apicId);
}

// Legacy placement (sched-wake-idle off): the first idle CPU by index.
static void KickFirstIdleCpu(uint64_t allowed)
{
    const uint32_t cpuCount = SmpGetCpuCount();
    const uint32_t self = SmpCurrentCpuIndex();
    for (uint32_t i = 0; i < cpuCount; ++i) {
        if (i == self || !(allowed & SchedulerCpuBit(i))) continue;
        Process* cur = g_perCpu[i].currentProcess;
        if (cur && cur == g_perCpu[i].idleProcess) {
            const CpuInfo* ci = SmpGetCpu(i);
            if (ci && ci->online) {
                SendKick(i); // records the kick for the yield path's in-flight check
                return;
            }
        }
    }
}

// Wake an idle CPU for a task just made runnable (affinity/prev are copied
// by the caller under its reference). A kick already in flight to an idle
// CPU the task may use takes the queue head, so no further IPI is sent then.
static void KickIdleFor(uint64_t allowed, int prev)
{
    const uint32_t cpuCount = SmpGetCpuCount();
    if (cpuCount <= 1) return;
    if (!__atomic_load_n(&g_wakeIdle, __ATOMIC_RELAXED) || !g_cpuTopology.count) {
        KickFirstIdleCpu(allowed);
        return;
    }
    const uint32_t self = SmpCurrentCpuIndex();
    const uint64_t idle = __atomic_load_n(&g_idleCpuMask, __ATOMIC_ACQUIRE) & OnlineCpuMask() &
                          ~(uint64_t{1} << self);
    if (!idle) return;
    const uint64_t pending = __atomic_load_n(&g_kickPendingMask, __ATOMIC_ACQUIRE);
    uint32_t queued = __atomic_load_n(&g_readyHint, __ATOMIC_RELAXED);
    if (!queued) queued = 1;
    if (!SchedKicksNeeded(queued, SchedPopCount(idle & pending & allowed),
                          SchedPopCount(idle & ~pending & allowed))) {
        SchedCount(g_wakeCounters.inFlight);
        return;
    }
    SchedIdlePick why{};
    bool avoided = false;
    const int cpu = SchedSelectIdleCpu(g_cpuTopology, idle, allowed & ~pending, prev, int(self),
                                       uint64_t{1} /* BSP: timer housekeeping */, &why, &avoided);
    switch (why) {
    case SchedIdlePick::PrevCore: SchedCount(g_wakeCounters.prevCore); break;
    case SchedIdlePick::IdleCore: SchedCount(g_wakeCounters.idleCore); break;
    case SchedIdlePick::PrevThread: SchedCount(g_wakeCounters.prevThread); break;
    case SchedIdlePick::AnyIdle: SchedCount(g_wakeCounters.anyIdle); break;
    default: SchedCount(g_wakeCounters.none); break;
    }
    if (avoided) SchedCount(g_wakeCounters.avoided);
    if (cpu >= 0) SendKick(uint32_t(cpu));
}

static void KickIdleCpu(WakeHint hint) { KickIdleFor(hint.allowed, hint.prev); }

bool SchedulerYieldFastMode(int mode)
{
    if (mode >= 0) __atomic_store_n(&g_yieldFast, mode != 0, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_yieldFast, __ATOMIC_RELAXED);
}

bool SchedulerWakeIdleMode(int mode)
{
    if (mode >= 0) __atomic_store_n(&g_wakeIdle, mode != 0, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_wakeIdle, __ATOMIC_RELAXED);
}

void SchedulerApplyBootFeatures()
{
    struct { const char* name; bool* target; } flags[] = {
        {"sched-yield-fast", &g_yieldFast}, {"sched-wake-idle", &g_wakeIdle}};
    for (auto& flag : flags) {
        const auto value = BootFeatureOverride(flag.name);
        // Empty = registry default (on). The trial is kept only once applied.
        const bool on = value.data ? features::Matches(value, "on") : true;
        __atomic_store_n(flag.target, on, __ATOMIC_RELAXED);
        if (value.data) BootFeatureApplied(flag.name);
        SerialPrintf("SCHED: %s=%s%s\n", flag.name, on ? "on" : "off", value.data ? " (boot override)" : "");
    }
}

static void SchedulerInitTopology()
{
    uint32_t maxLeaf = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "=a"(maxLeaf), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    uint32_t smtShift = 0;
    if (maxLeaf >= 0xB) {
        uint32_t a = 0xB, bb = 0, cc = 0, dd = 0;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(bb), "+c"(cc), "=d"(dd) : "c"(0));
        // Level 0 must be the SMT level with a non-zero processor count.
        if ((bb & 0xFFFF) && ((cc >> 8) & 0xFF) == 1) smtShift = a & 0x1F;
    }
    uint32_t ids[SchedCpuSelectMax]{};
    uint32_t count = SmpGetCpuCount();
    if (count > SchedCpuSelectMax) count = SchedCpuSelectMax;
    for (uint32_t i = 0; i < count; ++i) {
        const CpuInfo* info = SmpGetCpu(i);
        ids[i] = info ? info->apicId : i << smtShift;
    }
    SchedTopologyFromApicIds(g_cpuTopology, ids, count, smtShift);
    uint32_t cores = 0;
    for (uint32_t i = 0; i < count; ++i) {
        bool first = true;
        for (uint32_t j = 0; j < i; ++j) first &= g_cpuTopology.core[j] != g_cpuTopology.core[i];
        cores += first;
    }
    SerialPrintf("SCHED: topology %u CPUs, %u cores (SMT shift %u)\n", count, cores, smtShift);
}

void SchedulerYieldStatsRead(SchedulerYieldStats* out, bool reset)
{
    if (!out) return;
    auto copy = [reset](uint64_t& from, uint64_t& to) {
        to = reset ? __atomic_exchange_n(&from, 0, __ATOMIC_RELAXED) : __atomic_load_n(&from, __ATOMIC_RELAXED);
    };
    auto& y = g_yieldCounters; auto& w = g_wakeCounters;
    copy(y.fastEmpty, out->yield.fastEmpty); copy(y.noPeer, out->yield.noPeer);
    copy(y.kicked, out->yield.kicked); copy(y.switched, out->yield.switched); copy(y.legacy, out->yield.legacy);
    copy(w.prevCore, out->wake.prevCore); copy(w.idleCore, out->wake.idleCore);
    copy(w.prevThread, out->wake.prevThread); copy(w.anyIdle, out->wake.anyIdle);
    copy(w.none, out->wake.none); copy(w.avoided, out->wake.avoided);
    copy(w.inFlight, out->wake.inFlight); copy(w.requeueKicks, out->wake.requeueKicks);
    out->idleMask = __atomic_load_n(&g_idleCpuMask, __ATOMIC_RELAXED);
    out->kickPendingMask = __atomic_load_n(&g_kickPendingMask, __ATOMIC_RELAXED);
    out->cpus = g_cpuTopology.count;
    out->readyHint = __atomic_load_n(&g_readyHint, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < g_cpuTopology.count && i < SchedCpuSelectMax; ++i) out->core[i] = g_cpuTopology.core[i];
}

void SchedulerLockStatsControl(int mode,bool reset){g_lockStats.Control(mode,reset);}
bool SchedulerLockStatsEnabled(){return g_lockStats.Enabled();}
void SchedulerLockStatsRead(SchedLockStats::Merged* output,unsigned* cpus)
{
    unsigned n=SmpGetCpuCount();if(n>LockStatCpus)n=LockStatCpus;
    if(cpus)*cpus=n;
    if(output)g_lockStats.Read(n,output);
}
bool SchedulerLockUnfairMode(int mode)
{
    if(mode>=0)__atomic_store_n(&g_schedLockUnfair,uint32_t(mode!=0),__ATOMIC_RELAXED);
    return __atomic_load_n(&g_schedLockUnfair,__ATOMIC_RELAXED)!=0;
}
bool SchedulerIdleTickSkipMode(int mode)
{
    if(mode>=0)__atomic_store_n(&g_idleTickSkip,mode!=0,__ATOMIC_RELAXED);
    return __atomic_load_n(&g_idleTickSkip,__ATOMIC_RELAXED);
}

bool SchedulerLockTraceControl(int mode,bool reset){return g_lockTrace.Control(mode,reset);}
void SchedulerLockTraceRead(SchedulerLockTraceSnapshot* output)
{
    if(!output)return;
    *output={};output->state=g_lockTrace.State();
    output->servingBefore=__atomic_load_n(&g_readyLock.serving,__ATOMIC_ACQUIRE);
    output->nextTicket=__atomic_load_n(&g_readyLock.next,__ATOMIC_ACQUIRE);
    output->cpus=SmpGetCpuCount();if(output->cpus>64)output->cpus=64;
    for(unsigned cpu=0;cpu<output->cpus;++cpu)output->cpu[cpu]=g_lockTrace.Read(cpu);
    output->servingAfter=__atomic_load_n(&g_readyLock.serving,__ATOMIC_ACQUIRE);
    output->activeMask=g_lockTrace.ActiveMask();
    output->endState=g_lockTrace.State();
}
static ReadyLatencyTracker<SCHED_MAX_PIDS> g_readyLatency;
static bool g_irqAccountingTry=false;
struct alignas(64) IrqAccountingCounters {uint64_t attempts=0,successes=0,deferred=0,ifErrors=0,staleTicketWaits=0;};
static IrqAccountingCounters g_irqAccountingCounters[SCHED_MAX_CPUS]{};
static void IrqAccountingIncrement(uint64_t& value){
    const auto old=__atomic_load_n(&value,__ATOMIC_RELAXED);
    if(old!=~uint64_t(0))__atomic_store_n(&value,old+1,__ATOMIC_RELAXED);
}
void SchedulerIrqAccountingMode(bool enabled){__atomic_store_n(&g_irqAccountingTry,enabled,__ATOMIC_RELEASE);}
void SchedulerIrqAccountingRead(IrqAccountingSnapshot* output){
    if(!output)return;
    *output={};output->enabled=__atomic_load_n(&g_irqAccountingTry,__ATOMIC_ACQUIRE);
    output->cpus=SmpGetCpuCount();if(output->cpus>SCHED_MAX_CPUS)output->cpus=SCHED_MAX_CPUS;
    for(unsigned cpu=0;cpu<output->cpus;++cpu){
        const auto& c=g_irqAccountingCounters[cpu];auto& o=output->cpu[cpu];
        o.attempts=__atomic_load_n(&c.attempts,__ATOMIC_RELAXED);o.successes=__atomic_load_n(&c.successes,__ATOMIC_RELAXED);
        o.deferred=__atomic_load_n(&c.deferred,__ATOMIC_RELAXED);o.ifErrors=__atomic_load_n(&c.ifErrors,__ATOMIC_RELAXED);
        o.staleTicketWaits=__atomic_load_n(&c.staleTicketWaits,__ATOMIC_RELAXED);
    }
}

static bool g_idleIrqAccountingCoalesce=false;
struct alignas(64) IdleIrqAccountingCounters {
    uint64_t coalesced=0,lateSamples=0,fallbacks=0,identityErrors=0,ifErrors=0,lateWatchTicks=0;
    uint64_t lateNoNext=0,lateDispatch=0;
};
static IdleIrqAccountingCounters g_idleIrqAccountingCounters[SCHED_MAX_CPUS]{};
void SchedulerIdleIrqAccountingMode(bool enabled){
    __atomic_store_n(&g_idleIrqAccountingCoalesce,enabled,__ATOMIC_RELEASE);
}
void SchedulerIdleIrqAccountingRead(IdleIrqAccountingSnapshot* output){
    if(!output)return;
    *output={};output->enabled=__atomic_load_n(&g_idleIrqAccountingCoalesce,__ATOMIC_ACQUIRE);
    output->cpus=SmpGetCpuCount();if(output->cpus>SCHED_MAX_CPUS)output->cpus=SCHED_MAX_CPUS;
    for(unsigned cpu=0;cpu<output->cpus;++cpu){
        const auto& c=g_idleIrqAccountingCounters[cpu];auto& o=output->cpu[cpu];
#define IDLE_IRQ_COPY(field) o.field=__atomic_load_n(&c.field,__ATOMIC_RELAXED)
        IDLE_IRQ_COPY(coalesced);IDLE_IRQ_COPY(lateSamples);IDLE_IRQ_COPY(fallbacks);
        IDLE_IRQ_COPY(identityErrors);IDLE_IRQ_COPY(ifErrors);IDLE_IRQ_COPY(lateWatchTicks);
        IDLE_IRQ_COPY(lateNoNext);IDLE_IRQ_COPY(lateDispatch);
#undef IDLE_IRQ_COPY
    }
}

// Separate bounded accounting storage; it is not policy-owned and survives
// policy switches. All ledger mutation/read is under g_readyLock.
static RuntimeAccounting<SCHED_MAX_PIDS, SCHED_MAX_CPUS> g_runtime;
static RuntimeHistory<SCHED_MAX_CPUS> g_runtimeHistory;
static bool g_runtimeStableClock = false;
static uint64_t g_policyLedgerBaseNs = 0;

static RuntimeSample RuntimeNow(uint32_t cpu)
{
    return RuntimeReadSample(KvmStealAvailable(cpu), [](uint64_t* wall) {
        if (g_runtimeStableClock) return KvmClockReadStableNs(wall);
        *wall = ApicTickCount() * 1000000ULL;
        return true;
    }, [cpu](uint64_t* steal) { return KvmStealReadNs(cpu, steal); });
}
static void RuntimeChargeLocked(uint32_t cpu, RuntimeSample sample)
{
    const uint64_t service = g_runtime.Sample(cpu, sample);
    Process* current = g_perCpu[cpu].currentProcess;
    if (!service || !current || current == g_perCpu[cpu].idleProcess || !g_schedOps)
        return;
    g_schedOps->AccountService(g_schedState, current->pid, service);
    if (!g_userShapedCount) return;
    const auto config = SchedulerGetUserPolicy(current);
    current->userSchedService += service;
    if (!current->isKernelThread &&
        (UserSchedRealtime(config.policy) || PiEffectiveRankLocked(current) < 100))
        g_userRtBudgets[cpu].Charge(sample.wallNs, service, UserActualDonationLocked(current));
    if (!UserSchedRealtime(config.policy)) {
        auto fair = config;
        if (current->isKernelThread && current->schedPriority != 0)
            fair.nice = static_cast<int8_t>((int(current->schedPriority) - 2) * 5);
        current->userSchedVruntime += UserSchedFairCharge(service, fair);
    }
}
static void RuntimeDispatchLocked(uint32_t cpu, Process* next)
{
    const RuntimeSample sample = RuntimeNow(cpu);
    RuntimeChargeLocked(cpu, sample);
    g_runtime.SetOwner(cpu, next == g_perCpu[cpu].idleProcess ? 0 : next->pid,
                       next->incarnation);
    if (next != g_perCpu[cpu].idleProcess)
        g_schedOps->SetRunnable(g_schedState, next->pid, true);
    if (next->schedRunProbe.enabled)
        next->schedRunProbe.Dispatch(SchedRunNow());
    auto& timing=g_perCpu[cpu].decisionDispatch;timing={};
    const auto token=SchedDecisionToken(next->pid,next->incarnation);
    if(token){
        timing.epoch=token;timing.pid=next->pid;timing.incarnation=next->incarnation;
        const auto generation=SchedulerContextSwitchGeneration(cpu);
        if(generation==~uint64_t(0))timing.epoch=0;
        else timing.generation=generation+1;
        timing.begin=sample;
    }
}

extern "C" void SchedulerObserveMlfqDecision(uint16_t pid,uint8_t priority,uint64_t usedNs,
    uint64_t quantumNs,uint8_t reason,bool serviceSeen,uint8_t higherPriority)
{
    const auto cpu=ThisCpu();const auto* proc=g_perCpu[cpu].currentProcess;
    if(!proc || proc->pid!=pid || !g_perCpu[cpu].decisionActive)return;
    const auto epoch=SchedDecisionToken(proc->pid,proc->incarnation);if(!epoch)return;
    SchedDecisionEvent event{};event.epoch=epoch;event.pid=pid;event.incarnation=proc->incarnation;
    event.cpu=cpu;event.rip=g_perCpu[cpu].decisionRip;event.periodic=g_perCpu[cpu].decisionPeriodic;
    event.generation=SchedulerContextSwitchGeneration(cpu);event.usedNs=usedNs;event.quantumNs=quantumNs;
    event.priority=priority;event.reason=MlfqDecisionReason(reason);event.serviceSeen=serviceSeen;event.higherPriority=higherPriority;
    const auto now=RuntimeNow(cpu);event.nowNs=now.valid && g_runtimeStableClock?now.wallNs:0;
    event.hasSteal=KvmStealAvailable(cpu);
    const auto& timing=g_perCpu[cpu].decisionDispatch;
    event.hasDispatch=timing.epoch==epoch && timing.pid==pid && timing.incarnation==proc->incarnation && timing.generation==event.generation;
    if(event.hasDispatch){event.dispatch=timing.begin;event.hasDrain=timing.drained;if(event.hasDrain)event.drained=timing.drain;}
    SchedDecisionRecord(event);
}

bool SchedulerCpuTime(Process* proc, bool group, uint64_t* result)
{
    if (!proc || !result) return false;
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    RuntimeChargeLocked(ThisCpu(), RuntimeNow(ThisCpu()));
    const uint16_t pid = group ? (proc->tgid ? proc->tgid : proc->pid) : proc->pid;
    const uint64_t incarnation = group && proc->isThread ? proc->leaderIncarnation : proc->incarnation;
    const bool found = g_runtime.Read(pid, incarnation, group, result);
    SchedLockRelease(g_readyLock, flags);
    return found;
}


void SchedulerRuntimeStatus(RuntimeStatus* output)
{
    if (!output) return;
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    RuntimeChargeLocked(ThisCpu(), RuntimeNow(ThisCpu()));
    output->diagnostics = g_runtime.Diagnostics();
    output->debt = g_runtime.DebtStatus();
    output->stableClock = g_runtimeStableClock;
    output->storageBytes = sizeof(g_runtime);
    output->stealCpuMask = 0;
    for (uint32_t cpu = 0; cpu < SmpGetCpuCount() && cpu < 64; ++cpu)
        if (KvmStealAvailable(cpu)) output->stealCpuMask |= uint64_t(1) << cpu;
    SchedLockRelease(g_readyLock, flags);
}

bool SchedulerRuntimeHistoryControl(int mode, bool reset)
{
    if(mode < -1 || mode > 1)return false;
    const uint64_t flags=SchedLockAcquire(g_readyLock);
    unsigned cpus=SmpGetCpuCount();if(cpus>SCHED_MAX_CPUS)cpus=SCHED_MAX_CPUS;
    bool applied=true;
    if(reset)applied=g_runtimeHistory.Reset(cpus);
    if(applied && mode==1)applied=g_runtimeHistory.Start(cpus);
    if(applied && mode==0)g_runtimeHistory.Stop();
    g_runtime.SetHistory(g_runtimeHistory.Enabled()?&g_runtimeHistory:nullptr);
    SchedLockRelease(g_readyLock,flags);return applied;
}
bool SchedulerRuntimeHistoryRead(unsigned cpu,RuntimeHistorySnapshot* output,bool entries)
{
    if(cpu>=SmpGetCpuCount())return false;
    const uint64_t flags=SchedLockAcquire(g_readyLock);
    const bool found=g_runtimeHistory.Read(cpu,output,entries);
    SchedLockRelease(g_readyLock,flags);return found;
}

void SchedulerPolicyServiceStatus(PolicyServiceStatus* output)
{
    if (!output) return;
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    RuntimeChargeLocked(ThisCpu(), RuntimeNow(ThisCpu()));
    *output = {};
    if (g_schedOps) {
        output->name = g_schedOps->name;output->stateBytes = g_schedOps->stateSize;
        output->ledgerSinceSelectionNs = g_runtime.Diagnostics().chargedNs - g_policyLedgerBaseNs;
        output->debug.readyCount = g_schedOps->ReadyCount(g_schedState);
        output->hasQueueDebug = g_schedOps->DebugDump != nullptr;
        if (g_schedOps->DebugDump) g_schedOps->DebugDump(g_schedState, 0, &output->debug);
    }
    SchedLockRelease(g_readyLock, flags);
}

// All non-idle enqueue/dispatch calls below already hold g_readyLock. A missing
// stable clock is reported, never replaced with delivered timer-tick time.
static uint64_t ReadyLatencyNow() {
    uint64_t now = 0;
    return ReadStableElapsedClockNs(&now) ? now : 0;
}
static void RecordReadyEnqueue(Process* process) {
    if (process->pid && g_readyLatency.Enabled())
        g_readyLatency.Enqueue(process->pid, process->incarnation,
                              process->isKernelThread, ReadyLatencyNow());
}
static void RecordReadyDispatch(Process* process) {
    if (process->pid && g_readyLatency.Enabled()) {
        g_readyLatency.WatchOtherDispatch(ThisCpu(),process->pid,process->incarnation,process->isKernelThread);
        g_readyLatency.Dispatch(process->pid, process->incarnation, ReadyLatencyNow());
    }
}
void SchedulerReadyLatency(ReadyLatencyAction action, ReadyLatencySnapshot* output) {
    uint64_t flags = SchedLockAcquire(g_readyLock);
    const bool fresh = action == ReadyLatencyAction::Reset ||
                       (action == ReadyLatencyAction::On && !g_readyLatency.Enabled());
    if (action == ReadyLatencyAction::On) g_readyLatency.Enable(true);
    if (action == ReadyLatencyAction::Off) g_readyLatency.Enable(false);
    if (action == ReadyLatencyAction::Reset) g_readyLatency.Reset();
    if (fresh && g_readyLatency.Enabled()) {
        for (unsigned pid = 1; pid < SCHED_MAX_PIDS; ++pid) {
            auto* process = g_pidToProcess[pid];
            if (process && process->state == ProcessState::Ready &&
                __atomic_load_n(&process->runningOnCpu, __ATOMIC_ACQUIRE) == -1)
                g_readyLatency.SeedPending(pid, process->incarnation, process->isKernelThread);
        }
    }
    if (output) {
        g_readyLatency.CopySnapshot(*output);
        const char* name = g_schedOps ? g_schedOps->name : "none";
        for (unsigned i = 0; i + 1 < sizeof(output->policy) && name[i]; ++i)
            output->policy[i] = name[i];
    }
    SchedLockRelease(g_readyLock, flags);
}

bool SchedulerReadyLatencyWatch(uint32_t pid) {
    const uint64_t flags=SchedLockAcquire(g_readyLock);
    auto* p=pid<SCHED_MAX_PIDS?g_pidToProcess[pid]:nullptr;
    const bool valid=!pid || (p && p->state!=ProcessState::Terminated);
    if(valid)g_readyLatency.Watch(pid,pid?p->incarnation:0);
    SchedLockRelease(g_readyLock,flags);return valid;
}

int SchedulerRunProbeControl(Process* caller, unsigned operation, brook_sched_run_sample* output)
{
    if (!caller || caller->isKernelThread) return -3; // ESRCH
    const auto flags = SchedLockAcquire(g_readyLock);
    auto& probe = caller->schedRunProbe;
    int result = 0;
    if (operation == BROOK_SCHED_RUN_START) {
        probe = {};
        probe.enabled = SchedRunNow() != 0;
        if (!probe.enabled) result = -95; // ENOTSUP
    } else if (operation == BROOK_SCHED_RUN_STOP) {
        probe = {};
    } else if (!probe.enabled) {
        result = -61; // ENODATA
    } else if (probe.clockFailed) {
        result = -95; // ENOTSUP
    } else {
        *output = probe.sample;
    }
    SchedLockRelease(g_readyLock, flags);
    return result;
}

// All processes (for blocked-process scanning).
static Process* g_allProcesses[MAX_PROCESSES] = {};
static uint32_t g_processCount = 0;
static SchedLock g_allProcLock{0,0,false,false,1};

// BRO-179: reverse-map diagnostic. Given a physical frame, scan EVERY live
// process's user page table (PML4[0..255]) for a present leaf PTE that still
// maps it, and print pid + VA + flags. Authoritative (unlike PMM mapCount,
// which is decoupled from actual PTE teardown). Intended to be called ONLY from
// the RSVD-#PF panic path, where all APs are already halted — so it does NOT
// take g_allProcLock (the owner CPU may hold it) and reads page tables straight
// through the direct map. Every table pointer is range-checked so a corrupt
// entry cannot fault the walker itself. Reports the leaking mapper behind the
// freed-while-mapped frame recycling (SIG1 root).
extern "C" void ProcessDumpFrameMappers(uint64_t targetPhys)
{
    constexpr uint64_t PHYS_MASK = 0x000FFFFFFFFFF000ULL; // PTE physical-address bits
    targetPhys &= ~0xFFFULL;
    // Bound: physical frames live below the top of installed RAM. Use the
    // direct-map window as a sanity ceiling (anything mapped is < 0x4000_0000_0000).
    auto physOk = [](uint64_t p) -> bool {
        return p != 0 && p < 0x0000400000000000ULL; // 64 TiB ceiling, generous
    };
    auto tbl = [](uint64_t physTable) -> const uint64_t* {
        return reinterpret_cast<const uint64_t*>(DIRECT_MAP_BASE + physTable);
    };

    SerialPrintf("  --- BRO179 reverse-map: who maps phys 0x%lx? ---\n", targetPhys);
    uint32_t hits = 0;
    uint32_t n = g_processCount;
    if (n > MAX_PROCESSES) n = MAX_PROCESSES;
    for (uint32_t pi = 0; pi < n && hits < 32; ++pi)
    {
        Process* p = g_allProcesses[pi];
        if (!p || p->magic != PROCESS_MAGIC) continue;
        uint64_t pml4Phys = p->addressSpace->pageTable.pml4.raw();
        if (!physOk(pml4Phys)) continue;
        const uint64_t* pml4 = tbl(pml4Phys);

        for (uint64_t i4 = 0; i4 < 256 && hits < 32; ++i4) // user half only
        {
            uint64_t e4 = pml4[i4];
            if (!(e4 & VMM_PRESENT)) continue;
            uint64_t pdptPhys = e4 & PHYS_MASK;
            if (!physOk(pdptPhys)) continue;
            const uint64_t* pdpt = tbl(pdptPhys);
            for (uint64_t i3 = 0; i3 < 512 && hits < 32; ++i3)
            {
                uint64_t e3 = pdpt[i3];
                if (!(e3 & VMM_PRESENT) || (e3 & (1ULL << 7))) continue; // skip 1G
                uint64_t pdPhys = e3 & PHYS_MASK;
                if (!physOk(pdPhys)) continue;
                const uint64_t* pd = tbl(pdPhys);
                for (uint64_t i2 = 0; i2 < 512 && hits < 32; ++i2)
                {
                    uint64_t e2 = pd[i2];
                    if (!(e2 & VMM_PRESENT) || (e2 & (1ULL << 7))) continue; // skip 2M
                    uint64_t ptPhys = e2 & PHYS_MASK;
                    if (!physOk(ptPhys)) continue;
                    const uint64_t* pt = tbl(ptPhys);
                    for (uint64_t i1 = 0; i1 < 512 && hits < 32; ++i1)
                    {
                        uint64_t e1 = pt[i1];
                        if (!(e1 & VMM_PRESENT)) continue;
                        if ((e1 & PHYS_MASK) != targetPhys) continue;
                        uint64_t va = (i4 << 39) | (i3 << 30) | (i2 << 21) | (i1 << 12);
                        const uint64_t ownerTag = (e1 & PTE_PID_MASK) >> PTE_PID_SHIFT;
                        // Panic code cannot take the owner-directory lock.
                        SerialPrintf("    MAPPER pid=%u va=0x%lx pte=0x%lx (W=%d U=%d owner-tag=%lu%s)\n",
                                     (unsigned)p->pid, va, e1,
                                     (int)((e1 >> 1) & 1), (int)((e1 >> 2) & 1), ownerTag,
                                     ownerTag == PTE_OWNER_ESCAPE ? " extended" : "");
                        ++hits;
                    }
                }
            }
        }
    }
    if (hits == 0)
        SerialPrintf("    (no live user PTE maps this frame — stale-TLB-only write,"
                     " or mapper already torn down)\n");
    SerialPrintf("  --- end reverse-map (%u mapper PTE(s)) ---\n", hits);
}

// PID allocation, recycling and unpublished user-birth leases share one lock.
// No PID escapes a shutdown admission check before acquiring its reservation.
static ProcessIdPool<MAX_PROCESSES> g_processIds;
static SchedLock g_pidLock{0,0,false,false,2};

// Guard: timer ticks are ignored until SchedulerStart sets this.
static volatile bool g_schedulerRunning = false;

#ifdef BROOK_SCHED_START_TEST_HOOKS
// Test builds only: hold AP1/AP2 until a suspended user/kernel task is ready,
// reserve a never-started kernel task for AP3, and force AP4's idle entry.
static Process* g_startTestFresh;
static Process* g_startTestExpected[SCHED_MAX_CPUS];
static uint32_t g_startTestArrivals[SCHED_MAX_CPUS];
struct StartTestCookie { const volatile uint64_t* address; uint64_t value; };
static StartTestCookie g_startTestCookies[SCHED_MAX_PIDS];
static StartTestCookie g_startTestExpectedCookie[SCHED_MAX_CPUS];
static uint64_t g_startTestCookieSequence;
static void StartTestArrival(uint32_t cpu, Process* task, const char* kind,
                             const volatile uint64_t* cookie = nullptr)
{
    if (cpu < 1 || cpu > 4 || g_startTestExpected[cpu] != task) return;
    const auto expectedCookie = g_startTestExpectedCookie[cpu];
    if (expectedCookie.address &&
        (cookie != expectedCookie.address || !cookie || *cookie != expectedCookie.value))
        KernelPanic("SCHED_START_TEST: wrong saved continuation on CPU%u", cpu);
    uint64_t rsp;
    __asm__ volatile("mov %%rsp,%0" : "=r"(rsp));
    if (ProcessCurrent() != task || rsp < task->kernelStackBase || rsp >= task->kernelStackTop ||
        __atomic_add_fetch(&g_startTestArrivals[cpu], 1, __ATOMIC_RELAXED) != 1)
        KernelPanic("SCHED_START_TEST: invalid %s arrival on CPU%u", kind, cpu);
    SerialPrintf("SCHED_START_TEST PASS cpu=%u kind=%s pid=%u rsp=0x%lx\n",
                 cpu, kind, task->pid, rsp);
    g_startTestExpected[cpu] = nullptr;
}
static void StartTestFresh(void*)
{
    StartTestArrival(ThisCpu(), ProcessCurrent(), "fresh-kernel");
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    g_startTestFresh = nullptr; // do not reserve a subsequently reused heap slot
    SchedLockRelease(g_readyLock, flags);
}
static bool StartTestEligible(Process* task, uint32_t cpu)
{
    // The fresh kernel thread's CPU pin is checked by the production picker.
    if (g_perCpu[cpu].currentProcess) return true;
    if (cpu == 1 || cpu == 2) {
        const bool suspended = task->savedCtx.rsp < task->kernelStackTop - 24;
        return suspended && g_startTestCookies[task->pid].address &&
               task->isKernelThread == (cpu == 2);
    }
    if (cpu == 3) return task == g_startTestFresh;
    if (cpu == 4) return false;
    return true;
}
#endif

// ---------------------------------------------------------------------------
// BRO-176 DIAGNOSTIC: asLiveThreads inc/dec ring.
// Records every asLiveThreads increment (SchedulerAddProcess) and decrement
// attempt (ProcessDestroy), including decrements SKIPPED by the incarnation
// guard — the prime suspect for a leaked count that wedges a Terminated leader
// permanently unreaped (the reap-stall hang). Dumped by SchedulerDumpHang
// (Ctrl+F12) and on demand. Lock-free (atomic seq), like the PMM free-log.
// TEMPORARY — strip with the rest of the BRO-176 instrumentation.
// ---------------------------------------------------------------------------
struct AsLiveEvent {
    uint64_t seq;
    void*    leader;        // leader Process* the op targeted
    uint16_t actingPid;     // the thread/proc whose lifecycle drove the op
    uint16_t leaderPid;
    uint32_t leaderIncarn;  // leader->incarnation at op time
    uint32_t procLeaderIncarn; // proc->leaderIncarnation (decrement guard key)
    int32_t  result;        // resulting asLiveThreads value
    uint8_t  op;            // 0=inc, 1=dec-applied, 2=dec-SKIPPED(mismatch), 3=dec-bad-leader
};
static constexpr uint32_t ASLIVE_RING_SIZE = 4096;
static AsLiveEvent g_asLiveRing[ASLIVE_RING_SIZE];
static volatile uint64_t g_asLiveSeq = 0;

extern "C" void SchedulerRecordAsLive(void* leader, uint16_t actingPid, uint16_t leaderPid,
                                      uint32_t leaderIncarn, uint32_t procLeaderIncarn,
                                      int32_t result, uint8_t op)
{
    uint64_t s = __atomic_fetch_add(&g_asLiveSeq, 1, __ATOMIC_RELAXED);
    AsLiveEvent& e = g_asLiveRing[s & (ASLIVE_RING_SIZE - 1)];
    e.seq = s; e.leader = leader; e.actingPid = actingPid; e.leaderPid = leaderPid;
    e.leaderIncarn = leaderIncarn; e.procLeaderIncarn = procLeaderIncarn;
    e.result = result; e.op = op;
}

// BRO-176 diagnostic: dump the asLiveThreads inc/dec history for one leader
// (by pointer), so a leaked count's unmatched increment is visible. Lock-free
// read (best-effort during a hang). op: 0=inc 1=dec 2=dec-SKIPPED 3=dec-badleader.
static void DumpAsLiveHistory(void* leader)
{
    auto puts = [](const char* str){ if (str) while (*str) SerialPutChar(*str++); };
    auto dec = [](int64_t v){ if(v<0){SerialPutChar('-');v=-v;} char b[20]; int i=0;
        if(!v)b[i++]='0'; while(v){b[i++]=(char)('0'+v%10);v/=10;} while(i)SerialPutChar(b[--i]); };
    const char* opName[4] = { "INC      ", "DEC      ", "DEC-SKIP ", "DEC-BADLDR" };
    uint64_t total = g_asLiveSeq;
    uint64_t start = (total > ASLIVE_RING_SIZE) ? (total - ASLIVE_RING_SIZE) : 0;
    int shown = 0;
    for (uint64_t s = start; s < total; ++s)
    {
        AsLiveEvent& e = g_asLiveRing[s & (ASLIVE_RING_SIZE - 1)];
        if (e.leader != leader) continue;
        puts("      asLive["); dec((int64_t)e.seq); puts("] ");
        puts(e.op < 4 ? opName[e.op] : "?");
        puts(" actingPid="); dec(e.actingPid);
        puts(" ldrPid="); dec(e.leaderPid);
        puts(" ldrIncarn="); dec(e.leaderIncarn);
        puts(" procLdrIncarn="); dec(e.procLeaderIncarn);
        puts(" -> count="); dec(e.result);
        SerialPutChar('\n');
        if (++shown >= 64) { puts("      ...(truncated)\n"); break; }
    }
    if (shown == 0) puts("      (no asLiveThreads events recorded for this leader)\n");
}

// Cumulative stats (for /proc/stat)
static volatile uint64_t g_totalForks = 0;
static volatile uint64_t g_reapedUserTicks = 0;
static volatile uint64_t g_reapedSysTicks = 0;

// EWMA load averages (fixed-point: value * 1000)
// Linux uses e^(-5/60), e^(-5/300), e^(-5/900) ≈ 0.920, 0.983, 0.994
// We approximate with integer math: new = old * decay + sample * (1000-decay)
// All divided by 1000 for scaling.
static volatile uint32_t g_loadAvg1  = 0;  // 1-minute EWMA * 1000
static volatile uint32_t g_loadAvg5  = 0;  // 5-minute EWMA * 1000
static volatile uint32_t g_loadAvg15 = 0;  // 15-minute EWMA * 1000
static constexpr uint32_t LOAD_DECAY_1  = 920;  // e^(-5/60) * 1000
static constexpr uint32_t LOAD_DECAY_5  = 983;  // e^(-5/300) * 1000
static constexpr uint32_t LOAD_DECAY_15 = 994;  // e^(-5/900) * 1000
static constexpr uint64_t LOAD_SAMPLE_INTERVAL = 5000; // 5 seconds in ms ticks

// ---------------------------------------------------------------------------
// Ready queue operations — delegate to the pluggable policy module.
// Caller must hold g_readyLock.
// ---------------------------------------------------------------------------

// BRO-176 lost-enqueue diagnostic: scheduler-event trace sites.
enum SchedTraceSite : uint8_t {
    STR_ENQUEUE = 1,       // ReadyQueueInsertLocked → policy Enqueue
    STR_REMOVE,            // ReadyQueueRemoveLocked → policy Remove
    STR_READY_UNBLOCK,     // SchedulerUnblock set state=Ready + enqueue
    STR_UNBLOCK_DEFER_RR,  // SchedulerUnblock: state already Running/Ready → pendingWakeup
    STR_UNBLOCK_DEFER_CPU, // SchedulerUnblock: Blocked but runningOnCpu!=-1 → pendingWakeup
    STR_BLOCK,             // SchedulerBlock set state=Blocked
    STR_BLOCK_SKIP,        // SchedulerBlock early-return on syncGrantWakeup or pendingWakeup
    STR_READY_PREEMPT,     // SchedulerPreempt set state=Ready (requeueOld)
    STR_READY_YIELD,       // SchedulerYield set state=Ready (requeue)
    STR_REQUEUE_ENQ,       // DrainPostSwitch requeued (state==Ready → enqueue)
    STR_REQUEUE_SKIP,      // DrainPostSwitch saw pendingRequeue but state!=Ready
    STR_RUN,               // DoSwitch set state=Running
    STR_PICK_RETURN,       // 13: PickNextLocked about to RETURN proc to DoSwitch
    STR_PICK_SKIP_RUN,     // 14: PickNextLocked skipped proc (runningOnCpu!=-1) + raw re-enqueue
    STR_DS_BAIL_ENQ,       // 15: DoSwitch double-schedule bail re-enqueued newProc (Ready)
    STR_DS_BAIL_SKIP,      // 16: DoSwitch double-schedule bail, newProc state!=Ready (no enq)
    STR_REMOVE_PROC,       // 17: SchedulerRemoveProcess removed proc (destroy)
};

static inline void SchedTrace(Process* proc, uint8_t site)
{
    if (!proc) return;
    uint64_t e = (ApicTickCount() << 16) | ((uint64_t)site << 8)
               | ((uint64_t)(uint8_t)proc->state);
    uint8_t h = proc->schedTraceHead;
    proc->schedTrace[h % 12] = e;
    proc->schedTraceHead = (uint8_t)(h + 1);
}

static void ReadyQueueInsertLocked(Process* proc)
{
    // Idle processes (pid=0) are never managed by the policy module.
    if (proc->pid == 0) return;

    // Guard: process must not already be running on a CPU.
    int32_t cpu = __atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE);
    if (cpu != -1)
    {
        // BRO-176: print SAFELY. A corrupted/freed-and-reused Process struct is a
        // prime suspect here, so do not blindly dereference proc->name (it #GP'd
        // before). Validate the magic first; dump raw struct words either way so
        // we can see whether this is a live-but-mis-stated proc or freed garbage.
        bool magicOk = (proc->magic == PROCESS_MAGIC);
        SerialPrintf("SCHED BUG: inserting RUNNING proc=%p magic=%s pid=%u runningOnCpu=%d "
                     "state=%d refCount=%d reapable=%d incarnation=%u\n",
                     (void*)proc, magicOk ? "OK" : "CORRUPT",
                     magicOk ? proc->pid : 0xFFFF, cpu, (int)proc->state,
                     (int)proc->refCount, (int)proc->reapable,
                     magicOk ? proc->incarnation : 0);
        if (magicOk)
            SerialPrintf("            name='%s' tgid=%u isThread=%d\n",
                         proc->name, proc->tgid, (int)proc->isThread);
        // Dump the first 8 words of the struct for forensic comparison against
        // PROCESS_MAGIC / freed-poison patterns.
        const uint64_t* raw = reinterpret_cast<const uint64_t*>(proc);
        for (int w = 0; w < 8; ++w)
            SerialPrintf("            [%p+0x%x] = 0x%lx\n",
                         (void*)proc, w * 8, raw[w]);
        // BRO-179 forensic: if any struct word carries the 0xDFDF poison marker,
        // decode the frame's ORIGINAL owner PID + free-seq and dump its alloc/
        // free callstack history — naming whose freed frame was reused as this
        // Process struct (the cross-domain SIG1 culprit). The poison may be the
        // HEAP's (a kfree over this live struct) or the PMM frame poison, so try
        // both decoders.
        for (int w = 0; w < 8; ++w)
        {
            HeapDecodePoison(raw[w]);
            PmmDecodePoison(raw[w]);
        }
        // BRO-176: was this exact Process* recently freed? If so, name the free
        // site — that is the premature-free path (signature 2).
        if (ProcessDumpFreeLog((void*)proc) == 0)
            SerialPrintf("            (proc not in recent free-log — not a freed-struct reuse, "
                         "or evicted from ring)\n");
        for (;;) __asm__ volatile("hlt");
    }
    SchedTrace(proc, STR_ENQUEUE);
    PolicyEnqueueLocked(proc);
    RecordReadyEnqueue(proc);
}

static void ReadyQueueRemoveLocked(Process* proc)
{
    if (proc->pid == 0) return; // idle never in policy queue
    if (proc->schedRunProbe.enabled) proc->schedRunProbe.Cancel();
    SchedTrace(proc, STR_REMOVE);
    const uint32_t cpu = ThisCpu();
    if (g_perCpu[cpu].currentProcess == proc) RuntimeChargeLocked(cpu, RuntimeNow(cpu));
    PolicyDequeueLocked(proc->pid);
    proc->userSchedOrder = proc->userSchedService = 0;
    g_schedOps->SetRunnable(g_schedState, proc->pid, false);
    g_readyLatency.Remove(proc->pid, proc->incarnation);
}

static bool ProcessCanRunOnCpu(const Process* proc, uint32_t cpu)
{
    return !proc || proc->pid == 0 || (ProcessAllowedCpus(proc) & SchedulerCpuBit(cpu));
}

// Retained for future sched_setaffinity — not called during normal scheduling
// now that TLB shootdown handles cross-CPU invalidation.
[[maybe_unused]]
static void PinUserAddressSpaceToCpu(Process* proc, uint32_t cpu)
{
    if (!proc || proc->pid == 0 || proc->isKernelThread)
        return;

    int32_t expected = -1;
    __atomic_compare_exchange_n(&proc->cpuAffinity, &expected,
                                static_cast<int32_t>(cpu),
                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#include "scheduler_pi.inc"
#include "scheduler_user_policy.inc"

static Process* PickNextLocked(uint32_t cpu)
{
    // Every caller holds g_readyLock with interrupts masked; no pick can run
    // concurrently or recurse while this scratch space is in use. Keep the
    // full PID capacity in BSS instead of consuming 8 KiB of the interrupt/
    // scheduler stack (the former AP startup stack was only 16 KiB).
    static Process* skipped[SCHED_MAX_PIDS];
    uint32_t skippedCount = 0;
    uint32_t tries = g_schedOps->ReadyCount(g_schedState);

    for (uint32_t i = 0; i < tries; ++i)
    {
        uint16_t pid = g_userShapedCount ? UserPickLocked(cpu) : PiCandidateLocked(cpu);
        if (pid != SCHED_PID_NONE) {
            g_piDispatchCursor = pid;
            PolicyDequeueLocked(pid);
        } else if (!g_userShapedCount) {
            pid = g_schedOps->PickNext(g_schedState);
            if (pid < SCHED_MAX_PIDS) UserReadyUnmark(pid);
        }
        if (pid == SCHED_PID_NONE)
            break;

        // BRO-176/SIG2: bounds-check the pid BEFORE indexing g_pidToProcess.
        // PickNext is only supposed to return pids < SCHED_MAX_PIDS, but if the
        // policy state is corrupt it can return an out-of-range value; indexing
        // the PID-indexed array with it was an out-of-bounds read that returned a
        // stack/garbage pointer the scheduler then treated as a live Process*
        // (the "inserting RUNNING proc=<stack addr>" crash). Skip + log loudly.
        if (pid >= SCHED_MAX_PIDS)
        {
            static uint64_t s_lastOob = 0;
            uint64_t now = ApicTickCount();
            if (now - s_lastOob >= 100)
            {
                s_lastOob = now;
                SerialPrintf("SCHED: PickNext returned OOB pid=%u (>= %u) — policy state "
                             "corrupt; skipping\n", (unsigned)pid, (unsigned)SCHED_MAX_PIDS);
            }
            continue;
        }

        Process* proc = g_pidToProcess[pid];
        // SIG2: validate the mapped pointer is a plausible HEAP Process* (heap
        // starts at 0xFFFFC080..., stacks/VMALLOC live below it) with good magic
        // BEFORE dereferencing ->state. A corrupt g_pidToProcess slot holding a
        // stack/VMALLOC address would otherwise be read as a fake Ready process.
        if (proc)
        {
            uint64_t pv = reinterpret_cast<uint64_t>(proc);
            bool heapish = pv >= 0xFFFFC08000000000ULL && (pv & 0x7) == 0;
            if (!heapish || proc->magic != PROCESS_MAGIC)
            {
                static uint64_t s_lastBad = 0;
                uint64_t now = ApicTickCount();
                if (now - s_lastBad >= 100)
                {
                    s_lastBad = now;
                    SerialPrintf("SCHED: g_pidToProcess[%u] = %p is not a valid Process* "
                                 "(corrupt mapping); scrubbing\n", (unsigned)pid, (void*)proc);
                }
                g_pidToProcess[pid] = nullptr;  // scrub the poisoned slot
                g_schedOps->SetRunnable(g_schedState, pid, false);
                continue;
            }
        }
        // Drop stale / non-runnable entries entirely (PickNext already
        // dequeued the pid; do NOT re-enqueue it).  A pid can linger in the
        // queue as Terminated (exit_group marks Terminated without dequeuing)
        // or reference a freed/empty slot.  Scheduling such an entry was a
        // path into the use-after-free; skip it so only genuinely Ready
        // processes are ever returned.
        if (!proc || proc->state != ProcessState::Ready) {
            g_schedOps->SetRunnable(g_schedState, pid, false);
            continue;
        }
        // BRO-176 lost-enqueue root fix: never hand DoSwitch a process that is
        // still marked running on another CPU. RrPickNext already removed this
        // pid from the queue, and PickNext only gates on state==Ready — but a
        // process can be Ready while runningOnCpu is briefly still set during the
        // pick->switch window (runningOnCpu is cleared in context_switch.S only
        // after the old context is saved). If we returned it, DoSwitch would hit
        // its double-schedule guard, decline to run it, and (depending on a
        // racy state re-check) could fail to put it back — leaking it Ready but
        // unqueued (the schedstress slow-leak strand). Instead, re-enqueue it
        // here and keep looking. We must use the policy Enqueue directly (not
        // ReadyQueueInsertLocked, which halts on runningOnCpu!=-1); it is
        // idempotent via the queued-flag, and bounded by `tries` so an
        // all-running queue just returns null and the CPU retries next tick.
        if (__atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) != -1)
        {
            SchedTrace(proc, STR_PICK_SKIP_RUN);
            PolicyEnqueueLocked(proc);
            continue;
        }
        if (ProcessCanRunOnCpu(proc, cpu)
#ifdef BROOK_SCHED_START_TEST_HOOKS
            && StartTestEligible(proc, cpu)
#endif
        )
        {
            for (uint32_t j = 0; j < skippedCount; ++j)
                ReadyQueueInsertLocked(skipped[j]);
            SchedTrace(proc, STR_PICK_RETURN);
            return proc;
        }

        if (skippedCount < SCHED_MAX_PIDS)
            skipped[skippedCount++] = proc;
    }

    for (uint32_t j = 0; j < skippedCount; ++j)
        ReadyQueueInsertLocked(skipped[j]);
    return nullptr;
}

// Caller holds g_allProcLock. Parent identity is the thread group, including
// a surviving thread after its leader exited. Wake every possible waiter, but
// enqueue a single process-directed SIGCHLD rather than one per thread.
static void NotifyParentGroupLocked(Process* child)
{
    if (child->isThread || !child->parentPid) return;
    constexpr uint64_t bit = 1ULL << (17 - 1);
    Process* recipient = nullptr;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        Process* parent = g_allProcesses[i];
        if (parent->tgid != child->parentPid || parent->state == ProcessState::Terminated)
            continue;
        __atomic_store_n(&parent->pendingWakeup, 1, __ATOMIC_RELEASE);
        if (!recipient || ((recipient->sigMask & bit) && !(parent->sigMask & bit)))
            recipient = parent;
    }
    if (recipient) ProcessQueueChildSignal(recipient,child);
}

static void BeginPidNamespaceDrainLocked(const Process* last);
static bool PidNamespaceInitAwaitingDrain(const Process* process);

static void NotifyExitedParentLocked(Process* child)
{
    const uint32_t robust=__atomic_load_n(&child->robustExitState,__ATOMIC_ACQUIRE);
    if(robust==1 || robust==2 || __atomic_load_n(&child->robustListHead,__ATOMIC_ACQUIRE))return;
    if (child->state == ProcessState::Terminated && !PidNamespaceInitAwaitingDrain(child)) NotifyParentGroupLocked(child);
}

#include "scheduler_subreaper.inc"

// Requires allProcLock (terminal publication takes readyLock first).
// Reparent only once the final live member
// exits, including a nonleader; an exited leader alone does not orphan children.
static void ReparentDeadGroupLocked(uint16_t tgid)
{
    Process* representative = nullptr;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        Process* task = g_allProcesses[i];
        if (task->tgid != tgid) continue;
        if (task->state != ProcessState::Terminated) return;
        if (!task->isThread) representative = task;
    }
    const auto* view = ProcessPidView(representative);
    if (representative) BeginPidNamespaceDrainLocked(representative);
    const uint16_t adopter = FindChildSubreaperLocked(tgid, view);
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (g_allProcesses[i]->parentPid == tgid) {
            g_allProcesses[i]->parentPid = adopter;
            // Already-exited children become waitable too. Robust cleanup's
            // existing gate will notify later if it is not complete yet.
            NotifyExitedParentLocked(g_allProcesses[i]);
        }
}

// Drain per-CPU bookkeeping that was set before a context_switch.
// Must be called after every context_switch resumption point (DoSwitch,
// ProcessTrampoline, KernelThreadTrampoline).
static void ReleaseSchedulerReference(Process* proc, bool retired)
{
    // Keep temporary ownership off a kernel stack that a fatal timer tick
    // could abandon between cancellation and the final reference drop.
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    // A killed syscall will never return to unlink its futex waiter. The
    // scheduler's hold protects this off-CPU process while cancellation drops
    // any waiter-owned references. Never acquire the futex lock under the
    // process-list lock: normal wakeup must be able to finish independently.
    if (proc->state == ProcessState::Terminated &&
        __atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) == -1)
        FutexCancelProcess(proc);
    // The scheduler's reference protects proc even if a remote kill has already
    // marked it reapable. Release under the process-list lock so notification
    // follows the final reference drop without racing waitpid/reaper teardown.
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    if (retired && proc->state == ProcessState::Terminated)
        __atomic_store_n(&proc->reapable, true, __ATOMIC_RELEASE);
    ProcessUnref(proc);
    if (proc->state == ProcessState::Terminated &&
        __atomic_load_n(&proc->reapable, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&proc->runningOnCpu, __ATOMIC_ACQUIRE) == -1 &&
        __atomic_load_n(&proc->asLiveThreads, __ATOMIC_ACQUIRE) == 0 &&
        __atomic_load_n(&proc->refCount, __ATOMIC_ACQUIRE) == 0)
        NotifyExitedParentLocked(proc);
    SchedLockRelease(g_allProcLock, alf);
    // No proc dereference here: a waiting parent may now destroy it.
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

#include "scheduler_pid_namespace.inc"

void SchedulerReleaseWaitReference(Process* proc)
{
    ReleaseSchedulerReference(proc, false);
}

static bool DrainPostSwitch(uint32_t cpu)
{
    // Defensive: a corrupt-stack panic was observed where this function was
    // entered with cpu = 0x80040f0c — the low 32 bits of context_switch's
    // .Lresume label.  Root cause: after .Lresume executes `ret`, the saved
    // kernel stack of the resuming thread had a return address that pointed
    // five bytes past `call SmpCurrentCpuIndex` in the post-context_switch
    // continuation, skipping the call.  EAX retained the value left by
    // context_switch's `mov 0x38(%rsi), %rax` (= the saved RIP, .Lresume),
    // and `mov %eax, %edi` propagated that into the cpu argument here.
    //
    // The underlying stack corruption is rare and not reliably reproducible.
    // Re-derive cpu from the APIC and log loudly so a recurrence is visible
    // rather than a fatal #PF on g_perCpu[cpu].pendingRetire.
    if (cpu >= SCHED_MAX_CPUS)
    {
        uint32_t recovered = SmpCurrentCpuIndex();
        SerialPrintf("SCHED: DrainPostSwitch entered with bogus cpu=0x%x — "
                     "recovering via APIC -> %u (kernel stack corruption?)\n",
                     cpu, recovered);
        cpu = (recovered < SCHED_MAX_CPUS) ? recovered : 0;
    }

    // Mark any terminated process as safe to reap — by this point the CPU's
    // RSP is on the NEW process's kernel stack, so the old stack is unused.
    Process* retired = g_perCpu[cpu].pendingRetire;
    g_perCpu[cpu].pendingRetire = nullptr;
    bool wokeRetired = false;
    if (retired)
    {
        // BRO-173/175: `reapable` now means only "switched away cleanly, no
        // longer on a kernel stack".  It is DECOUPLED from whether other
        // subsystems still reference the proc — those hold a liveness refCount,
        // and the reaper additionally requires refCount==0 before freeing.  So
        // we can always mark a retired Terminated proc reapable here; the
        // compositor's VFB reference (and any kill-group reference) keeps it
        // alive via refCount until released.  Previously this deferred reapable
        // while compositorRegistered, which livelocked if the compositor never
        // unregistered the proc (BRO-175).
        // Assembly has left the old stack. An unblock that raced that
        // release can now enqueue it without waiting for a timer scan.
        // Take the ready lock even when the latch looks clear. The sender
        // may have seen the old ownership and still be publishing the wake.
        if (retired != g_perCpu[cpu].idleProcess)
            wokeRetired = SchedulerConsumeDeferredWake(retired, 0, true);
        ReleaseSchedulerReference(retired, true);
    }

    // Re-enqueue the process we were switched away from.
    Process* toRequeue = g_perCpu[cpu].pendingRequeue;
    g_perCpu[cpu].pendingRequeue = nullptr;
    if (toRequeue)
    {
        uint64_t rlf = SchedLockAcquire(g_readyLock);
        const bool requeued = toRequeue->state == ProcessState::Ready;
        if (requeued)
            ReadyQueueInsertLocked(toRequeue);
        else
            SchedTrace(toRequeue, STR_REQUEUE_SKIP);
        const auto hint = SchedulerWakeHint(toRequeue);
        SchedLockRelease(g_readyLock, rlf);
        // sched-wake-idle: a preempted or yielding task requeued while CPUs
        // sit idle is pulled by one at once, not at its next periodic tick.
        if (requeued && (__atomic_load_n(&g_wakeIdle, __ATOMIC_RELAXED) ||
                         !(hint.allowed & SchedulerCpuBit(cpu))) &&
            (__atomic_load_n(&g_idleCpuMask, __ATOMIC_RELAXED) & hint.allowed &
             ~SchedulerCpuBit(cpu))) {
            SchedCount(g_wakeCounters.requeueKicks);
            KickIdleCpu(hint);
        }
        ReleaseSchedulerReference(toRequeue, false);
    }
    // First post-switch completion only. No extra ledger charge or ready-lock
    // acquisition: raw paired clock samples describe elapsed/steal brackets.
    auto& timing=g_perCpu[cpu].decisionDispatch;
    const auto* current=g_perCpu[cpu].currentProcess;
    if(current && timing.epoch && !timing.drained &&
       timing.pid==current->pid && timing.incarnation==current->incarnation &&
       timing.generation==SchedulerContextSwitchGeneration(cpu) &&
       timing.epoch==SchedDecisionToken(current->pid,current->incarnation)){
        timing.drain=RuntimeNow(cpu);timing.drained=true;
    }
    return wokeRetired;
}

// ---------------------------------------------------------------------------
// Idle process — halts until next interrupt (one per CPU)
// ---------------------------------------------------------------------------

static uint8_t g_idleStacks[SCHED_MAX_CPUS][65536] __attribute__((aligned(16)));

static void IdleLoop()
{
    for (;;)
    {
        // BRO-173/175: drain per-CPU post-switch bookkeeping here too.  When an
        // exiting/blocking thread switches directly to idle (PickNextLocked
        // returned nothing), idle is the resumed process — and unlike the
        // trampolines and DoSwitch it would otherwise NEVER call
        // DrainPostSwitch, so the exited thread's pendingRetire is never
        // consumed and its `reapable` flag is never set.  That left Terminated
        // threads stuck unreapable (reaper saw runCpu=-1, refCount=0, but
        // reapable=0) and livelocked the parent's wait/fork loop under heavy
        // thread churn.  Draining at the top of every idle iteration closes it.
        if (DrainPostSwitch(ThisCpu()))
            SchedulerYield();
#ifdef BROOK_SCHED_START_TEST_HOOKS
        StartTestArrival(ThisCpu(), ProcessCurrent(), "idle");
#endif
        // HLT (C1) by default; `cpu idle` may select an MWAIT state.
        SchedWatchdogIdle(true);
        CpuIdleEnter(ThisCpu());
        SchedWatchdogIdle(false);
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void SchedulerInit()
{
    g_runtimeStableClock = KvmClockStableAvailable();
    // CPUID.1:ECX[31]: running under a hypervisor. vCPUs can then be
    // descheduled while waiting for a FIFO ticket; claim the scheduler locks
    // unfairly instead (sched_lock_claim.h). Bare metal keeps FIFO tickets.
    {
        uint32_t a = 1, b, c = 0, d;
        __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        g_schedLockUnfair = (c >> 31) & 1;
        SerialPrintf("SCHED: lock mode %s\n", g_schedLockUnfair ? "unfair (hypervisor)" : "ticket");
    }
    // Load the scheduling policy module.
    // The statically-linked default (sched_rr) is always available.
    // Dynamic modules can register additional policies at runtime.
    g_schedOps = GetSchedOps();
    if (!SchedulerRegisterPolicy(g_schedOps))
        KernelPanic("SCHED: built-in policy registration failed");
    if (g_schedOps->stateSize > sizeof(g_schedStateStorage))
    {
        SerialPrintf("SCHED FATAL: policy state %lu > storage %lu\n",
                     g_schedOps->stateSize, sizeof(g_schedStateStorage));
        for (;;) __asm__ volatile("hlt");
    }
    g_schedOps->Init(g_schedState);
    SerialPrintf("SCHED: loaded policy '%s'\n", g_schedOps->name);

    AddressSpaceKernelInit();

    // Create idle process for BSP (CPU 0).
    auto* idle = static_cast<Process*>(kmalloc(sizeof(Process)));
    if (!idle) KernelPanic("SCHED: OOM allocating BSP idle process");
    __builtin_memset(idle, 0, sizeof(Process));
    idle->magic = PROCESS_MAGIC;
    // Safe x87/SSE defaults for xrstor
    idle->fxsave.data[0] = 0x7F; idle->fxsave.data[1] = 0x03;   // FCW = 0x037F
    idle->fxsave.data[24] = 0x80; idle->fxsave.data[25] = 0x1F; // MXCSR = 0x1F80

    idle->pid = 0;
    idle->state = ProcessState::Ready;
    idle->runningOnCpu = -1;
    __builtin_memcpy(idle->name, "idle0", 6);

    idle->kernelStackBase = reinterpret_cast<uint64_t>(g_idleStacks[0]);
    idle->kernelStackTop  = reinterpret_cast<uint64_t>(g_idleStacks[0]) + sizeof(g_idleStacks[0]);
    idle->savedCtx.rsp = idle->kernelStackTop - 8;
    idle->savedCtx.rip = reinterpret_cast<uint64_t>(&IdleLoop);
    idle->savedCtx.rflags = 0x202;
    idle->savedCtx.cr3 = VmmKernelCR3().pml4.raw();
    idle->addressSpace = AddressSpaceKernel();

    g_perCpu[0].idleProcess = idle;
    g_perCpu[0].currentProcess = nullptr;

    SerialPuts("SCHED: scheduler initialised\n");
}

// Trampoline for processes that haven't run yet.
// Because context_switch jumps here instead of returning to DoSwitch,
// we must manually drain per-CPU bookkeeping that DoSwitch set up.
static void ProcessTrampoline()
{
    uint32_t cpu = ThisCpu();
    DrainPostSwitch(cpu);

    Process* proc = g_perCpu[cpu].currentProcess;
    DbgPrintf("SCHED: CPU%u entering user mode for '%s' (pid %u)\n",
                 cpu, proc->name, proc->pid);

    __asm__ volatile("sti");

    SwitchToUserMode(proc->stackTop, proc->initialEntry);
    __builtin_unreachable();
}

// Trampoline for forked child processes.
// Returns to the instruction after the fork() syscall with RAX=0.
// Uses SYSRET to enter user mode (same mechanism the parent's syscall
// return would use), with RCX=user RIP, R11=user RFLAGS.
static void ForkChildTrampoline()
{
    uint32_t cpu = ThisCpu();
    DrainPostSwitch(cpu);

    Process* proc = g_perCpu[cpu].currentProcess;
    DbgPrintf("SCHED: fork child '%s' (pid %u) entering user mode rip=0x%lx rsp=0x%lx\n",
                 proc->name, proc->pid, proc->forkReturnRip, proc->forkReturnRsp);

    uint64_t userRip = proc->forkReturnRip;
    uint64_t userRsp = proc->forkReturnRsp;
    uint64_t userRflags = proc->forkReturnRflags;
    uint64_t userRbx = proc->forkRbx;
    uint64_t userRbp = proc->forkRbp;
    uint64_t userR12 = proc->forkR12;
    uint64_t userR13 = proc->forkR13;
    uint64_t userR14 = proc->forkR14;
    uint64_t userR15 = proc->forkR15;
    uint64_t userRdi = proc->forkRdi;
    uint64_t userRsi = proc->forkRsi;
    uint64_t userRdx = proc->forkRdx;
    uint64_t userR8  = proc->forkR8;
    uint64_t userR9  = proc->forkR9;
    uint64_t userR10 = proc->forkR10;
    proc->isForkChild = false;

    // CLONE_CHILD_SETTID: the child stores its TID in its own address space
    // before user code runs. The copy may fault pages in, so run it with
    // interrupts on, as ProcessTrampoline does before entering user mode.
    if (const uint64_t tidAddress = proc->setChildTid) {
        proc->setChildTid = 0;
        const int32_t tid = static_cast<int32_t>(ProcessVisibleTid(proc, ProcessPidView(proc)));
        __asm__ volatile("sti" ::: "memory");
        (void)CopyToUser(tidAddress, &tid, sizeof(tid));
    }

    // Enter user mode via IRETQ with ALL registers restored.
    // Linux preserves every register across fork except RAX (0 for child).
    // We use IRETQ instead of SYSRET because SYSRET faults are delivered in
    // ring 0 with the user RSP — making crash diagnostics unreliable and
    // potentially corrupting state.  IRETQ faults are delivered properly
    // via the TSS RSP0 stack.
    //
    // We build a struct on the stack and load from it to avoid
    // register pressure issues with 15 operands.
    struct ForkRegs {
        uint64_t rip, rflags, rsp, rbx, rbp, r12, r13, r14, r15;
        uint64_t rdi, rsi, rdx, r8, r9, r10;
    } regs = { userRip, userRflags, userRsp, userRbx, userRbp,
               userR12, userR13, userR14, userR15,
               userRdi, userRsi, userRdx, userR8, userR9, userR10 };

    __asm__ volatile("cli" ::: "memory");
    SchedulerRespectCurrentAffinity(proc);

    __asm__ volatile(
        "mov %[base], %%rax\n\t"
        "mov 24(%%rax), %%rbx\n\t"     // restore RBX
        "mov 32(%%rax), %%rbp\n\t"     // restore RBP
        "mov 40(%%rax), %%r12\n\t"     // restore R12
        "mov 48(%%rax), %%r13\n\t"     // restore R13
        "mov 56(%%rax), %%r14\n\t"     // restore R14
        "mov 64(%%rax), %%r15\n\t"     // restore R15
        "mov 72(%%rax), %%rdi\n\t"     // restore RDI
        "mov 80(%%rax), %%rsi\n\t"     // restore RSI
        "mov 88(%%rax), %%rdx\n\t"     // restore RDX
        "mov 96(%%rax), %%r8\n\t"      // restore R8
        "mov 104(%%rax), %%r9\n\t"     // restore R9
        "mov 112(%%rax), %%r10\n\t"    // restore R10
        "mov 8(%%rax), %%r11\n\t"      // R11 = user RFLAGS (preserved)
        "mov 0(%%rax), %%rcx\n\t"      // RCX = user RIP (preserved)
        // Build IRETQ frame: push SS, RSP, RFLAGS, CS, RIP
        "pushq $" BROOK_SEL_LITERAL(BROOK_SEL_USER_DATA) "\n\t"              // SS = user data segment
        "pushq 16(%%rax)\n\t"          // RSP = user stack
        "pushq 8(%%rax)\n\t"           // RFLAGS
        "pushq $" BROOK_SEL_LITERAL(BROOK_SEL_USER_CODE) "\n\t"              // CS = user code segment
        "pushq 0(%%rax)\n\t"           // RIP = user return address
        "xor %%eax, %%eax\n\t"         // RAX = 0 (fork child return)
        "swapgs\n\t"
        "iretq\n\t"
        :: [base] "r"(&regs)
        : "memory"
    );
    __builtin_unreachable();
}

// Trampoline for kernel threads. Like ProcessTrampoline but stays in ring 0.
// fn and arg are stored at the top of the kernel stack by KernelThreadCreate.
void KernelThreadTrampoline()
{
    uint32_t cpu = ThisCpu();

    DrainPostSwitch(cpu);

    Process* proc = g_perCpu[cpu].currentProcess;
    DbgPrintf("SCHED: CPU%u starting kernel thread '%s' (pid %u)\n",
                 cpu, proc->name, proc->pid);

    __asm__ volatile("sti");

    // Read fn and arg from the top of the kernel stack (placed by KernelThreadCreate).
    auto* stackSlots = reinterpret_cast<uint64_t*>(proc->kernelStackBase + KERNEL_STACK_SIZE);
    KernelThreadFn fn = reinterpret_cast<KernelThreadFn>(stackSlots[-2]);
    void* arg = reinterpret_cast<void*>(stackSlots[-1]);

    fn(arg);

    // If fn returns, terminate this thread.
    SchedulerExitCurrentProcess(0);
}

static void InheritSeccompForBirth(Process* proc, Process* parent)
{
    SeccompFilter* filter = SeccompLoad(parent);
    SeccompRetain(filter);
    proc->seccompFilter = filter;
    if (ProcessGetNoNewPrivs(parent)) ProcessSetNoNewPrivs(proc);
    if (ProcessPidView(proc)) {
        ProcessSetGroupView(proc, parent, false, false);
        ProcessSetGroupView(proc, parent, true, false);
    }
}

#include "scheduler_process_birth.inc"

bool SchedulerAddProcessWithSeccomp(Process* proc, Process* parent)
{
    return AddProcessForBirth(proc, parent);
}

void SchedulerRemoveProcess(Process* proc)
{
    uint64_t rlf2 = SchedLockAcquire(g_readyLock);
    SchedTrace(proc, STR_REMOVE_PROC);
    // BRO-173: ALWAYS unlink from the policy ready-queue, not just when
    // state==Ready.  A process being destroyed is typically Terminated (it was
    // reaped), but it may still be linked in the policy's intrusive
    // doubly-linked queue — e.g. a thread that was Ready (enqueued) when
    // exit_group marked it Terminated; Terminated does not dequeue.  Skipping
    // the remove here left dangling next/prev links and a stale readyCount in
    // the RR queue; once the pid was freed and reused the list corrupted,
    // PickNext then handed back a freed/wrong pid and the scheduler jumped
    // through a use-after-freed Process (0xcc-poison panic).  Remove is
    // idempotent (no-op if the pid isn't queued), so this is always safe.
    ReadyQueueRemoveLocked(proc);
    // BRO-176/SIG2: clear the pid->proc map under the SAME lock that guards it
    // (PickNextLocked reads it).  Previously this was done after the lock was
    // released, racing the locked reader and leaving a window where a reused pid
    // could observe a stale mapping.  Cleared here, before SchedulerFreePid makes
    // the pid available for reuse.
    if (proc->pid > 0 && proc->pid < SCHED_MAX_PIDS && g_pidToProcess[proc->pid] == proc) {
        if (!proc->isKernelThread && UserShaped(SchedulerGetUserPolicy(proc))) --g_userShapedCount;
        g_pidToProcess[proc->pid] = nullptr;
    }
    SchedLockRelease(g_readyLock, rlf2);

    uint64_t alf2 = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        if (g_allProcesses[i] == proc)
        {
            g_allProcesses[i] = g_allProcesses[--g_processCount];
            break;
        }
    }
    SchedLockRelease(g_allProcLock, alf2);

    SchedulerFreePid(proc->pid);
}

#include "scheduler_highres.inc"
#include "scheduler_block.inc"

void SchedulerMarkStopped(Process* proc, int signal)
{
    uint64_t rlf = SchedLockAcquire(g_readyLock);
    if (proc->state != ProcessState::Terminated && !proc->terminalPending)
    {
        SchedulerCancelHighresBlockLocked(proc);
#if defined(BROOK_GPU_SUBMISSION_TIMING)
        proc->highresWait.irqNs = proc->highresWait.readyNs = 0;
#endif
        proc->state = ProcessState::Stopped;
        proc->stopSignal = static_cast<uint8_t>(signal);
        proc->stopReported = false;
        proc->continuedPending = false;
        __atomic_store_n(&proc->resumePending, false, __ATOMIC_RELEASE);
        __atomic_store_n(&proc->wakeAfterSwitch, false, __ATOMIC_RELEASE);
        __atomic_store_n(&proc->pendingWakeup, 0, __ATOMIC_RELEASE);
        ReadyQueueRemoveLocked(proc);
        uint64_t alf = SchedLockAcquire(g_allProcLock);
        NotifyParentGroupLocked(proc);
        SchedLockRelease(g_allProcLock, alf);
    }
    SchedLockRelease(g_readyLock, rlf);
}

static bool KernelRegionTerminated(Process* p)
{
    return __atomic_load_n(reinterpret_cast<uint8_t*>(&p->state), __ATOMIC_ACQUIRE) ==
        static_cast<uint8_t>(ProcessState::Terminated);
}

// Lock-free unless a terminator is deciding concurrently (kernel_region.h).
// IF is clear across publication so this CPU's timer tick, whose BSP reaper
// also enters a region, cannot interleave with it.
// `sched kregion locked` restores the former ready-lock entry/leave for A/B
// measurement. Both modes interoperate: locked entry is serialized with the
// terminator, which uses the store-then-load check either way.
static bool g_kernelRegionLocked = false;
bool SchedulerKernelRegionLockedMode(int mode)
{
    if (mode >= 0) __atomic_store_n(&g_kernelRegionLocked, mode != 0, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_kernelRegionLocked, __ATOMIC_RELAXED);
}

static bool KernelRegionTryEnter(Process* proc)
{
    if (__atomic_load_n(&g_kernelRegionLocked, __ATOMIC_RELAXED)) {
        uint64_t flags = SchedLockAcquire(g_readyLock);
        if (KernelRegionTerminated(proc)) {
            SchedLockRelease(g_readyLock, flags);
            return false;
        }
        ProcessRef(proc);
        __atomic_fetch_add(&proc->kernelRegionDepth, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&proc->kernelOperationProtected, true, __ATOMIC_RELAXED);
        SchedLockRelease(g_readyLock, flags);
        return true;
    }
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    ProcessRef(proc);
    KernelRegionUndo undo;
    bool entered = KernelRegionOwnerEnter(proc, KernelRegionTerminated, &undo) ==
        KernelRegionEnter::Entered;
    if (!entered) {
        const uint64_t rlf = SchedLockAcquire(g_readyLock);
        entered = KernelRegionResolveLocked(proc, KernelRegionTerminated, undo);
        SchedLockRelease(g_readyLock, rlf);
    }
    if (!entered) ProcessUnref(proc);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    return entered;
}

void SchedulerKernelRegionEnter(Process* proc)
{
    if (!KernelRegionTryEnter(proc)) {
        SchedulerYield();
        __builtin_trap();
    }
}

void SchedulerKernelRegionLeave(Process* proc)
{
    // No lock: the operation latch keeps termination deferred until the
    // locked operation boundary, even after depth reaches zero.
    if (__atomic_load_n(&g_kernelRegionLocked, __ATOMIC_RELAXED)) {
        uint64_t flags = SchedLockAcquire(g_readyLock);
        if (!KernelRegionOwnerLeave(proc)) __builtin_trap();
        ProcessUnref(proc);
        SchedLockRelease(g_readyLock, flags);
        return;
    }
    if (!KernelRegionOwnerLeave(proc)) __builtin_trap();
    ProcessUnref(proc);
}

#include "scheduler_process_terminal.inc"

void SchedulerStop(Process* proc, int signal)
{
    // Like SchedulerBlock but sets Stopped instead of Blocked.
    // Used by SIGTSTP/SIGTTIN/SIGTTOU default handlers.
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");

    SchedulerMarkStopped(proc, signal);

    uint32_t cpu = ThisCpu();
    if (proc == g_perCpu[cpu].currentProcess)
        SchedulerYield();

    if (flags & 0x200)
        __asm__ volatile("sti" ::: "memory");
}

#include "scheduler_unblock.inc"

uint32_t SchedulerReadyCount()
{
    uint64_t rlf5 = SchedLockAcquire(g_readyLock);
    uint32_t count = g_schedOps->ReadyCount(g_schedState);
    SchedLockRelease(g_readyLock, rlf5);
    return count;
}

Process* SchedulerCurrentProcess()
{
    // A preemption between reading the CPU index and indexing g_perCpu may
    // migrate this thread. Use the single GS-relative process lookup instead.
    return ProcessCurrent();
}

// ---------------------------------------------------------------------------
// Context switch logic
// ---------------------------------------------------------------------------

// Check blocked processes for timed wakeups (called with NO locks held).
// Shared by default: a stalled BSP must not freeze timed wakeups (`sched wakes
// bsp` restores the old BSP-only scans live).
static WakeScanHandoff g_wakeScanHandoff(2000000,true);
// Only TryBlockedWakeScan calls CheckBlockedWakeups, and its handoff token is
// held across the complete snapshot, wake and reference-release sequence.
// Keeping the candidate array here avoids a task-capacity-sized allocation on
// the timer interrupt stack; the handoff also excludes AP/BSP overlap.
static Process* g_wakeScanCandidates[MAX_PROCESSES];
bool SchedulerWakeScanControl(int mode,bool reset){return g_wakeScanHandoff.Control(mode,reset);}
WakeScanSnapshot SchedulerWakeScanRead(){return g_wakeScanHandoff.Snapshot();}

static uint32_t CheckBlockedWakeups()
{
    uint64_t now = ApicTickCount();
    uint32_t unblockCount = 0;

    uint64_t alf3 = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        bool resume = p->state == ProcessState::Stopped &&
            __atomic_load_n(&p->resumePending, __ATOMIC_ACQUIRE);
        if (p->state != ProcessState::Blocked && !resume) continue;
        if (__atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE) != -1) continue;

        // Timed wakeup OR deferred wakeup from SchedulerUnblock race
        bool timedWake = (p->wakeupTick != 0 && now >= p->wakeupTick);
        bool pendingWake = __atomic_load_n(&p->pendingWakeup, __ATOMIC_ACQUIRE) != 0 ||
            __atomic_load_n(&p->syncGrantWakeup, __ATOMIC_ACQUIRE) != 0;

        if (resume || timedWake || pendingWake)
        {
            if (unblockCount < MAX_PROCESSES) {
                ProcessRef(p);
                g_wakeScanCandidates[unblockCount++] = p;
            }
        }
    }
    SchedLockRelease(g_allProcLock, alf3);

    uint32_t woken = 0;
    for (uint32_t i = 0; i < unblockCount; ++i) {
        auto* process=g_wakeScanCandidates[i];
        g_wakeScanCandidates[i]=nullptr;
        if (SchedulerConsumeDeferredWake(process, now, false))
            ++woken;
        ReleaseSchedulerReference(process, false);
    }
    return woken;
}

static uint32_t TryBlockedWakeScan(unsigned cpu)
{
    if(cpu && !g_wakeScanHandoff.Shared())return 0;
    uint64_t now=0;if(!ReadStableElapsedClockNs(&now))now=0;
    const auto token=g_wakeScanHandoff.Begin(cpu,now);if(!token.sequence)return 0;
    const auto count=CheckBlockedWakeups();
    uint64_t end=0;if(!ReadStableElapsedClockNs(&end))end=0;
    if(!g_wakeScanHandoff.Complete(token,end,count))__builtin_trap();
    return count;
}

// Reap terminated processes.
static volatile uint32_t g_reapInProgress = 0;

static bool ThreadGroupHasLivePeerLocked(Process* proc)
{
    if (!proc) return false;
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (p && p != proc && p->tgid == proc->tgid &&
            p->state != ProcessState::Terminated)
        {
            // Only non-terminated peers block leader fd cleanup and reaping.
            // Threads share the page table with the leader — destroying it
            // while a running/sleeping thread still references it causes
            // corruption. Once a peer is Terminated it no longer executes,
            // so the leader can safely close its fds (pipe write ends, etc.)
            // without waiting for the peer to be reaped from g_allProcesses.
            return true;
        }
    }
    return false;
}

static void ReapTerminated()
{
    // Guard against re-entry: if PmmKillPid→SerialPrintf→serial-lock-sti
    // lets the timer fire again while we're mid-reap, don't nest.
    if (__atomic_exchange_n(&g_reapInProgress, 1, __ATOMIC_ACQUIRE))
        return;

    uint32_t cpu = ThisCpu();
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; )
    {
        Process* p = g_allProcesses[i];
        if (p->state == ProcessState::Terminated
            && __atomic_load_n(&p->reapable, __ATOMIC_ACQUIRE)
            && __atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE) == -1
            && __atomic_load_n(&p->refCount, __ATOMIC_ACQUIRE) == 0
            && p != g_perCpu[cpu].currentProcess)
        {
            if (!p->isThread && (ThreadGroupHasLivePeerLocked(p) || PidNamespaceInitAwaitingDrain(p)))
            {
                ++i;
                continue;
            }

            // Threads (isThread=true) are never wait()-able children —
            // auto-reap them regardless of parent state. Without this,
            // c-ares resolver threads (CLONE_THREAD) from curl accumulate
            // as zombies because parentPid points to the grandparent
            // (nix-fetch) which is alive and never calls waitpid for them.
            if (p->isThread)
            {
                // Thread — auto-reap immediately
            }
            // If parentPid != 0, check if the parent still exists.
            // If the parent is gone, reparent to 0 so we can reap.
            else if (p->parentPid != 0)
            {
                // Do not bypass subreaper adoption in this fallback path.
                ReparentDeadGroupLocked(p->parentPid);
                if (p->parentPid != 0)
                {
                    // Parent may still call wait4 — skip for now
                    ++i;
                    continue;
                }
            }

            // BRO-176: do NOT reap a thread-group LEADER (which frees the shared
            // user address space in ProcessDestroy) while any thread sharing that
            // address space is still un-reaped.  asLiveThreads counts those
            // threads, INCLUDING a Terminated sibling still in the pick->switch
            // window (picked Ready, runningOnCpu transiently -1) — which slips
            // past both ThreadGroupHasLivePeerLocked (it is Terminated) and the
            // Phase-2 quiesce-wait (its runningOnCpu reads -1).  Gating the
            // leader's reap here keeps the shared page table + user pages alive
            // until every such thread has been switched-away and reaped, so a
            // thread resuming via DoSwitch never loads a freed cr3 (BRO-176 UAF).
            if (!p->isThread &&
                __atomic_load_n(&p->asLiveThreads, __ATOMIC_ACQUIRE) > 0)
            {
                ++i;
                continue;
            }

            // Claim sole destruction ownership before dropping the registry lock.
            g_allProcesses[i] = g_allProcesses[--g_processCount];
            SchedLockRelease(g_allProcLock, alf);
            DbgPrintf("SCHED: reaping '%s' (pid %u) compReg=%d reapable=%d\n",
                       p->name, p->pid,
                       __atomic_load_n(&p->compositorRegistered, __ATOMIC_ACQUIRE),
                       __atomic_load_n(&p->reapable, __ATOMIC_ACQUIRE));
            ProcessDestroy(p);
            // ProcessDestroy calls SchedulerRemoveProcess
            alf = SchedLockAcquire(g_allProcLock);
            // Restart scan — list was modified.
            i = 0;
        }
        else
        {
            ++i;
        }
    }
    SchedLockRelease(g_allProcLock, alf);

    __atomic_store_n(&g_reapInProgress, 0, __ATOMIC_RELEASE);
}

// Perform a context switch from `oldProc` to `newProc`.
// If `requeueOld` is true, the old process is re-inserted into the ready
// queue **after** context_switch has saved its state — this prevents the
// race where another CPU picks the process while it's still mid-switch.
//
// IMPORTANT: We store requeueOld info in per-CPU state, NOT on the stack.
// After context_switch, the resumed process returns into a *previous*
// DoSwitch invocation with that invocation's stack-local variables.
// Per-CPU state is tied to the physical CPU and is NOT saved/restored.
static void DoSwitch(Process* oldProc, Process* newProc, bool requeueOld = false,
                     bool holdingReadyLock = false)
{
    __asm__ volatile("cli");

    // Use-after-free / corruption guard.  Both pointers must be canonical
    // kernel-half addresses pointing at a live Process struct.  If a stale
    // pointer made it onto the run queue or wakeup list, deref'ing fields
    // here would otherwise produce a non-canonical fault deep inside the
    // dispatch path; the magic check turns that into a clear, attributable
    // panic naming the offending pointer.
    auto validate = [](Process* p, const char* who) {
        uint64_t v = (uint64_t)p;
        if (v == 0 || (v >> 47) != 0x1FFFFULL)
        {
            KernelPanic("SCHED: %s pointer %p not canonical kernel-half\n", who, p);
        }
        if (p->magic != PROCESS_MAGIC)
        {
            KernelPanic("SCHED: %s=%p has bad magic 0x%lx (expected 0x%lx) — UAF?\n",
                        who, p, p->magic, PROCESS_MAGIC);
        }
        // State must be a valid enum value (0..4 in our enum).
        uint32_t s = (uint32_t)p->state;
        if (s > 4)
        {
            KernelPanic("SCHED: %s=%p (pid=%u) has corrupt state=%u\n",
                        who, p, p->pid, s);
        }
    };
    validate(oldProc, "oldProc");
    validate(newProc, "newProc");

    uint32_t cpu = ThisCpu();

    // Every runnable user-process claim is made under the ready lock. The
    // only unlocked dispatches are this CPU's private idle fallback.
    if (!holdingReadyLock && newProc != g_perCpu[cpu].idleProcess)
        KernelPanic("SCHED: unlocked non-idle dispatch pid=%u", newProc->pid);

    if (!ProcessCanRunOnCpu(newProc, cpu))
        KernelPanic("SCHED: ineligible dispatch pid=%u cpu=%u", newProc->pid, cpu);

    // Double-schedule detection: newProc must not already be running on another CPU.
    int32_t prevCpu = __atomic_exchange_n(&newProc->runningOnCpu, (int32_t)cpu, __ATOMIC_ACQ_REL);
    if (prevCpu != -1)
    {
        // Restore the original runningOnCpu — we're not taking this process.
        __atomic_store_n(&newProc->runningOnCpu, prevCpu, __ATOMIC_RELEASE);

        // Held-lock dispatch invariant: when the caller hands us a process it
        // picked under g_readyLock (still held here), that process was removed
        // from the policy ready queue AND verified runningOnCpu==-1 inside the
        // same uninterrupted IF=0 critical section. Nothing can have claimed it
        // since. If prevCpu!=-1 fires anyway the lock discipline is broken — and
        // the lock-free bail path below would self-deadlock re-acquiring
        // g_readyLock. Fail loudly instead.
        if (holdingReadyLock)
        {
            KernelPanic("SCHED: held-lock claim race on pid=%u: runningOnCpu=%d, "
                        "expected -1 (g_readyLock discipline broken)",
                        newProc->pid, prevCpu);
        }

        // BRO-176 lost-enqueue fix: newProc was REMOVED from the ready queue by
        // the caller's PickNextLocked (PickNext only checks state==Ready, NOT
        // runningOnCpu, so a process that is Ready but still marked running on
        // another CPU during the pick->switch window can be selected here). We
        // are declining to run it. If we just return, newProc is left
        // state==Ready but absent from the policy ready queue — leaked forever
        // (the schedstress slow-leak strand the SCHED STALL/SCHEDTRACE caught:
        // workers vanish one at a time and throughput decays). Put it back.
        //
        // We must enqueue via the policy directly: ReadyQueueInsertLocked would
        // trip its runningOnCpu!=-1 halt-guard (we just restored
        // runningOnCpu=prevCpu). That is safe — the policy's queued-flag makes
        // Enqueue idempotent (no double-link if prevCpu also requeues it), and
        // DoSwitch's own double-schedule guard prevents any premature pick from
        // actually running it while prevCpu still owns it. If newProc is
        // concurrently blocked/terminated, a later PickNext drops it from the
        // queue (it checks state==Ready), so a stale enqueue self-heals.
        if (newProc->state == ProcessState::Ready && newProc->pid != 0)
        {
            uint64_t rlfDs = SchedLockAcquire(g_readyLock);
            PolicyEnqueueLocked(newProc);
            SchedLockRelease(g_readyLock, rlfDs);
            SchedTrace(newProc, STR_DS_BAIL_ENQ);
        }
        else
        {
            SchedTrace(newProc, STR_DS_BAIL_SKIP);
        }

        // Rate-limit: this path fires repeatedly when a hot process is
        // contended between CPUs (e.g. a long-running nar-unpack).  It's a
        // benign avoided-race, not a bug; log once per second per CPU.
        static uint64_t lastLogMs[SCHED_MAX_CPUS] = {};
        uint64_t nowMs = ApicTickCount();
        if (nowMs - lastLogMs[cpu] >= 1000)
        {
            lastLogMs[cpu] = nowMs;
            SerialPrintf("SCHED: double-schedule avoided: '%s' (pid %u) on CPU%d, "
                         "CPU%u will retry. oldProc='%s' pid=%u\n",
                         newProc->name, newProc->pid, prevCpu, cpu,
                         oldProc->name, oldProc->pid);
        }

        // If old process can still run, just continue it.
        uint64_t restoreFlags = SchedLockAcquire(g_readyLock);
        if (oldProc->state == ProcessState::Running ||
            oldProc->state == ProcessState::Ready)
        {
            oldProc->state = ProcessState::Running;
            SchedLockRelease(g_readyLock, restoreFlags);
            __asm__ volatile("sti");
            return;
        }
        SchedLockRelease(g_readyLock, restoreFlags);

        // Old process is blocked/terminated — switch to our own idle.
        Process* idle = g_perCpu[cpu].idleProcess;
        if (idle && idle != newProc)
        {
            newProc = idle;
            int32_t idlePrev = __atomic_exchange_n(&idle->runningOnCpu, (int32_t)cpu, __ATOMIC_ACQ_REL);
            if (idlePrev != -1)
            {
                // Even our idle is busy — just hlt and wait for next tick.
                __atomic_store_n(&idle->runningOnCpu, idlePrev, __ATOMIC_RELEASE);
                __asm__ volatile("sti");
                return;
            }
        }
        else
        {
            __asm__ volatile("sti");
            return;
        }
    }

    const uint64_t runtimeFlags = holdingReadyLock ? 0 : SchedLockAcquire(g_readyLock);
    if (requeueOld) SchedRunQueue(oldProc);
    RuntimeDispatchLocked(cpu, newProc);
#if defined(BROOK_GPU_SUBMISSION_TIMING)
    auto& deadline = newProc->highresWait;
    const uint64_t deadlineIrqNs = deadline.irqNs;
    const uint64_t deadlineReadyNs = deadline.readyNs;
    if (deadlineIrqNs) deadline.irqNs = deadline.readyNs = 0;
#endif
    if (!holdingReadyLock) SchedLockRelease(g_readyLock, runtimeFlags);
    g_perCpu[cpu].currentProcess = newProc;
    PublishCpuOwner(cpu, newProc);
    if (newProc != g_perCpu[cpu].idleProcess)
        __atomic_store_n(&newProc->schedLastCpu, cpu + 1, __ATOMIC_RELAXED);
    {   // Who held this CPU until now, and for how long (one TSC read).
        auto& s = g_perCpu[cpu];
        uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
        const uint64_t now = (uint64_t(hi) << 32) | lo;
        s.lastFromRanTsc = s.lastDispatchTsc && now > s.lastDispatchTsc ? now - s.lastDispatchTsc : 0;
        s.lastFromPid = oldProc->pid; s.lastFromKernel = oldProc->isKernelThread;
        s.lastFromIdle = oldProc == s.idleProcess; s.lastDispatchTsc = now;
        __atomic_store_n(&s.switchSeq, s.switchSeq + 1, __ATOMIC_RELEASE);
    }
    if (g_perCpu[cpu].cpuEnv) {
        g_perCpu[cpu].cpuEnv->currentPid = newProc->pid;
        g_perCpu[cpu].cpuEnv->currentProcess = reinterpret_cast<uint64_t>(newProc);
    }
    newProc->state = ProcessState::Running;
    if (holdingReadyLock) RecordReadyDispatch(newProc);
    SchedTrace(newProc, STR_RUN);
    __atomic_store_n(&newProc->runningOnCpu, static_cast<int32_t>(cpu), __ATOMIC_RELEASE);
    // Track which CPUs have this process's TLB entries loaded
    __atomic_or_fetch(&newProc->tlbCpuMask, 1ULL << cpu, __ATOMIC_RELEASE);
    // BRO-176/SIG1: also record this CPU in the address-space footprint mask
    // (leader-owned union) so shootdowns reach every sibling-thread CPU.
    __atomic_or_fetch(AddressSpaceTlbMaskPtr(newProc), 1ULL << cpu, __ATOMIC_RELEASE);
    g_perCpu[cpu].sliceStartTick = ApicTickCount();

    // A pending slot owns a reference until DrainPostSwitch's final access.
    // A remote kill may publish reapable as soon as assembly releases the old
    // CPU; without this hold it could free the pointer before we drain it.
    if (g_perCpu[cpu].pendingRequeue || g_perCpu[cpu].pendingRetire)
        KernelPanic("SCHED: undrained post-switch ownership on CPU%u", cpu);
    if (requeueOld)
        ProcessRef(oldProc);
    g_perCpu[cpu].pendingRequeue = requeueOld ? oldProc : nullptr;

    // BRO-173/175: if we are switching away from a process that is already
    // Terminated, hand it to the retire path so the resuming process's
    // DrainPostSwitch marks it reapable once it is fully off its kernel stack.
    // This closes a race in the self-exit path: SchedulerExitCurrentProcess
    // sets state=Terminated with interrupts still ENABLED (it does SIGCHLD /
    // reparent work under g_allProcLock before the cli + its own pendingRetire
    // store).  A timer tick landing in that window descheduls the Terminated
    // proc through here (SchedulerTimerTick's Terminated branch) — it would
    // otherwise be switched out Terminated/runningOnCpu=-1 but never marked
    // reapable (its own pendingRetire store at the tail of
    // SchedulerExitCurrentProcess is never reached), wedging the reaper and
    // livelocking the parent's wait/fork loop.  The leader hits this far more
    // often than a plain thread because of the extra SIGCHLD/reparent work that
    // widens the interrupts-enabled window.
    // A kill can arrive after this check but before assembly releases the
    // old CPU. Keep a post-switch hold for every non-requeued process, so
    // late termination still cancels waiters and publishes safe retirement.
    if (oldProc != newProc && !requeueOld &&
        !g_perCpu[cpu].pendingRetire)
    {
        ProcessRef(oldProc);
        g_perCpu[cpu].pendingRetire = oldProc;
    }

    // Held-lock dispatch release point. The run-queue decision is now fully
    // committed under one IF=0 hold of g_readyLock: newProc was de-queued in
    // PickNextLocked, claimed (runningOnCpu=cpu), marked Running, and the
    // outgoing requeue/retire intents are recorded in per-CPU state. Everything
    // remaining (TSS/syscall-stack/CR3 setup + context_switch) is per-CPU and
    // intentionally runs with IF still 0 — the resumed thread restores its own
    // IF. Drop the lock RAW (no sti) so we never re-enable interrupts in the
    // pick->switch gap that caused the BRO-176 lost-enqueue strand.
    if (holdingReadyLock)
        SchedLockReleaseRaw(g_readyLock);

    GdtSetTssRsp0ForCpu(cpu, newProc->kernelStackTop);
    SetSyscallStack(cpu, newProc->kernelStackTop);

    // Validate XSAVE area alignment.
    auto oldFxAddr = reinterpret_cast<uintptr_t>(&oldProc->fxsave);
    auto newFxAddr = reinterpret_cast<uintptr_t>(&newProc->fxsave);
    if ((oldFxAddr & 0x3F) || (newFxAddr & 0x3F))
    {
        SerialPrintf("SCHED FATAL: XSAVE area misaligned! old=%p new=%p\n",
                     (void*)oldFxAddr, (void*)newFxAddr);
        for (;;) __asm__ volatile("hlt");
    }

    // Clear old process's TLB CPU mask bit — after CR3 switch, this CPU's TLB
    // no longer has the old process's entries (different address spaces).
    if (oldProc != newProc)
        __atomic_and_fetch(&oldProc->tlbCpuMask, ~(1ULL << cpu), __ATOMIC_RELEASE);

    // Fault guard: breadcrumb the address-space change and refuse a root that
    // would fault on load (a triple fault: reset, nothing logged).
    FaultGuardBeforeLoad(cpu, oldProc, newProc, false);
    // Update per-CPU currentCr3 so TLB shootdown can determine which CPUs
    // are running a given address space (critical for CoW fork correctness).
    SmpSetCurrentCr3(cpu, newProc->savedCtx.cr3);

#if defined(BROOK_GPU_SUBMISSION_TIMING)
    if (deadlineIrqNs && deadlineReadyNs >= deadlineIrqNs) {
        uint64_t now;
        if (ApicReadHighresLocalClock(now) && now >= deadlineReadyNs)
            ProfilerTraceClientWait(newProc, FrameHighresWakeLatency,
                                    deadlineReadyNs - deadlineIrqNs, now - deadlineReadyNs);
    }
#endif
    ProfilerContextSwitch(oldProc, newProc);

#ifdef BROOK_SCHED_START_TEST_HOOKS
    // A new invocation after a restart must not count as resuming this frame.
    // The first AP dispatch snapshots this exact stack address and nonce.
    volatile uint64_t startTestCookie = __atomic_add_fetch(&g_startTestCookieSequence, 1, __ATOMIC_RELAXED);
    if (oldProc->pid < SCHED_MAX_PIDS)
        g_startTestCookies[oldProc->pid] = {&startTestCookie, startTestCookie};
#endif
    ContextSwitchCommitted(cpu);
    context_switch(&oldProc->savedCtx, &newProc->savedCtx,
                   &oldProc->fxsave, &newProc->fxsave,
                   &oldProc->runningOnCpu);

    // --- We return here when another CPU (or this one) switches back to us ---

    DrainPostSwitch(ThisCpu());
#ifdef BROOK_SCHED_START_TEST_HOOKS
    const uint32_t arrivalCpu = ThisCpu();
    StartTestArrival(arrivalCpu, ProcessCurrent(), arrivalCpu == 1 ? "resumed-user" : "resumed-kernel",
                     &startTestCookie);
#endif
}

#include "scheduler_stall.inc"

void SchedulerTimerTick(bool allowPreempt, const TimerWakeToken* timerProbe,bool periodicTimer,uint64_t interruptedRip,TimerIrqSchedulerStages* stages)
{
    if (!g_schedulerRunning)
        return;
    {   // A reschedule IPI (or any tick) on this CPU consumes its pending kick.
        const uint32_t kickCpu=ThisCpu();
        if(kickCpu<64 && (__atomic_load_n(&g_kickPendingMask,__ATOMIC_RELAXED)&(uint64_t{1}<<kickCpu)))
            __atomic_and_fetch(&g_kickPendingMask,~(uint64_t{1}<<kickCpu),__ATOMIC_RELEASE);
    }
    const uint64_t timerScheduler=timerProbe?TimerWakeTimingNow():0;
    IdleIrqAccountingPending idleAccounting;

    // An idle CPU with nothing queued needs neither the runtime sample nor the
    // idle dispatch below: the next dispatch's ownership sample charges the
    // whole interval to the idle owner. Without this every idle CPU takes the
    // global ready lock twice per millisecond. Diagnostics that observe each
    // idle tick (ready-latency watch, coalesced idle accounting) keep the
    // original path, as does the BSP when its lost-enqueue check is due.
    bool idleQuiet=false;
    {
        const uint32_t entryCpu=ThisCpu();
        const auto* local=g_perCpu[entryCpu].currentProcess;
        idleQuiet=local && local==g_perCpu[entryCpu].idleProcess &&
            __atomic_load_n(&g_idleTickSkip,__ATOMIC_RELAXED) && ReadyHintEmpty() &&
            !g_readyLatency.Enabled() && !__atomic_load_n(&g_idleIrqAccountingCoalesce,__ATOMIC_ACQUIRE) &&
            (entryCpu!=0 || !PersistentReadyStallDue());
    }

    if(idleQuiet){
        if(stages){stages->acquiredNs=TimerWakeTimingNow();stages->deferred=true;stages->accountedNs=stages->acquiredNs;}
    }else{
        const uint32_t runtimeCpu=ThisCpu();
        const auto* local=g_perCpu[runtimeCpu].currentProcess;
        const bool runtimeCurrent=local!=nullptr;
        const bool runtimeIdle=local==g_perCpu[runtimeCpu].idleProcess;
        bool acquired=false;uint64_t runtimeFlags=0;
        const bool coalesceEnabled=__atomic_load_n(&g_idleIrqAccountingCoalesce,__ATOMIC_ACQUIRE);
        if(IdleIrqAccountingContext(coalesceEnabled,runtimeCpu,periodicTimer,allowPreempt,
                                   reinterpret_cast<uintptr_t>(local),
                                   reinterpret_cast<uintptr_t>(g_perCpu[runtimeCpu].idleProcess))){
            __asm__ volatile("pushfq; pop %0" : "=r"(runtimeFlags) :: "memory");
            if(runtimeFlags&0x200)IrqAccountingIncrement(g_idleIrqAccountingCounters[runtimeCpu].ifErrors);
            else if(idleAccounting.Begin(coalesceEnabled,runtimeCpu,periodicTimer,allowPreempt,
                    reinterpret_cast<uintptr_t>(local),
                    reinterpret_cast<uintptr_t>(g_perCpu[runtimeCpu].idleProcess),runtimeFlags))
                IrqAccountingIncrement(g_idleIrqAccountingCounters[runtimeCpu].coalesced);
        }
        const bool mayDefer=IrqAccountingMayDefer(__atomic_load_n(&g_irqAccountingTry,__ATOMIC_ACQUIRE),
            runtimeCpu,periodicTimer,allowPreempt,runtimeCurrent,runtimeIdle);
        if(!idleAccounting.active && mayDefer){
            auto& counts=g_irqAccountingCounters[runtimeCpu];
            __asm__ volatile("pushfq; pop %0" : "=r"(runtimeFlags) :: "memory");
            // Timer entry has IF=0. Unexpected enabled interrupts retain the
            // ordinary blocking path, rather than trying with unsafe exclusion.
            if(runtimeFlags&0x200)IrqAccountingIncrement(counts.ifErrors);
            else {
                IrqAccountingIncrement(counts.attempts);
                LockTraceToken trace{};uint32_t acquiredTicket=0;
                acquired=TicketTryClaim(&g_readyLock.next,&g_readyLock.serving,[&](uint32_t ticket){
                    IrqAccountingIncrement(counts.staleTicketWaits);
                    SchedLockWaitForTicket(g_readyLock,ticket,"irq-accounting-try-wrap");
                },TicketNoHook{},[&](uint32_t ticket){acquiredTicket=ticket;trace=LockTraceReserved(g_readyLock,ticket,"irq-accounting-try");});
                if(acquired){
                    g_readyOwner.Acquired(runtimeCpu,acquiredTicket);
                    LockTraceAcquired(trace);
                    LockWatchAcquire(&g_readyLock,LockWatchKind::Scheduler);
                }
                uint64_t afterFlags;__asm__ volatile("pushfq; pop %0" : "=r"(afterFlags) :: "memory");
                if((afterFlags^runtimeFlags)&0x200)IrqAccountingIncrement(counts.ifErrors);
                IrqAccountingIncrement(acquired?counts.successes:counts.deferred);
            }
        }
        if(!idleAccounting.active && (!mayDefer || (runtimeFlags&0x200))){
            // Classify the same captured admission inputs, not a later task
            // snapshot. These are diagnostic names, never admission choices.
            const char* site="irq-accounting-blocking";
            if(runtimeCurrent && !(allowPreempt && runtimeIdle)){
                if(!periodicTimer)site="irq-accounting-nonperiodic";
                else if(runtimeCpu==0)site="irq-accounting-bsp";
                else if(runtimeIdle)site="irq-accounting-ap-idle";
                else if(allowPreempt)site="irq-accounting-ap-user";
                else site="irq-accounting-ap-kernel";
            }
            runtimeFlags=SchedLockAcquire(g_readyLock,site);acquired=true;
        }
        if(stages){stages->acquiredNs=TimerWakeTimingNow();stages->deferred=!acquired;}
        if(acquired){
            RuntimeChargeLocked(runtimeCpu, RuntimeNow(runtimeCpu));
            // Delivered periodic-IRQ observations only. Ring-0 idle is a dispatch
            // opportunity, unlike a busy syscall/kernel thread. No extra clock,
            // policy callback or lock is introduced for the watched queue interval.
            if(periodicTimer && g_readyLatency.Enabled()){
                auto* observed=g_perCpu[runtimeCpu].currentProcess;
                const auto kind=allowPreempt?ReadyWatchTick::User:
                    observed && observed==g_perCpu[runtimeCpu].idleProcess?ReadyWatchTick::Idle:
                    observed && observed->state==ProcessState::Running?ReadyWatchTick::KernelBusy:ReadyWatchTick::Other;
                g_readyLatency.WatchTick(runtimeCpu,kind,interruptedRip,observed?observed->pid:0,observed?observed->incarnation:0);
            }
            if(stages)stages->accountedNs=TimerWakeTimingNow();
            SchedLockRelease(g_readyLock, runtimeFlags);
        }else if(stages)stages->accountedNs=stages->acquiredNs;
        // Deferral touched no ledger/policy/watch state. Continue all existing
        // housekeeping; a later successful sample or ownership boundary catches
        // up elapsed-minus-steal service. A coalesced idle sample is mandatory
        // below, including no-next dispatch. Missing watch ticks are not idle.
    }

    const uint64_t timerRuntime=timerProbe?TimerWakeTimingNow():0;

    // Drain pendingRetire on EVERY CPU, every tick. Without this, a process
    // that exits on CPU N while idle is running may leave pendingRetire set
    // until the next DoSwitch — which might not happen for a long time if
    // no processes are ready. The child's reapable flag stays false and
    // waitpid spins forever.
    uint32_t cpu = ThisCpu();
    DrainPostSwitch(cpu);

    // BSP retains POSIX expiry, alarms, reaping and policy ticks. Sleeping-task
    // wake scans are claimed by an AP when the BSP's are overdue (shared mode,
    // the default).
    if (cpu == 0)
    {
        // Registry -> timer is the only nested timer lock order. Expiry
        // publishes wake latches without acquiring readyLock or holding refs.
        uint64_t timerFlags = SchedLockAcquire(g_allProcLock);
        PosixTimersTickLocked(g_allProcesses, g_processCount);
        SchedLockRelease(g_allProcLock, timerFlags);
        const uint64_t timerScan=timerProbe?TimerWakeTimingNow():0;
        const auto wakeCandidates=TryBlockedWakeScan(0);
        const uint64_t timerScanEnd=timerProbe?TimerWakeTimingNow():0;

        // alarm()/ITIMER_REAL expiry runs in PosixTimersTickLocked above.
        // Default-action expiries are sent here, outside the registry lock,
        // as the old alarm scan did (signal delivery can take readyLock).
        {
            Process* fatal[16]; int fatalSignals[16];
            const uint32_t fatalCount = PosixTimersTakeFatal(fatal, fatalSignals, 16);
            for (uint32_t i = 0; i < fatalCount; ++i) {
                ProcessSendSignal(fatal[i], fatalSignals[i]);
                ReleaseSchedulerReference(fatal[i], false);
            }
        }

        DrainPidNamespaces();

        // Destruction closes filesystem handles and may sleep. Never run it
        // atop an interrupted kernel operation (which might own the same lock),
        // nor on a stack already selected for asynchronous terminal retirement.
        Process* reaper = g_perCpu[cpu].currentProcess;
        if (reaper && (allowPreempt || reaper == g_perCpu[cpu].idleProcess) &&
            KernelRegionTryEnter(reaper)) {
            ReapTerminated();
            SchedulerKernelRegionLeave(reaper);
        }

        // Periodically verify device registry integrity (~every 1000 ticks ≈ 1s).
        // This catches silent BSS corruption early before it causes a #GP.
        static uint32_t s_devCheckCounter = 0;
        if (++s_devCheckCounter >= 1000)
        {
            s_devCheckCounter = 0;
            DeviceCheckIntegrity();
        }

        // Notify policy of time passing (for anti-starvation boosts etc.).
        uint64_t rlf_tick = SchedLockAcquire(g_readyLock);
        g_schedOps->Tick(g_schedState, ApicTickCount());
        SchedLockRelease(g_readyLock, rlf_tick);

        // Sample load average every 5 seconds (on CPU 0 only)
        static uint64_t lastLoadSampleMs = 0; // BSP-only
        if (ClockTakePeriodicSample(ApicTickCount(), LOAD_SAMPLE_INTERVAL, lastLoadSampleMs))
        {
            uint32_t running = 0;
            uint64_t alf_load = SchedLockAcquire(g_allProcLock);
            for (uint32_t i = 0; i < g_processCount; ++i)
            {
                Process* p = g_allProcesses[i];
                if (!p) continue;
                if (p->state == ProcessState::Ready || p->state == ProcessState::Running)
                    ++running;
            }
            SchedLockRelease(g_allProcLock, alf_load);

            uint32_t sample = running * 1000;
            g_loadAvg1  = (g_loadAvg1  * LOAD_DECAY_1  + sample * (1000 - LOAD_DECAY_1))  / 1000;
            g_loadAvg5  = (g_loadAvg5  * LOAD_DECAY_5  + sample * (1000 - LOAD_DECAY_5))  / 1000;
            g_loadAvg15 = (g_loadAvg15 * LOAD_DECAY_15 + sample * (1000 - LOAD_DECAY_15)) / 1000;
        }
        if(timerProbe)TimerWakeTimingComplete(*timerProbe,timerScheduler,timerRuntime,
            timerScan,timerScanEnd,wakeCandidates,TimerWakeTimingNow(),ThisCpu());
    }

    // Reschedule IPIs do not create additional AP scan opportunities. Keep
    // ownership through wake publication/reference cleanup; an overdue owner
    // is never stolen, even if it is waiting for another scheduler lock.
    else if(periodicTimer)TryBlockedWakeScan(cpu);

    Process* cur = g_perCpu[cpu].currentProcess;
    if(idleAccounting.active){
        // AP housekeeping cannot voluntarily switch. Verify rather than assume
        // that invariant. Keep IF clear through validation and the IRQ tail;
        // an unexpected enabled IF is a failed candidate gate, not a new mode.
        uint64_t flags;__asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
        cpu=ThisCpu();cur=g_perCpu[cpu].currentProcess;
        if(!idleAccounting.Matches(cpu,reinterpret_cast<uintptr_t>(cur),
                                  reinterpret_cast<uintptr_t>(g_perCpu[cpu].idleProcess),flags)){
            auto& counts=g_idleIrqAccountingCounters[idleAccounting.cpu];
            IrqAccountingIncrement(counts.fallbacks);
            if(flags&0x200)IrqAccountingIncrement(counts.ifErrors);
            if(cpu!=idleAccounting.cpu || reinterpret_cast<uintptr_t>(cur)!=idleAccounting.identity ||
               cur!=g_perCpu[cpu].idleProcess)IrqAccountingIncrement(counts.identityErrors);
            // Charge the actual current ledger owner, never the earlier pointer
            // by assumption. Ownership changes themselves retain their flushes.
            const uint64_t fallbackFlags=SchedLockAcquire(g_readyLock,"irq-idle-accounting-fallback");
            RuntimeChargeLocked(cpu,RuntimeNow(cpu));
            SchedLockRelease(g_readyLock,fallbackFlags);
            idleAccounting.Finish();
        }
    }
    if (!cur)
        return;

    // CPU time accounting: charge one tick to the running process.
    // allowPreempt is true when the timer interrupted user mode (ring 3).
    // Only the periodic 1 ms timer is a tick: reschedule IPIs (more frequent
    // with sched-wake-idle) must not inflate busy/idle or user/sys ticks.
    if (periodicTimer && cur != g_perCpu[cpu].idleProcess)
    {
        if (allowPreempt)
            cur->userTicks++;
        else
            cur->sysTicks++;
        g_perCpu[cpu].busyTicks++;
        // ITIMER_VIRTUAL/PROF: one load unless a CPU interval timer is armed.
        if (__builtin_expect(IntervalTimerCpuArmed(), 0))
            IntervalTimerChargeTick(cur, allowPreempt, 1000000);
    }
    else if (periodicTimer)
    {
        g_perCpu[cpu].idleTicks++;
    }

    // Idle — if something became ready, switch to it.
    if (cur == g_perCpu[cpu].idleProcess)
    {
        // Recheck: the BSP wake scan above may have queued work since entry.
        if (idleQuiet && !idleAccounting.active && ReadyHintEmpty())
            return;
        uint64_t rlf7 = SchedLockAcquire(g_readyLock,"irq-idle-dispatch");
        const bool coalescedIdleSample=idleAccounting.active;
        if(coalescedIdleSample){
            RuntimeChargeLocked(cpu,RuntimeNow(cpu));
            auto& counts=g_idleIrqAccountingCounters[idleAccounting.cpu];
            IrqAccountingIncrement(counts.lateSamples);
            if(g_readyLatency.Enabled()){
                g_readyLatency.WatchTick(cpu,ReadyWatchTick::Idle,interruptedRip,cur->pid,cur->incarnation);
                IrqAccountingIncrement(counts.lateWatchTicks);
            }
            idleAccounting.Finish();
        }
        Process* next = PickNextLocked(cpu);
        if(coalescedIdleSample){
            auto& counts=g_idleIrqAccountingCounters[idleAccounting.cpu];
            IrqAccountingIncrement(next?counts.lateDispatch:counts.lateNoNext);
        }
        uint32_t readyN = g_schedOps->ReadyCount(g_schedState);
        if (next)
        {
            // Hold g_readyLock through DoSwitch's claim — it releases the lock
            // (raw, IF stays 0) right before context_switch.
            DoSwitch(cur, next, /* requeueOld */ false, /* holdingReadyLock */ true);
        }
        else
        {
            SchedLockRelease(g_readyLock, rlf7);
            if (cpu == 0) ReportPersistentReadyStall(cpu, readyN);
        }
        return;
    }

    if (allowPreempt) SchedulerKernelOperationBoundary();

    // A Terminated process MUST be descheduled immediately, regardless of
    // whether the tick interrupted user or kernel mode.  exit_group /
    // SchedulerKillThreadGroup marks sibling threads Terminated and then
    // spin-waits for runningOnCpu == -1.  If the victim is a pure user-mode
    // CPU spinner, ticks arrive with allowPreempt=true and the old code fell
    // through to the timeslice path, where `cur->state != Running` returned
    // WITHOUT descheduling — so the Terminated spinner kept burning its CPU
    // forever, the quiesce-wait never completed, and the teardown
    // reference/reap was leaked (BRO-173/175 residual stall).  Handle it here,
    // up front, for both modes.
    if (cur->state == ProcessState::Terminated)
    {
        uint64_t rlf_term = SchedLockAcquire(g_readyLock);
        ReadyQueueRemoveLocked(cur);
        Process* next = PickNextLocked(cpu);
        if (next)
        {
            DoSwitch(cur, next, /* requeueOld */ false, /* holdingReadyLock */ true);
        }
        else
        {
            SchedLockRelease(g_readyLock, rlf_term);
            Process* idle = g_perCpu[cpu].idleProcess;
            if (idle && idle != cur)
                DoSwitch(cur, idle, /* requeueOld */ false);
        }
        return;
    }

    // Brook currently treats kernel code as non-preemptible. Timer ticks still
    // sample, account, wake sleepers, and dispatch away from idle, but a tick
    // that interrupted a syscall/driver path must not deschedule the process
    // while it owns filesystem, VFS, or device-driver locks.
    if (!allowPreempt)
        return;

    // Keep the policy read and expiry decision in the same critical section as
    // policy replacement and queue mutation. Module state is not internally
    // synchronized; even a read can race an MLFQ boost or full state reset.
    uint64_t rlf8 = SchedLockAcquire(g_readyLock);
    g_perCpu[cpu].decisionRip=interruptedRip;g_perCpu[cpu].decisionPeriodic=periodicTimer;
    g_perCpu[cpu].decisionActive=true;
    const auto piCandidate = PiCandidateLocked(cpu);
    const auto currentRank = PiEffectiveRankLocked(cur);
    const bool piPreempt = piCandidate != SCHED_PID_NONE &&
        PiEffectiveRankLocked(g_pidToProcess[piCandidate]) < currentRank;
    const bool policyPreempt = g_schedOps->ShouldPreempt(g_schedState, cur->pid,
                                  ApicTickCount() - g_perCpu[cpu].sliceStartTick);
    const bool piCurrent = g_piDispatch[cur->pid].incarnation == cur->incarnation;
    const bool piPeer = piCandidate != SCHED_PID_NONE &&
        PiEffectiveRankLocked(g_pidToProcess[piCandidate]) <= currentRank;
    bool rotateUser = false;
    bool userThrottled = false;
    const bool affinityPreempt = !ProcessCanRunOnCpu(cur, cpu);
    const bool shouldPreempt = affinityPreempt || (g_userShapedCount ?
        UserShouldPreemptLocked(cpu, cur, rotateUser, userThrottled) :
        piPreempt || (policyPreempt && (!piCurrent || piPeer)));
    g_perCpu[cpu].decisionActive=false;
    if (!shouldPreempt)
    {
        SchedLockRelease(g_readyLock, rlf8);
        return;
    }

    // A syscall can publish Blocked before yielding, or a remote CPU can
    // publish a stop before this tick acquires the ready lock.
    // Also deschedule Stopped processes (SIGTSTP/SIGSTOP).
    if (cur->state == ProcessState::Stopped)
    {
        // Stopped process — remove from ready queue and switch away
        ReadyQueueRemoveLocked(cur);
        Process* next = PickNextLocked(cpu);
        if (next)
        {
            DoSwitch(cur, next, /* requeueOld */ false, /* holdingReadyLock */ true);
        }
        else
        {
            SchedLockRelease(g_readyLock, rlf8);
            // No other process — switch to idle
            Process* idle = g_perCpu[cpu].idleProcess;
            if (idle && idle != cur)
                DoSwitch(cur, idle, /* requeueOld */ false);
        }
        return;
    }
    // A remote terminal publication may have won before lock acquisition.
    if (cur->state != ProcessState::Running)
    {
        SchedLockRelease(g_readyLock, rlf8);
        return;
    }
    // An affinity move preserves policy service and may have to give up the
    // CPU even when no other task is eligible here.
    if (!affinityPreempt) g_schedOps->TimesliceExpired(g_schedState, cur->pid);
    Process* next = PickNextLocked(cpu);
    if (!next && (userThrottled || affinityPreempt)) next = g_perCpu[cpu].idleProcess;
    if (rotateUser) cur->userSchedOrder = cur->userSchedService = 0;

    if (!next)
    {
        SchedLockRelease(g_readyLock, rlf8);
        // Nothing else — keep running.
        g_perCpu[cpu].sliceStartTick = ApicTickCount();
        return;
    }

    // state=Ready set under g_readyLock; DoSwitch claims next + releases the
    // lock (raw) right before context_switch.
    cur->state = ProcessState::Ready;
    SchedTrace(cur, STR_READY_PREEMPT);
    DoSwitch(cur, next, /* requeueOld */ true, /* holdingReadyLock */ true);
}

void SchedulerYield()
{
    // Keep CPU selection and dispatch in the same non-preemptible region.
    uint64_t rlf9 = SchedLockAcquire(g_readyLock);
    uint32_t cpu = ThisCpu();
    Process* old = g_perCpu[cpu].currentProcess;
    if (!old) {
        SchedLockRelease(g_readyLock, rlf9);
        return;
    }
    Process* next = PickNextLocked(cpu);

    if (!next)
    {
        // If the process is Blocked/Terminated, it must NOT continue running.
        // Switch to the idle process so the CPU is available for other work
        // and the blocked process can be properly rescheduled when unblocked.
        if (old->state == ProcessState::Blocked ||
            old->state == ProcessState::Terminated ||
            old->state == ProcessState::Stopped || !ProcessCanRunOnCpu(old, cpu))
        {
            next = g_perCpu[cpu].idleProcess;
        } else {
            SchedLockRelease(g_readyLock, rlf9);
            return;
        }
    }

    // Re-enqueue old process after context_switch saves its state.
    bool requeue = (old->state == ProcessState::Running);
    if (requeue)
    {
        old->state = ProcessState::Ready;
        SchedTrace(old, STR_READY_YIELD);
    }
    // DoSwitch claims next + releases g_readyLock (raw) before context_switch.
    DoSwitch(old, next, requeue, /* holdingReadyLock */ true);
}

// Called with no kernel-operation guard or other lock held. A remote change
// may land while this task is in non-preemptible kernel code. The ready lock
// serializes publication with dispatch, and this boundary moves a previously
// dispatched task before it can return to user code on the excluded CPU.
void SchedulerRespectCurrentAffinity(Process* task)
{
    if (!task) task = SchedulerCurrentProcess();
    if (!task || task->isKernelThread ||
        !__atomic_load_n(&task->userCpuMask, __ATOMIC_ACQUIRE)) return;

    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    while (task->state == ProcessState::Running && !ProcessCanRunOnCpu(task, ThisCpu()))
        SchedulerYield();
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

// Is any queued task restricted to `cpu`? Only such a task needs this CPU
// to yield while other CPUs idle. Caller holds g_readyLock.
static bool QueuedPinnedToCpuLocked(uint32_t cpu)
{
    for (unsigned word = 0; word < sizeof(g_userReady) / sizeof(g_userReady[0]); ++word) {
        for (uint64_t bits = g_userReady[word]; bits; bits &= bits - 1) {
            const auto* task = g_pidToProcess[word * 64 + __builtin_ctzll(bits)];
            if (task && task->magic == PROCESS_MAGIC && task->state == ProcessState::Ready &&
                (ProcessAllowedCpus(task) & OnlineCpuMask()) == SchedulerCpuBit(cpu))
                return true;
        }
    }
    return false;
}

void SchedulerUserYield(const Process* syscallThread)
{
    // sched-yield-fast: with nothing queued there is nothing to yield to.
    // Return without the global ready lock, a switch or a requeue (Linux:
    // yield on a runqueue holding only the caller is a no-op). A stale zero
    // only delays a just-queued peer to the next yield, tick or idle kick.
    // Real-time callers keep the locked path: an exhausted RT budget must
    // still give the CPU to idle.
    const bool fast = __atomic_load_n(&g_yieldFast, __ATOMIC_RELAXED);
    if (fast && ReadyHintEmpty()) {
        const Process* self = syscallThread ? syscallThread : ProcessCurrent();
        if (!self || !UserSchedRealtime(SchedulerGetUserPolicy(self).policy)) {
            SchedCount(g_yieldCounters.fastEmpty);
            return;
        }
    }
    const auto flags = SchedLockAcquire(g_readyLock);
    const auto cpu = ThisCpu();
    auto* current = g_perCpu[cpu].currentProcess;
    if (!current || current->state != ProcessState::Running) {
        SchedLockRelease(g_readyLock, flags);
        return;
    }
    if (!ProcessCanRunOnCpu(current, cpu)) {
        SchedLockRelease(g_readyLock, flags);
        SchedulerRespectCurrentAffinity();
        return;
    }
    const auto sample = RuntimeNow(cpu);
    RuntimeChargeLocked(cpu, sample);
    // Equal or higher rank only; yield never demotes the caller (no policy
    // TimesliceExpired/VoluntaryYield call) and keeps its fair-share vruntime.
    const uint16_t pid = UserPickLocked(cpu);
    const bool throttled = g_userShapedCount && UserThrottledLocked(cpu, current);
    const bool peer = pid != SCHED_PID_NONE &&
        (throttled || UserDispatchRankLocked(cpu, g_pidToProcess[pid]) <= UserDispatchRankLocked(cpu, current));
    WakeHint peerHint{};
    if (fast && !throttled) {
        bool pinnedHere = false;
        uint32_t idleOthers = 0;
        if (peer) {
            peerHint = SchedulerWakeHint(g_pidToProcess[pid]);
            pinnedHere = (peerHint.allowed & OnlineCpuMask()) == SchedulerCpuBit(cpu) ||
                         QueuedPinnedToCpuLocked(cpu);
            uint64_t idle = __atomic_load_n(&g_idleCpuMask, __ATOMIC_ACQUIRE) & OnlineCpuMask() &
                            ~(uint64_t{1} << cpu);
            idle &= peerHint.allowed;
            idleOthers = SchedPopCount(idle);
        }
        const auto action = SchedYieldDecide(peer, pinnedHere, g_schedOps->ReadyCount(g_schedState), idleOthers);
        if (action != SchedYieldAction::Switch) {
            SchedLockRelease(g_readyLock, flags);
            if (action == SchedYieldAction::Kick) {
                // Every queued task has an idle CPU: make sure one is coming
                // and keep this CPU (no requeue, no migration). A spinning
                // caller must not resend an IPI while one is in flight.
                SchedCount(g_yieldCounters.kicked);
                const uint64_t inFlight = __atomic_load_n(&g_kickPendingMask, __ATOMIC_ACQUIRE) &
                                          __atomic_load_n(&g_idleCpuMask, __ATOMIC_ACQUIRE) & peerHint.allowed;
                if (__atomic_load_n(&g_wakeIdle, __ATOMIC_RELAXED) || !inFlight)
                    KickIdleCpu(peerHint);
            } else {
                SchedCount(g_yieldCounters.noPeer);
            }
            return;
        }
        SchedCount(g_yieldCounters.switched);
    } else {
        SchedCount(g_yieldCounters.legacy);
    }
    Process* next = nullptr;
    if (g_userShapedCount) {
        if (peer)
            next = PickNextLocked(cpu);
        if (!next && throttled) next = g_perCpu[cpu].idleProcess;
    } else if (peer) {
        PolicyDequeueLocked(pid);
        next = g_pidToProcess[pid];
        SchedTrace(next, STR_PICK_RETURN);
    }
    if (!next) {
        SchedLockRelease(g_readyLock, flags);
        return;
    }
    // Tail of its own level: the requeue after the switch takes a fresh order.
    current->state = ProcessState::Ready;
    current->userSchedOrder = current->userSchedService = 0;
    SchedTrace(current, STR_READY_YIELD);
    DoSwitch(current, next, /* requeueOld */ true, /* holdingReadyLock */ true);
}

SchedulerSwitchInfo SchedulerLastSwitch(uint32_t cpu)
{
    SchedulerSwitchInfo info{};
    if (cpu >= SCHED_MAX_CPUS) return info;
    const auto& s = g_perCpu[cpu];
    info.sequence = __atomic_load_n(&s.switchSeq, __ATOMIC_ACQUIRE);
    info.fromPid = s.lastFromPid; info.fromKernel = s.lastFromKernel; info.fromIdle = s.lastFromIdle;
    info.fromRanTsc = s.lastFromRanTsc;
    return info;
}

bool SchedulerIsRunning()
{
    return __atomic_load_n(&g_schedulerRunning, __ATOMIC_ACQUIRE);
}

extern "C" void SchedulerSleepMs(uint32_t ms)
{
    if (ms == 0) { SchedulerYield(); return; }

    Process* proc = ProcessCurrent();
    // Pre-scheduler / kernel-context with no current process: best-effort
    // busy spin so we don't deadlock early boot callers.
    if (!proc)
    {
        for (volatile uint32_t i = 0; i < ms * 25000; i++)
            __asm__ volatile("pause");
        return;
    }

    proc->wakeupTick = ApicTickCount() + ms;
    SchedulerBlock(proc);
}

[[noreturn]] void SchedulerExitCurrentProcess(int status, int terminationSignal)
{
    Process* proc = ProcessCurrent();
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    g_rtxPairingWorkerLease.Retire(proc->incarnation);
#endif
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    DebugPairingWorkerExiting(proc);
    DebugBridgeV3PairedReceiverExiting(proc);
#endif

    // Release any held kernel rwlocks / remove from wait queues.
    KRwLockCleanupOnExit(proc);
    // A vfork child killed by a signal never reaches sys_exit or exec.
    ProcessVforkRelease(proc);

    char procName[33];
    CopyProcessNameForLog(proc, procName);
    if (status != 0) {
        SerialPrintf("SCHED: '%s' (pid %u, tgid %u) exited with status %d%s\n",
                     procName, proc->pid, proc->tgid, status,
                     proc->isThread ? " [thread]" : "");
    } else {
        DbgPrintf("SCHED: '%s' (pid %u, tgid %u) exited with status %d%s\n",
                  procName, proc->pid, proc->tgid, status,
                  proc->isThread ? " [thread]" : "");
    }

    RobustFutexCleanup(proc); // owner-death before pthread_join observes completion

    // Thread exit: clear_child_tid + futex_wake for pthread_join
    if (proc->clearChildTid)
    {
        auto* space = proc->addressSpace;
        const uint64_t tid = proc->clearChildTid;
        // Exit cannot use a physical alias after a concurrent unmap or
        // device-aperture eviction. Keep the VMA and RAM leaf stable until
        // the atomic store, then drop the mapping lock before waking waiters.
        bool cleared = false;
        if (space && !(tid & 3) && tid < 0x0000800000000000ull)
        {
            KRwLockReadLock(&space->mutation);
            const auto* range = MappingRangeFind(space->ranges, tid);
            const uint64_t leaf = VmmReadLeaf(space->pageTable, VirtualAddress(tid));
            constexpr uint64_t needed = VMM_USER | VMM_PRESENT | VMM_WRITABLE;
            if (range && range->kind != MappingKind::Device && (leaf & needed) == needed) {
                const auto address = VmmLeafPhysical(leaf).raw() + (tid & 4095);
                auto* tidPtr = reinterpret_cast<volatile uint32_t*>(PhysToVirt(PhysicalAddress(address)).raw());
                __atomic_store_n(tidPtr, 0, __ATOMIC_RELEASE);
                cleared = true;
            }
            KRwLockReadUnlock(&space->mutation);
        }
        if (cleared) FutexWake(proc->tgid, tid, 1);
        else
        {
            SerialPrintf("SCHED: skip clearChildTid=0x%lx (no writable RAM leaf) pid=%u\n",
                         tid, proc->pid);
        }
    }

    bool hasLiveThreadPeer = false;
    {
        uint64_t alf = SchedLockAcquire(g_allProcLock);
        hasLiveThreadPeer = ThreadGroupHasLivePeerLocked(proc);
        SchedLockRelease(g_allProcLock, alf);
    }

    // The last task of a thread group closes the shared descriptor table now,
    // so pipe and socket peers see EOF/hang-up before any reap. That task may
    // be a thread: a worker's fatal fault or exit_group kills the leader
    // remotely, and Chromium reaps a dead child only after its channel hangs
    // up. A plain sys_exit from the leader does not terminate the group, and
    // shared fds/address-space state must remain valid for running pthreads.
    if (!hasLiveThreadPeer)
    {
        // Close all FDs immediately so pipe readers/writers get unblocked.
        ProcessCloseAllFds(proc);
    }

    if (!proc->isThread)
    {

        // Signal the compositor
        if (proc->fbVfbWidth > 0)
            proc->fbExitColor = (status < 0) ? 0x00CC0000u : 0x00001A3Au;
        UserFramebufferPublish(proc,nullptr,nullptr,0,0,0,0);
    }

    SchedulerKernelOperationBoundary(); // Exit cleanup has finished, including closes.
    SchedulerMarkTerminated(proc, terminationSignal ? (terminationSignal & 0x7f)
                                                    : ((status & 0xff) << 8));

    // Wake the parent process if it's blocked (likely in wait4).
    // Also send SIGCHLD to the parent.
    // Threads (isThread=true) do NOT send SIGCHLD — only process exits do.
    // In Linux, SIGCHLD is sent when the thread group leader exits, not
    // individual threads. Threads only wake their leader via futex on
    // clear_child_tid (handled above).
    {
        uint64_t alf = SchedLockAcquire(g_allProcLock);
        NotifyExitedParentLocked(proc);
        SchedLockRelease(g_allProcLock, alf);
    }

    SchedLockAcquire(g_readyLock);
    // FD close and exit cleanup above may block and resume on another CPU.
    // A CPU index captured before that cleanup would overwrite another CPU's
    // current process/GS environment and choose the wrong idle stack.
    uint32_t cpu = ThisCpu();
    ReadyQueueRemoveLocked(proc);
    Process* next = PickNextLocked(cpu);

    if (!next) next = g_perCpu[cpu].idleProcess;

    // Held-lock exit dispatch: keep g_readyLock from the pick through the claim
    // of `next` (runningOnCpu=cpu) so there is no window in which `next` is out
    // of the ready queue but not yet owned — the BRO-176 lost-enqueue race. The
    // lock is dropped RAW (IF stays 0) right before context_switch, matching
    // DoSwitch. Interrupts are already disabled by SchedLockAcquire; the cli
    // below is redundant but harmless.
    __asm__ volatile("cli" ::: "memory");

    // context_switch publishes off-CPU only after leaving this kernel stack.
    // Exiting process will never run again — clear its TLB CPU mask
    __atomic_and_fetch(&proc->tlbCpuMask, ~(1ULL << cpu), __ATOMIC_RELEASE);

    RuntimeDispatchLocked(cpu, next);
    g_perCpu[cpu].currentProcess = next;
    PublishCpuOwner(cpu, next);
    if (g_perCpu[cpu].cpuEnv) {
        g_perCpu[cpu].cpuEnv->currentPid = next->pid;
        g_perCpu[cpu].cpuEnv->currentProcess = reinterpret_cast<uint64_t>(next);
    }
    next->state = ProcessState::Running;
    RecordReadyDispatch(next);
    __atomic_store_n(&next->runningOnCpu, (int32_t)cpu, __ATOMIC_RELEASE);
    __atomic_or_fetch(&next->tlbCpuMask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_or_fetch(AddressSpaceTlbMaskPtr(next), 1ULL << cpu, __ATOMIC_RELEASE);
    // Keep per-CPU currentCr3 in sync with the address space we're switching to.
    // Without this the value stays stale (= the exiting process's CR3), and the
    // TLB-shootdown timeout-forgiveness path (apic.cpp) would mis-read it: a CPU
    // actually running `next` could be wrongly "forgiven" (its stale CR3 not
    // matching the shootdown target), leaving a stale writable COW TLB entry —
    // a COW double-free / UAF. DoSwitch updates this; this exit path must too.
    FaultGuardBeforeLoad(cpu, proc, next, true);
    SmpSetCurrentCr3(cpu, next->savedCtx.cr3);
    g_perCpu[cpu].sliceStartTick = ApicTickCount();
    GdtSetTssRsp0ForCpu(cpu, next->kernelStackTop);
    SetSyscallStack(cpu, next->kernelStackTop);

    // Mark this terminated process for deferred reap — DrainPostSwitch on the
    // resumed process will set reapable once the context_switch is complete
    // and this kernel stack is no longer in use.
    if (g_perCpu[cpu].pendingRequeue || g_perCpu[cpu].pendingRetire)
        KernelPanic("SCHED: undrained exit ownership on CPU%u", cpu);
    ProcessRef(proc);
    g_perCpu[cpu].pendingRetire = proc;

    // Drop g_readyLock RAW now that `next` is fully claimed and committed; IF
    // stays 0 across the switch (the resumed thread restores its own IF).
    SchedLockReleaseRaw(g_readyLock);

    ProfilerContextSwitch(proc, next);
    ContextSwitchCommitted(cpu);
    context_switch(&proc->savedCtx, &next->savedCtx,
                   &proc->fxsave, &next->fxsave,
                   &proc->runningOnCpu);

    __builtin_unreachable();
}

// A CPU's first selected task need not be new: another CPU can already have
// run and preempted it before this AP finishes starting. Restore its saved
// kernel continuation exactly as in normal dispatch. Re-entering initialEntry
// instead restarts user code with its existing memory and abandons any locks
// held by its suspended syscall (observed as double relocation in ld.so).
[[noreturn]] static void RestoreFirstProcess(Process* first, uint32_t cpu)
{
    SavedContext bootstrapContext{};
    FxsaveArea bootstrapFx{};
    volatile int32_t bootstrapRunningOnCpu = static_cast<int32_t>(cpu);
    SerialPrintf("SCHED: CPU%u first dispatch pid=%u saved_rip=0x%lx\n",
                 cpu, first->pid, first->savedCtx.rip);
    // These throwaway bootstrap objects live on the permanent boot stack.
    // No task can enqueue or resume them; context_switch only uses them as
    // destinations for the outgoing state before restoring the selected task.
    ContextSwitchCommitted(cpu);
    context_switch(&bootstrapContext, &first->savedCtx,
                   &bootstrapFx, &first->fxsave, &bootstrapRunningOnCpu);
    KernelPanic("SCHED: resumed discarded bootstrap context on CPU%u", cpu);
}

[[noreturn]] void SchedulerStart()
{
#ifdef BROOK_SCHED_START_TEST_HOOKS
    if (SmpGetCpuCount() < 5) KernelPanic("SCHED_START_TEST requires at least five CPUs");
    g_startTestFresh = KernelThreadCreate("start-test-fresh", StartTestFresh, nullptr);
    if (!g_startTestFresh) KernelPanic("SCHED_START_TEST fixture allocation failed");
    g_startTestFresh->cpuAffinity = 3;
    SchedulerAddProcess(g_startTestFresh);
#endif

    SerialPrintf("SCHED: starting scheduler, %u processes ready\n",
                 SchedulerReadyCount());
    SchedulerInitTopology();
    SchedulerApplyBootFeatures();

    uint32_t cpu = ThisCpu();

    uint64_t rlf11 = SchedLockAcquire(g_readyLock);
    Process* first = PickNextLocked(cpu);
    (void)rlf11;

    if (!first) first = g_perCpu[cpu].idleProcess;

    RuntimeDispatchLocked(cpu, first);
    g_perCpu[cpu].currentProcess = first;
    PublishCpuOwner(cpu, first);
    if (g_perCpu[cpu].cpuEnv) { g_perCpu[cpu].cpuEnv->currentPid = first->pid; g_perCpu[cpu].cpuEnv->currentProcess = reinterpret_cast<uint64_t>(first); }
    
    first->state = ProcessState::Running;
    RecordReadyDispatch(first);
    __atomic_store_n(&first->runningOnCpu, (int32_t)cpu, __ATOMIC_RELEASE);
    SchedLockReleaseRaw(g_readyLock);
    __atomic_or_fetch(&first->tlbCpuMask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_or_fetch(AddressSpaceTlbMaskPtr(first), 1ULL << cpu, __ATOMIC_RELEASE);
    FaultGuardBeforeLoad(cpu, nullptr, first, false);
    SmpSetCurrentCr3(cpu, first->savedCtx.cr3);  // keep tracking in sync (see exit path)
    g_perCpu[cpu].sliceStartTick = ApicTickCount();
    GdtSetTssRsp0ForCpu(cpu, first->kernelStackTop);
    SetSyscallStack(cpu, first->kernelStackTop);

    // Publish only after CPU-local ownership, CR3 tracking and entry stacks
    // are ready. IF remains clear until the restored continuation enables it.
    __atomic_store_n(&g_schedulerRunning, true, __ATOMIC_RELEASE);
    RestoreFirstProcess(first, cpu);
}

// AP entry into the scheduler — called from SmpActivateAPs via the AP wake path.
[[noreturn]] void SchedulerStartAp()
{
    uint32_t cpu = ThisCpu();

    // Wait for BSP to set g_schedulerRunning.
    // Use hlt (woken by LAPIC timer) instead of pause to avoid starving
    // the BSP which still needs to finish boot before calling SchedulerStart.
    __asm__ volatile("sti");
    while (!__atomic_load_n(&g_schedulerRunning, __ATOMIC_ACQUIRE))
        __asm__ volatile("hlt" ::: "memory");

    // Try to pick a process from the global queue.
#ifdef BROOK_SCHED_START_TEST_HOOKS
    Process* first = nullptr;
    const uint64_t testDeadline = ApicTickCount() + 10000;
    for (;;) {
        SchedLockAcquire(g_readyLock);
        first = PickNextLocked(cpu);
        if (first || cpu < 1 || cpu > 3) break;
        SchedLockReleaseRaw(g_readyLock);
        if (ApicTickCount() >= testDeadline)
            KernelPanic("SCHED_START_TEST timed out waiting for CPU%u case", cpu);
        __asm__ volatile("sti; hlt" ::: "memory");
    }
#else
    uint64_t rlf12 = SchedLockAcquire(g_readyLock);
    Process* first = PickNextLocked(cpu);
    (void)rlf12;
#endif
    if (!first) first = g_perCpu[cpu].idleProcess;
#ifdef BROOK_SCHED_START_TEST_HOOKS
    if (cpu >= 1 && cpu <= 4) {
        g_startTestExpected[cpu] = first;
        if (cpu <= 2) g_startTestExpectedCookie[cpu] = g_startTestCookies[first->pid];
    }
#endif

    RuntimeDispatchLocked(cpu, first);
    g_perCpu[cpu].currentProcess = first;
    PublishCpuOwner(cpu, first);
    if (g_perCpu[cpu].cpuEnv) { g_perCpu[cpu].cpuEnv->currentPid = first->pid; g_perCpu[cpu].cpuEnv->currentProcess = reinterpret_cast<uint64_t>(first); }
    
    first->state = ProcessState::Running;
    RecordReadyDispatch(first);
    __atomic_store_n(&first->runningOnCpu, (int32_t)cpu, __ATOMIC_RELEASE);
    SchedLockReleaseRaw(g_readyLock);
    __atomic_or_fetch(&first->tlbCpuMask, 1ULL << cpu, __ATOMIC_RELEASE);
    __atomic_or_fetch(AddressSpaceTlbMaskPtr(first), 1ULL << cpu, __ATOMIC_RELEASE);
    FaultGuardBeforeLoad(cpu, nullptr, first, false);
    SmpSetCurrentCr3(cpu, first->savedCtx.cr3);  // keep tracking in sync (see exit path)
    g_perCpu[cpu].sliceStartTick = ApicTickCount();
    GdtSetTssRsp0ForCpu(cpu, first->kernelStackTop);
    SetSyscallStack(cpu, first->kernelStackTop);

    RestoreFirstProcess(first, cpu);
}

void SchedulerSetCpuEnv(uint32_t cpuIndex, KernelCpuEnv* env)
{
    g_perCpu[cpuIndex].cpuEnv = env;
}

void SchedulerInitApIdle(uint32_t cpuIndex)
{
    auto* idle = static_cast<Process*>(kmalloc(sizeof(Process)));
    if (!idle) KernelPanic("SCHED: OOM allocating AP%u idle process", cpuIndex);
    __builtin_memset(idle, 0, sizeof(Process));
    idle->magic = PROCESS_MAGIC;
    // Safe FPU/SSE defaults for fxrstor
    idle->fxsave.data[0] = 0x7F; idle->fxsave.data[1] = 0x03;   // FCW = 0x037F
    idle->fxsave.data[24] = 0x80; idle->fxsave.data[25] = 0x1F; // MXCSR = 0x1F80
    idle->pid = 0;
    idle->state = ProcessState::Ready;
    idle->runningOnCpu = -1;
    char name[] = "idle0";
    name[4] = static_cast<char>('0' + (cpuIndex % 10));
    __builtin_memcpy(idle->name, name, 6);
    idle->kernelStackBase = reinterpret_cast<uint64_t>(g_idleStacks[cpuIndex]);
    idle->kernelStackTop  = reinterpret_cast<uint64_t>(g_idleStacks[cpuIndex]) + sizeof(g_idleStacks[cpuIndex]);
    idle->savedCtx.rsp = idle->kernelStackTop - 8;
    idle->savedCtx.rip = reinterpret_cast<uint64_t>(&IdleLoop);
    idle->savedCtx.rflags = 0x202;
    idle->savedCtx.cr3 = VmmKernelCR3().pml4.raw();
    idle->addressSpace = AddressSpaceKernel();
    g_perCpu[cpuIndex].idleProcess = idle;
}

Process* ProcessCurrent()
{
    // Fast migration-safe path: gs:184 holds the Process* of whichever
    // thread the *current* CPU is running.  Each CPU has its own gs base
    // (set by SWAPGS at kernel entry), so this single instruction always
    // returns *our* process — even if a timer interrupt migrates us
    // between two unrelated reads of `cpu`.  Falling back through
    // ThisCpu() + g_perCpu[] was the BRO-005 root cause: ApicGetId could
    // be cached just before a migration, the loop would return a stale
    // index, and we'd hand back a pointer to whoever was now running on
    // the *previous* CPU.
    //
    // Boot path: gs base may not be set up yet, and currentProcess will
    // read 0 — fall through to the array path so very-early callers
    // (kernel init code that uses ProcessCurrent before scheduler is
    // running) still work.

    // Safety net: if GS_BASE is zero (stray SWAPGS), auto-fix from
    // KERNEL_GS_BASE before the gs-relative load at gs:184.
    {
        uint32_t lo, hi;
        __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000101u));
        uint64_t gsBase = (static_cast<uint64_t>(hi) << 32) | lo;
        if (__builtin_expect(gsBase == 0, 0))
        {
            uint32_t klo, khi;
            __asm__ volatile("rdmsr" : "=a"(klo), "=d"(khi) : "c"(0xC0000102u));
            uint64_t kgsBase = (static_cast<uint64_t>(khi) << 32) | klo;

            if (kgsBase) {
                WriteMsr(0xC0000101, kgsBase);
                WriteMsr(0xC0000102, 0);
            } else {
                return g_perCpu[ThisCpu()].currentProcess;
            }
        }
    }

    uint64_t cur;
    __asm__ volatile("movq %%gs:184, %0" : "=r"(cur));
    if (cur)
        return reinterpret_cast<Process*>(cur);
    return g_perCpu[ThisCpu()].currentProcess;
}

bool SchedulerLaunchHasLiveProcesses(uint64_t launchId)
{
    if (!launchId) return false;
    const uint64_t flags = SchedLockAcquire(g_allProcLock);
    bool found = false;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const Process* p = g_allProcesses[i];
        if (!p->isKernelThread && p->launchId == launchId && p->state != ProcessState::Terminated) {
            found = true;break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return found;
}

Process* SchedulerFindProcessReference(uint16_t pid)
{
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    Process* found = nullptr;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        if (g_allProcesses[i]->pid == pid) {
            found = g_allProcesses[i];
            ProcessRef(found);
            break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return found;
}
TaskExitState SchedulerTaskExitState(uint16_t pid, uint64_t incarnation, bool wholeGroup)
{
    TaskExitState state{false, true};
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const Process* p = g_allProcesses[i];
        if (p->pid != pid || p->incarnation != incarnation) continue;
        state.present = true;
        state.exited = p->state == ProcessState::Terminated &&
            (!wholeGroup || __atomic_load_n(&p->asLiveThreads, __ATOMIC_ACQUIRE) == 0);
        break;
    }
    SchedLockRelease(g_allProcLock, flags);
    return state;
}
static Process* FindVisibleTaskLocked(const PidNamespace* view, uint32_t tid)
{
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (ProcessVisibleTid(g_allProcesses[i], view) == tid) return g_allProcesses[i];
    return nullptr;
}

Process* SchedulerFindVisibleProcessReference(const PidNamespace* view, uint32_t tid)
{
    if (!tid) return nullptr;
    if (!view) return tid <= 0xffffu ? SchedulerFindProcessReference(tid) : nullptr;
    const auto flags = SchedLockAcquire(g_allProcLock);
    Process* found = FindVisibleTaskLocked(view, tid);
    if (found) ProcessRef(found);
    SchedLockRelease(g_allProcLock, flags);
    return found;
}

uint32_t SchedulerVisibleParentTid(const Process* process, const PidNamespace* view)
{
    if (!view) return process->parentPid;
    const auto flags = SchedLockAcquire(g_allProcLock);
    uint32_t result = 0;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const auto* parent = g_allProcesses[i];
        if (!parent->isThread && parent->pid == process->parentPid) {
            result = ProcessVisibleTgid(parent, view);
            break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return result;
}

uint32_t SchedulerTranslateProcessGroup(const Process* process, uint32_t group, bool toGlobal)
{
    const auto* view = ProcessPidView(process);
    if (!view) return group;
    const auto flags = SchedLockAcquire(g_allProcLock);
    uint32_t result = 0;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const Process* member = g_allProcesses[i];
        if (!member || member->state == ProcessState::Terminated || !ProcessVisibleTid(member, view) ||
            member->sid != process->sid) continue;
        const uint32_t visible = ProcessVisibleGroup(member, view, false);
        if (group == (toGlobal ? visible : member->pgid)) {
            result = toGlobal ? member->pgid : visible;
            break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return result;
}

static bool SameGroup(const Process* member, const Process* target)
{
    const uint64_t group = target->isThread ? target->leaderIncarnation : target->incarnation;
    return member->tgid == target->tgid &&
        (member->isThread ? member->leaderIncarnation : member->incarnation) == group;
}

bool SchedulerCanChangeUserNamespace(const Process* task, const FsContext* context)
{
    // Dead siblings can retain filesystem and address-space leases into the
    // new exec image. Check for live owners instead of counting those leases.
    const auto flags = SchedLockAcquire(g_allProcLock);
    bool exclusive = true;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const auto* peer = g_allProcesses[i];
        if (peer == task) continue;
        if (peer->state == ProcessState::Terminated &&
            __atomic_load_n(&peer->reapable, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&peer->runningOnCpu, __ATOMIC_ACQUIRE) < 0) continue;
        if (SameGroup(peer, task) || ProcessFsShares(peer, context)) {
            exclusive = false;
            break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return exclusive;
}

uint32_t SchedulerCollectVisibleSignalTargets(Process* caller, int32_t selector,
                                               Process** targets, uint32_t capacity)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    const auto* view = ProcessPidView(caller);
    const uint32_t callerGroup = ProcessVisibleGroup(caller, view, false);
    uint32_t count = 0;
    for (uint32_t i = 0; i < g_processCount && count < capacity; ++i) {
        auto* task = g_allProcesses[i];
        if (task->isKernelThread || task->isThread || !ProcessVisibleTid(task, view)) continue;
        if (selector == -1) {
            if (task->tgid == caller->tgid || ProcessVisibleTgid(task, view) == 1) continue;
        } else if (selector == 0) {
            if (ProcessVisibleGroup(task, view, false) != callerGroup ||
                (!callerGroup && task->pgid != caller->pgid)) continue;
        } else if (ProcessVisibleGroup(task, view, false) != static_cast<uint32_t>(-selector)) continue;
        if (task->state == ProcessState::Terminated) {
            // The leader can exit first. Signal one living sibling, if any,
            // instead of signaling an inert zombie or losing the group.
            const auto* leader = task;
            task = nullptr;
            for (uint32_t j = 0; j < g_processCount; ++j) {
                auto* peer = g_allProcesses[j];
                if (peer->state != ProcessState::Terminated && SameGroup(peer, leader)) {
                    task = peer;
                    break;
                }
            }
            if (!task) continue;
        }
        ProcessRef(task);
        targets[count++] = task;
    }
    SchedLockRelease(g_allProcLock, flags);
    return count;
}

int SchedulerGetProcessGroup(Process* caller, uint32_t tid, bool session)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    const auto* view = ProcessPidView(caller);
    const auto* target = tid ? FindVisibleTaskLocked(view, tid) : caller;
    const int result = target ? static_cast<int>(ProcessVisibleGroup(target, view, session)) : -3;
    SchedLockRelease(g_allProcLock, flags);
    return result;
}


int SchedulerSetProcessGroup(Process* caller, uint32_t tid, uint32_t destination)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    const auto* view = ProcessPidView(caller);
    auto* target = tid ? FindVisibleTaskLocked(view, tid) : caller;
    int result = 0;
    if (!target || (!SameGroup(caller, target) && target->parentPid != caller->tgid)) result = -3;
    else if (target->sid != caller->sid || target->sid == target->tgid) result = -1;
    else {
        const bool newGroup = !destination || destination == ProcessVisibleTgid(target, view);
        const Process* source = newGroup ? target : nullptr;
        if (!source) {
            for (uint32_t i = 0; i < g_processCount; ++i) {
                const auto* peer = g_allProcesses[i];
                if (peer->sid == target->sid && ProcessVisibleTid(peer, view) &&
                    ProcessVisibleGroup(peer, view, false) == destination) {
                    source = peer;
                    break;
                }
            }
        }
        if (!source) result = -1;
        else {
            for (uint32_t i = 0; i < g_processCount; ++i) {
                auto* peer = g_allProcesses[i];
                if (SameGroup(peer, target)) ProcessSetGroupView(peer, source, false, newGroup);
            }
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return result;
}

int SchedulerCreateSession(Process* caller)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    int result = ProcessVisibleTgid(caller, ProcessPidView(caller));
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (g_allProcesses[i]->pgid == caller->tgid) { result = -1; break; }
    if (result > 0) {
        for (uint32_t i = 0; i < g_processCount; ++i) {
            auto* peer = g_allProcesses[i];
            if (!SameGroup(peer, caller)) continue;
            ProcessSetGroupView(peer, caller, false, true);
            ProcessSetGroupView(peer, caller, true, true);
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return result;
}

int SchedulerAttachSeccomp(Process* process, SeccompFilter* filter, bool synchronize)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    auto* previous = SeccompLoad(process);
    const unsigned cost = filter->count + (previous ? previous->pathInstructions + 4 : 0);
    if (cost > SeccompMaxPathInstructions) {
        SchedLockRelease(g_allProcLock, flags);
        return -12; // ENOMEM, Linux's combined filter instruction limit
    }

    const uint64_t group = process->isThread ? process->leaderIncarnation : process->incarnation;
    auto isPeer = [&](const Process* peer) {
        return peer != process && !peer->isKernelThread && peer->state != ProcessState::Terminated &&
            peer->tgid == process->tgid && (peer->isThread ? peer->leaderIncarnation : peer->incarnation) == group;
    };

    if (synchronize) {
        for (uint32_t i = 0; i < g_processCount; ++i) {
            const auto* peer = g_allProcesses[i];
            if (!isPeer(peer)) continue;
            const auto* installed = SeccompLoad(peer);
            if (!installed) continue;
            auto* ancestor = previous;
            while (ancestor && ancestor != installed) ancestor = ancestor->previous;
            if (!ancestor) {
                const int conflictingTid = ProcessVisibleTid(peer, ProcessPidView(process));
                SchedLockRelease(g_allProcLock, flags);
                return conflictingTid;
            }
        }
    }

    filter->pathInstructions = cost;
    filter->previous = previous;
    SeccompRetain(previous);
    const bool inheritNoNewPrivs = ProcessGetNoNewPrivs(process);
    auto publish = [&](Process* peer) {
        // The replaced head is now pinned as an ancestor of the new stack.
        // This is also why dropping it here never reclaims under the lock.
        if (inheritNoNewPrivs) ProcessSetNoNewPrivs(peer);
        SeccompRetain(filter);
        auto* replaced = __atomic_exchange_n(&peer->seccompFilter, filter, __ATOMIC_ACQ_REL);
        SeccompRelease(replaced);
    };
    publish(process);
    if (synchronize) {
        for (uint32_t i = 0; i < g_processCount; ++i) {
            auto* peer = g_allProcesses[i];
            if (isPeer(peer)) publish(peer);
        }
    }

    SchedLockRelease(g_allProcLock, flags);
    return 0;
}

bool SchedulerThreadGroupGone(uint16_t tgid,uint64_t incarnation)
{
    if(!tgid || !incarnation)return false;
    const auto flags=SchedLockAcquire(g_allProcLock);bool gone=true;
    for(uint32_t i=0;i<g_processCount;++i){const auto* p=g_allProcesses[i];
        if(p && (p->tgid?p->tgid:p->pid)==tgid && (p->isThread?p->leaderIncarnation:p->incarnation)==incarnation){gone=false;break;}}
    SchedLockRelease(g_allProcLock,flags);return gone;
}
#ifdef BROOK_REGISTER_TEST_HOOKS
bool SchedulerTestTargetApic(Process* actor,uint16_t pid,uint8_t* apic)
{
    const auto flags=SchedLockAcquire(g_allProcLock);bool found=false;
    const uint64_t identity=actor->isThread?actor->leaderIncarnation:actor->incarnation;
    for(uint32_t i=0;i<g_processCount;++i) {
        auto* peer=g_allProcesses[i];if(peer->pid!=pid)continue;
        const uint64_t group=peer->isThread?peer->leaderIncarnation:peer->incarnation;
        const int32_t cpu=__atomic_load_n(&peer->runningOnCpu,__ATOMIC_ACQUIRE);
        const CpuInfo* ci=cpu>=0 && static_cast<uint32_t>(cpu)<SmpGetCpuCount()?SmpGetCpu(cpu):nullptr;
        if(peer->tgid==actor->tgid && group==identity && ci && ci->online &&
           static_cast<uint32_t>(cpu)!=SmpCurrentCpuIndex()) {*apic=ci->apicId;found=true;}
        break;
    }
    SchedLockRelease(g_allProcLock,flags);return found;
}
#endif

AddressSpaceState* SchedulerReferenceProcessAddressSpace(uint16_t pid, uint64_t incarnation, bool* exists)
{
    AddressSpaceState* space = nullptr;
    *exists = false;
    const auto flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const auto* process = g_allProcesses[i];
        if (process->pid != pid || process->incarnation != incarnation) continue;
        *exists = true;
        if (process->state != ProcessState::Terminated && process->addressSpace && !process->addressSpace->kernel) {
            space = process->addressSpace;
            AddressSpaceRef(space);
        }
        break;
    }
    SchedLockRelease(g_allProcLock, flags);
    return space;
}

void SchedulerReplaceProcessAddressSpace(Process* process, AddressSpaceState* replacement)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    process->addressSpace = replacement;
    SchedLockRelease(g_allProcLock, flags);
}

uint32_t SchedulerVisitProcesses(bool (*visit)(Process*, void*), void* context)
{
    const auto flags = SchedLockAcquire(g_allProcLock);
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (g_allProcesses[i] && visit(g_allProcesses[i], context)) ++accepted;
    SchedLockRelease(g_allProcLock, flags);
    return accepted;
}

Process* ProcessFindByPid(uint16_t pid)
{
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    Process* result = nullptr;
    for (uint32_t i = 0; i < g_processCount; i++)
    {
        if (g_allProcesses[i]->pid == pid)
        {
            result = g_allProcesses[i];
            break;
        }
    }
    SchedLockRelease(g_allProcLock, alf);
    return result;
}

bool SchedulerTimerTargetIncarnation(Process* owner, int32_t tid, uint16_t* globalTid, uint64_t* incarnation)
{
    bool found = false;
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i) {
        Process* p = g_allProcesses[i];
        if (tid > 0 && ProcessVisibleTid(p, ProcessPidView(owner)) == static_cast<uint32_t>(tid) &&
            p->tgid == owner->tgid &&
            p->state != ProcessState::Terminated &&
            (p->isThread ? p->leaderIncarnation : p->incarnation) ==
            (owner->isThread ? owner->leaderIncarnation : owner->incarnation)) {
            *globalTid = p->pid;
            *incarnation = p->incarnation;
            found = true;
            break;
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return found;
}

int ProcessSendSignalToGroup(uint16_t pgid, int signum)
{
    // References protect the unlocked delivery phase. Keep IF clear while
    // they are owned by this stack, and deliver to self only after releasing
    // every hold: SIGSTOP may yield and SIGKILL never resumes this caller.
    Process* targets[MAX_PROCESSES];
    uint32_t count = 0;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    Process* self = SchedulerCurrentProcess();
    bool signalSelf = false;
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; i++)
    {
        Process* p = g_allProcesses[i];
        if (p->pgid == pgid && p->state != ProcessState::Terminated)
        {
            if (count < MAX_PROCESSES) {
                ProcessRef(p);
                targets[count++] = p;
            }
        }
    }
    SchedLockRelease(g_allProcLock, alf);

    for (uint32_t i = 0; i < count; i++) {
        if (targets[i] == self) signalSelf = true;
        else ProcessSendSignal(targets[i], signum, nullptr, self);
        ReleaseSchedulerReference(targets[i], false);
    }
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    SerialPrintf("SIGNAL: SendToGroup pgid=%u sig=%d -> %u procs\n", pgid, signum, count);
    if (signalSelf) ProcessSendSignal(self, signum, nullptr, self);
    return static_cast<int>(count);
}

static uint16_t AllocatePid(bool user,uint64_t tag=0)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    uint16_t pid=g_processIds.Allocate(user,tag);
    SchedLockRelease(g_pidLock,flags);
    return pid; // Exhaustion is an allocation failure, never a kernel panic.
}
TaskIdStats SchedulerTaskIdStats()
{
    const uint64_t flags = SchedLockAcquire(g_pidLock);
    const auto stats = g_processIds.Stats();
    SchedLockRelease(g_pidLock, flags);
    return stats;
}

uint16_t SchedulerAllocPid() { return AllocatePid(false); }
uint16_t SchedulerAllocUserPid() { return AllocatePid(true); }
uint16_t SchedulerAllocDebugUserPid(uint64_t tag) { return AllocatePid(true,tag); }
bool SchedulerRegisterDebugJobBudget(uint64_t tag,uint32_t limit)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    bool ok=g_processIds.RegisterJob(tag,limit);
    SchedLockRelease(g_pidLock,flags);return ok;
}
bool SchedulerForgetDebugJobBudget(uint64_t tag)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    bool ok=g_processIds.ForgetJob(tag);
    SchedLockRelease(g_pidLock,flags);return ok;
}
bool SchedulerDebugJobBudgetSnapshot(uint64_t tag,DebugJobBudgetSnapshot& out)
{
    ProcessIdPool<MAX_PROCESSES>::BudgetSnapshot snapshot{};
    uint64_t flags=SchedLockAcquire(g_pidLock);
    bool ok=g_processIds.JobSnapshot(tag,snapshot);
    SchedLockRelease(g_pidLock,flags);
    if(ok)out={snapshot.limit,snapshot.reserved,snapshot.peak,snapshot.denied};
    return ok;
}

uint32_t SchedulerAvailableTaskSlots(const Process* caller)
{
    const uint64_t flags = SchedLockAcquire(g_pidLock);
    uint32_t free = g_processIds.Available();
    ProcessIdPool<MAX_PROCESSES>::BudgetSnapshot job{};
    if (caller->debugJobId && g_processIds.JobSnapshot(caller->debugJobId, job) && job.limit) {
        const uint32_t jobFree = job.reserved < job.limit ? job.limit - job.reserved : 0;
        if (free > jobFree) free = jobFree;
    }
    SchedLockRelease(g_pidLock, flags);
    return free;
}

uint32_t SchedulerSetUserBirthClosed(bool closed)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    uint32_t pending=g_processIds.SetUserClosed(closed);
    SchedLockRelease(g_pidLock,flags);return pending;
}
void SchedulerUserBirthStatus(bool* closed,uint32_t* pending)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    *closed=g_processIds.UserClosed();*pending=g_processIds.Pending();
    SchedLockRelease(g_pidLock,flags);
}
void SchedulerFreePid(uint16_t pid)
{
    uint64_t flags=SchedLockAcquire(g_pidLock);
    g_processIds.Release(pid);
    SchedLockRelease(g_pidLock,flags);
}

static bool RequestFatalSignalImpl(Process*,int,AddressSpaceState*,uint64_t);
void NvDrmGroupExiting(uint16_t tgid, uint64_t group, bool fatal);   // nv_drm.cpp, ISR-safe
static int QueueCoreDumpLocked(const Process*,int);
static Process* CoreGroupLeaderLocked(const Process*);
#include "scheduler_oom.inc"
#include "scheduler_fatal.inc"

// Mark all threads in a thread group (same tgid) as terminated so they are
// reaped without running.  Called by sys_exit_group before the calling thread
// calls SchedulerExitCurrentProcess.  Threads that are currently running on
// another CPU will be caught by the scheduler at the next timer tick.
// Forced exits (remote SIGKILL, a sibling's fatal fault, OOM) never run
// SchedulerExitCurrentProcess, so without this their descriptors survived
// until the parent reaped them. The cleanup worker calls this for each victim
// once it is off-CPU; the last one finds the whole generation terminated and
// quiesced and releases the shared table. Its robust-exit hold keeps the
// victim, and through asLiveThreads its leader, from being reaped meanwhile.
void SchedulerReleaseDeadGroupFiles(Process* member)
{
    if (!member || member->isKernelThread) return;
    const uint16_t tgid = member->tgid;
    const uint64_t generation = member->isThread ? member->leaderIncarnation : member->incarnation;
    Process* leader = nullptr;
    bool quiesced = true;
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount && quiesced; ++i) {
        Process* p = g_allProcesses[i];
        if (!p || p->tgid != tgid) continue;
        if ((p->isThread ? p->leaderIncarnation : p->incarnation) != generation) continue;
        if (p->state != ProcessState::Terminated ||
            __atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE) >= 0)
            quiesced = false;
        else if (!p->isThread)
            leader = p;
    }
    SchedLockRelease(g_allProcLock, alf);
    if (quiesced && leader && leader->fds) ProcessCloseAllFds(leader);
}

void SchedulerKillThreadGroup(uint16_t tgid, Process* caller, int exitStatus,
                              int terminationSignal, bool reimage)
{
    Process* executing = SchedulerCurrentProcess();
    // Snapshot references and cleanup work must survive cancellation too.
    if (executing) SchedulerKernelRegionEnter(executing);
    Process* targets[MAX_PROCESSES];
    uint32_t count = 0;

    uint64_t alf = SchedLockAcquire(g_allProcLock);
    if(caller && caller->tgid==tgid && terminationSignal && CoreAutoSignal(terminationSignal))
        (void)QueueCoreDumpLocked(caller,terminationSignal);
    // BRO-173: latch the whole group as exiting BEFORE snapshotting members,
    // under g_allProcLock — the same lock ProcessCreateThread/SchedulerAddProcess
    // take to publish a new thread.  This serializes group-exit vs thread birth:
    // a clone that wins the lock first is in our snapshot (and gets killed); a
    // clone that loses sees the latch and is refused.  Mark every current member
    // (leaders look themselves up by pid==tgid) so the check is robust even if
    // the leader pointer is stale.
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (p && p->tgid == tgid)
            __atomic_store_n(&p->tgidExiting, true, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (p && p != caller && p != executing && p->tgid == tgid
            && (p->state != ProcessState::Terminated ||
                (terminationSignal && p->pid == tgid)))
        {
            if (count < MAX_PROCESSES) {
                // BRO-173: claim teardown ownership while still holding
                // g_allProcLock.  The reaper removes a Process from
                // g_allProcesses (under this same lock) strictly before
                // freeing it, so a target we select+flag here cannot be freed
                // until we release — and once flagged, no other path will mark
                // it reapable, so our raw `targets[]` pointers stay valid
                // through the unlocked Phase 2 below.
                // BRO-173/175: take a liveness reference (instead of the old
                // groupKillOwned flag) while still holding g_allProcLock, so
                // the reaper cannot free this target until our unlocked Phase 2
                // drops the ref.  The reaper removes a Process from
                // g_allProcesses under this same lock strictly before freeing,
                // so a target we ref here cannot already be mid-free.
                ProcessRef(p);
                targets[count++] = p;
            }
        }
    }
    SchedLockRelease(g_allProcLock, alf);

    // GPU contexts: the render files this group last submitted on stop holding other
    // clients' fences hostage while its threads wind down (nv_drm_core.h Abandon).
    if (!reimage)
        NvDrmGroupExiting(tgid, caller && caller->tgid == tgid
                              ? (caller->isThread ? caller->leaderIncarnation : caller->incarnation) : 0,
                          terminationSignal != 0);

    // The group-exit latch prevents concurrent timer creation from surviving
    // this cancellation, even while the leader remains an unreaped zombie.
    PosixTimersCleanup(caller, true);

    // Phase 1: mark every sibling Terminated so the remote timer tick will
    // deschedule it.  We deliberately DO NOT touch each thread's kernel-lock
    // state here: the thread may still be running on another CPU and could be
    // mid-KRwLock{Read,Write}Lock, racing KRwLockCleanupOnExit's lock-free
    // reads of heldWriteLock/blockedOnRwLock (BRO-157).  Cleanup is deferred to
    // phase 2, after each thread is confirmed quiesced.
    //
    // Publish order matters: set waitStatus first, then store state with
    // release semantics so a remote CPU that observes Terminated also observes
    // the matching waitStatus.  state is a single aligned byte (atomic on x86);
    // the release store adds the compiler/memory barrier the plain store lacked.
    for (uint32_t i = 0; i < count; ++i)
    {
        Process* p = targets[i];
        SchedulerMarkTerminated(p, terminationSignal ? (terminationSignal & 0x7f)
                                                     : ((exitStatus & 0xff) << 8));
        if (terminationSignal && p->pid == tgid) {
            // A leader can exit via raw SYS_exit while peers keep the process
            // alive. A later fatal worker fault must replace that provisional
            // normal exit status. The snapshot reference protects the leader;
            // this worker's AS ownership still prevents parent reaping. Keep
            // an already-published fatal signal (first fatal result wins).
            // Check after terminal publication so a concurrent normal exit
            // cannot slip between this check and SchedulerMarkTerminated.
            uint64_t flags = SchedLockAcquire(g_readyLock);
            if (p->state == ProcessState::Terminated && !(p->waitStatus & 0x7f))
                p->waitStatus = terminationSignal & 0x7f;
            SchedLockRelease(g_readyLock, flags);
        }
        DbgPrintf("SCHED: exit_group killing thread pid=%u tgid=%u\n",
                  p->pid, p->tgid);
    }

    // Phase 2: wait for each sibling to stop executing, THEN clean up its
    // kernel-lock state and mark it reapable.
    //
    // The quiesce wait is required so the caller (leader) doesn't proceed to
    // ProcessDestroy and free the shared page table / mapping backings while a sibling
    // is still running on those shared resources.  Performing the rwlock
    // cleanup only after runningOnCpu < 0 also closes the BRO-157 race: the
    // thread is now parked at a stable point, so its heldWriteLock /
    // blockedOnRwLock fields are no longer being mutated concurrently and
    // KRwLockCleanupOnExit can read them safely.
    //
    // The timer tick handler checks for Terminated state and will deschedule
    // the thread even from kernel mode.  We use a lightweight pause loop with
    // sti to let timer interrupts fire on our CPU (so the scheduler can
    // deschedule targets on other CPUs).  Avoid SchedulerYield() here — it
    // hammers g_readyLock and can cause massive contention.
    for (uint32_t i = 0; i < count; ++i)
    {
        Process* p = targets[i];
        uint32_t attempts = 0;
        constexpr uint32_t MAX_ATTEMPTS = 10000000; // ~10s
        bool quiesced = true;
        while (__atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE) >= 0 ||
               p->state != ProcessState::Terminated)
        {
            // Ensure interrupts are enabled so timer ticks can fire
            // and deschedule the Terminated thread on its CPU.
            __asm__ volatile("sti; pause; pause; pause; pause" ::: "memory");

            if (++attempts >= MAX_ATTEMPTS)
            {
                int cpu = __atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE);
                SerialPrintf("SCHED: exit_group timeout waiting for pid=%u "
                             "(cpu=%d), retaining pending thread\n",
                             p->pid, cpu);
                // A protected operation may still be unwinding rather than
                // executing on a CPU. Capture its cancellation/lock state so
                // this diagnostic distinguishes that from a stranded task.
                // Never print while holding the scheduler ready lock.
                uint64_t diagnosticFlags = SchedLockAcquire(g_readyLock);
                unsigned state = static_cast<unsigned>(p->state);
                uint32_t depth = __atomic_load_n(&p->kernelRegionDepth, __ATOMIC_RELAXED);
                bool protectedOperation = __atomic_load_n(&p->kernelOperationProtected, __ATOMIC_RELAXED);
                bool pending = p->terminalPending;
                bool interruptible = p->interruptibleWait;
                uint32_t queued = p->inReadyQueue;
                KRwLock* blocked = p->blockedOnRwLock;
                KRwLock* reader = p->heldReadLock;
                KRwLock* writer = p->heldWriteLock;
                SchedLockRelease(g_readyLock, diagnosticFlags);
                SerialPrintf("SCHED: pending exit pid=%u incarnation=%llu tgid=%u "
                             "state=%u queued=%u region=%u protected=%u "
                             "pending=%u interruptible=%u rw_wait=%p "
                             "rw_read=%p rw_write=%p\n",
                             p->pid, p->incarnation, p->tgid, state, queued, depth,
                             unsigned(protectedOperation), unsigned(pending),
                             unsigned(interruptible), blocked, reader, writer);
                quiesced = false;
                break;
            }
        }

        // A pending filesystem operation still owns its queue/lock references.
        // Timeout is diagnostic, never permission to release live filesystem state.
        if (quiesced) {
            KRwLockCleanupOnExit(p);
            __atomic_store_n(&p->reapable, true, __ATOMIC_RELEASE);
        }

        // BRO-173/175: drop the teardown reference taken in the snapshot.  Once
        // this falls to 0 (and the thread is Terminated, reapable, off-CPU) the
        // reaper is free to destroy it.  Our raw `targets[]` pointer must not be
        // dereferenced after this point. If this is the last scheduler hold,
        // notify after the drop so a parent's WNOHANG check can now reap it.
        ReleaseSchedulerReference(p, false);
    }
    if (executing) SchedulerKernelRegionLeave(executing);
}



static void ReleaseThreadAddressSpaceLocked(Process* thread)
{
    // The count keeps the leader alive until this transition. Serialize its
    // final decrement with waitpid's scan, and never dereference the leader
    // after releasing this lock: another CPU may immediately reap it.
    Process* leader = nullptr;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        if (g_allProcesses[i] == thread->threadLeader) {
            leader = g_allProcesses[i];
            break;
        }
    }
    bool magicOk = leader && leader->magic == PROCESS_MAGIC;
    bool incarnOk = magicOk && leader->incarnation == thread->leaderIncarnation;
    if (incarnOk) {
        int32_t after = __atomic_sub_fetch(&leader->asLiveThreads, 1, __ATOMIC_ACQ_REL);
        SchedulerRecordAsLive(leader, thread->pid, leader->pid,
                              leader->incarnation, thread->leaderIncarnation,
                              after, 1 /* dec applied */);
        if (after < 0) {
            __atomic_store_n(&leader->asLiveThreads, 0, __ATOMIC_RELEASE);
            after = 0;
        }
        if (after == 0 && leader->state == ProcessState::Terminated)
            PosixTimersCleanup(leader, true);
        if (after == 0 && __atomic_load_n(&leader->reapable, __ATOMIC_ACQUIRE)) {
            // An earlier SIGCHLD may already have been consumed while waitpid
            // refused the leader because this thread still held its AS. Event
            // loops need another notification when that waitability gate opens.
            NotifyExitedParentLocked(leader);
        }
    } else {
        SchedulerRecordAsLive(leader, thread->pid, magicOk ? leader->pid : 0,
                              magicOk ? leader->incarnation : 0,
                              thread->leaderIncarnation, -1, magicOk ? 2 : 3);
    }
}
void SchedulerReleaseThreadAddressSpace(Process* thread)
{
    uint64_t flags=SchedLockAcquire(g_allProcLock);
    ReleaseThreadAddressSpaceLocked(thread);
    SchedLockRelease(g_allProcLock,flags);
}

#include "scheduler_exec_identity.inc"

int SchedulerWaitChild(Process* caller, int selector, uint32_t id,
                       uint32_t options, ChildWaitSnapshot* result)
{
    // The detached Process must not be abandoned if a remote fatal signal
    // arrives during destruction. It covers cleanup completion, but ends before
    // the syscall's ordinary wait for a child state change.
    SchedulerKernelRegionEnter(caller);
    Process* consumed = nullptr;
    int outcome = -10; // ECHILD
    uint64_t rlf = SchedLockAcquire(g_readyLock);
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i) {
        Process* p = g_allProcesses[i];
        if (p->isThread || p->parentPid != caller->tgid) continue;
        const uint32_t visiblePid = ProcessVisibleTid(p, ProcessPidView(caller));
        if (!visiblePid || (selector == 1 && visiblePid != id) ||
            (selector == 2 && ProcessVisibleGroup(p, ProcessPidView(caller), false) != id) ||
            (selector == 3 && p->pgid != caller->pgid)) continue;
        outcome = 0; // A matching child exists, even if not yet waitable.
        int code = 0, status = 0;
        bool exiting = p->state == ProcessState::Terminated;
        if (exiting && (options & 4) && !PidNamespaceInitAwaitingDrain(p) &&
            __atomic_load_n(&p->reapable, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE) == -1 &&
            __atomic_load_n(&p->refCount, __ATOMIC_ACQUIRE) == 0 &&
            __atomic_load_n(&p->asLiveThreads, __ATOMIC_ACQUIRE) == 0) {
            status = p->waitStatus;
            code = (status & 0x7f) ? ((status & 0x80) ? 3 : 2) : 1;
        } else if (!exiting && (options & 2) && p->state == ProcessState::Stopped && !p->stopReported) {
            status = (static_cast<int>(p->stopSignal) << 8) | 0x7f;
            code = 5;
        } else if (!exiting && (options & 8) && p->continuedPending) {
            status = 0xffff;
            code = 6;
        }
        if (!code) continue;
        *result = {static_cast<int32_t>(visiblePid), status, code, p->uid, p->userTicks, p->sysTicks, p->incarnation};
        if (!(options & 0x01000000)) { // WNOWAIT observes without consuming.
            if (exiting) {
                g_allProcesses[i] = g_allProcesses[--g_processCount];
                consumed = p;
            } else if (code == 5) p->stopReported = true;
            else p->continuedPending = false;
        }
        outcome = 1;
        break;
    }
    SchedLockRelease(g_allProcLock, alf);
    SchedLockRelease(g_readyLock, rlf);
    if (consumed) {
        __atomic_fetch_add(&g_reapedUserTicks, consumed->userTicks, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_reapedSysTicks, consumed->sysTicks, __ATOMIC_RELAXED);
        ProcessDestroyAndWait(consumed);
    }
    SchedulerKernelRegionLeave(caller);
    // Drop the operation latch before the syscall can enter a blocking wait.
    if (SchedulerKernelOperationBoundary()) {
        SchedulerYield();
        __builtin_unreachable();
    }
    return outcome;
}

DebugJobSnapshot SchedulerDebugJobSnapshot(uint64_t job, uint16_t leaderPid,
                                          uint64_t leaderIncarnation)
{
    DebugJobSnapshot result{};
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i=0;i<g_processCount;++i) {
        const auto* p=g_allProcesses[i];
        if (!job || p->debugJobId!=job) continue;
        if (p->pid==leaderPid && p->incarnation==leaderIncarnation) {
            result.leaderPresent=true;
            result.leaderExited=p->state==ProcessState::Terminated;
        }
        if (p->state!=ProcessState::Terminated) {
            ++result.liveTasks;
            if (p->pgid==leaderPid) ++result.originalGroupTasks;
        }
    }
    SchedLockRelease(g_allProcLock, alf);
    return result;
}

void SchedulerDumpChildState(uint16_t parentPid, uint16_t targetPid)
{
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; i++)
    {
        Process* p = g_allProcesses[i];
        if (p->pid == targetPid || p->parentPid == parentPid)
        {
            SerialPrintf("WAIT4-DIAG: pid=%u ppid=%u state=%d reapable=%d "
                         "isThread=%d tgid=%u name='%s'\n",
                         p->pid, p->parentPid, (int)p->state,
                         __atomic_load_n(&p->reapable, __ATOMIC_ACQUIRE),
                         p->isThread, p->tgid, p->name);
        }
    }
    SchedLockRelease(g_allProcLock, alf);
}

Process* SchedulerFindProcessByBaseName(const char* basename)
{
    if (!basename || !*basename) return nullptr;
    uint64_t alf = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p || p->state == ProcessState::Terminated) continue;
        // proc->name is the binary basename optionally followed by "_NN".
        // Match the prefix up to and excluding the spawn-index suffix.
        const char* a = p->name;
        const char* b = basename;
        while (*a && *b && *a == *b) { ++a; ++b; }
        if (*b == '\0' && (*a == '\0' || *a == '_'))
        {
            SchedLockRelease(g_allProcLock, alf);
            return p;
        }
    }
    SchedLockRelease(g_allProcLock, alf);
    return nullptr;
}

// BRO-176 diagnostic: NON-DESTRUCTIVE hang dump (Ctrl+F12). Walks every process
// — INCLUDING Terminated/zombie ones the panic path skips — and prints the
// reap-gate fields so a fork+exit reap-stall (live=1, system otherwise alive)
// can be diagnosed without killing the instance. Lock-free serial output
// (SerialPutChar polls the UART, takes no lock) and a best-effort lock-free read
// of g_allProcesses, so it is safe to fire from the keyboard IRQ even while the
// reaper/waitpid path is stuck. Can be triggered repeatedly. TEMPORARY.
static void HangPuts(const char* s) { if (s) while (*s) SerialPutChar(*s++); }
static void HangHex(uint64_t v)
{
    SerialPutChar('0'); SerialPutChar('x');
    for (int sh = 60; sh >= 0; sh -= 4)
    { int n = (int)((v >> sh) & 0xF); SerialPutChar((char)(n < 10 ? '0' + n : 'a' + n - 10)); }
}
static void HangDec(int64_t v)
{
    if (v < 0) { SerialPutChar('-'); v = -v; }
    char buf[20]; int i = 0;
    if (v == 0) buf[i++] = '0';
    while (v) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i) SerialPutChar(buf[--i]);
}

extern "C" void FutexDumpWaiters();  // BRO-196 diag (syscall.cpp)

extern "C" void SchedulerDumpHang()
{
    HangPuts("\n==================== BRO176 HANG DUMP (Ctrl+F12) ====================\n");
    // Per-CPU current process + saved RIP — reveals where each CPU is parked or
    // spinning (the QR panic only shows the one CPU that took the keyboard IRQ).
    uint32_t cpuCount = SmpGetCpuCount();
    if (cpuCount > SCHED_MAX_CPUS) cpuCount = SCHED_MAX_CPUS;
    HangPuts("--- per-CPU current process ---\n");
    for (uint32_t c = 0; c < cpuCount; ++c)
    {
        Process* cur = g_perCpu[c].currentProcess;
        Process* idle = g_perCpu[c].idleProcess;
        Process* req = g_perCpu[c].pendingRequeue;
        Process* ret = g_perCpu[c].pendingRetire;
        HangPuts("  CPU"); HangDec((int)c); HangPuts(": ");
        if (!cur) { HangPuts("<null>"); }
        else if (cur == idle) { HangPuts("idle"); }
        else if (cur->magic != PROCESS_MAGIC) { HangPuts("cur=CORRUPT "); HangHex((uint64_t)cur); }
        else {
            HangPuts("pid="); HangDec(cur->pid);
            HangPuts(" state="); HangDec((int)cur->state);
            HangPuts(" rip="); HangHex(cur->savedCtx.rip);
            HangPuts(" '"); for (int j = 0; j < 20 && cur->name[j]; ++j) SerialPutChar(cur->name[j]); HangPuts("'");
        }
        if (req) { HangPuts(" pendingRequeue="); HangHex((uint64_t)req); }
        if (ret) { HangPuts(" pendingRetire="); HangHex((uint64_t)ret); }
        HangPuts("\n");
    }
    HangPuts("processCount="); HangDec((int64_t)g_processCount); HangPuts("\n");
    // Best-effort, NO lock (the reaper may hold g_allProcLock while stuck).
    uint32_t n = g_processCount;
    if (n > MAX_PROCESSES) n = MAX_PROCESSES;
    for (uint32_t i = 0; i < n; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p) continue;
        bool magicOk = (p->magic == PROCESS_MAGIC);
        HangPuts("  [");
        HangDec((int64_t)i); HangPuts("] proc="); HangHex((uint64_t)p);
        HangPuts(magicOk ? " magic=OK" : " magic=BAD");
        if (!magicOk) { HangPuts(" (skipped — corrupt)\n"); continue; }
        HangPuts(" pid="); HangDec(p->pid);
        HangPuts(" tgid="); HangDec(p->tgid);
        HangPuts(" state="); HangDec((int)p->state);
        HangPuts(" isThread="); HangDec(p->isThread ? 1 : 0);
        HangPuts(" isKthread="); HangDec(p->isKernelThread ? 1 : 0);
        HangPuts(" asLiveThreads="); HangDec(__atomic_load_n(&p->asLiveThreads, __ATOMIC_RELAXED));
        HangPuts(" refCount="); HangDec(__atomic_load_n(&p->refCount, __ATOMIC_RELAXED));
        HangPuts(" reapable="); HangDec(p->reapable ? 1 : 0);
        HangPuts(" runCpu="); HangDec(__atomic_load_n(&p->runningOnCpu, __ATOMIC_RELAXED));
        HangPuts(" incarn="); HangDec((int64_t)p->incarnation);
        HangPuts(" rip="); HangHex(p->savedCtx.rip);
        HangPuts(" syscall="); HangDec((int64_t)p->currentSyscallNum);
        HangPuts(" pendWake="); HangDec((int64_t)__atomic_load_n(&p->pendingWakeup, __ATOMIC_RELAXED));
        HangPuts(" grantWake="); HangDec((int64_t)__atomic_load_n(&p->syncGrantWakeup, __ATOMIC_RELAXED));
        if (p->blockedOnRwLock) { HangPuts(" rwlock="); HangHex((uint64_t)p->blockedOnRwLock); }
        if (p->wakeupTick) { HangPuts(" wakeupTick="); HangDec((int64_t)p->wakeupTick); }
        HangPuts(" name='"); 
        for (int j = 0; j < 24 && p->name[j]; ++j) SerialPutChar(p->name[j]);
        HangPuts("'");
        // For a thread, show the leader's gate so we can see a stuck reap.
        if (p->isThread && p->threadLeader && p->threadLeader->magic == PROCESS_MAGIC)
        {
            HangPuts(" leaderPid="); HangDec(p->threadLeader->pid);
            HangPuts(" leaderAsLive="); HangDec(__atomic_load_n(&p->threadLeader->asLiveThreads, __ATOMIC_RELAXED));
            HangPuts(" leaderIncMatch=");
            HangDec(p->threadLeader->incarnation == p->leaderIncarnation ? 1 : 0);
        }
        HangPuts("\n");
        // BRO-176: a Terminated leader stuck with asLiveThreads>0 is the reap-stall
        // fingerprint — dump its full inc/dec history to name the unmatched op.
        if (!p->isThread && p->state == ProcessState::Terminated &&
            __atomic_load_n(&p->asLiveThreads, __ATOMIC_RELAXED) > 0)
        {
            HangPuts("    ^^ STUCK LEADER (Terminated, asLiveThreads>0) — inc/dec history:\n");
            DumpAsLiveHistory(p);
        }
    }
    HangPuts("STATE legend: 0=Ready 1=Running 2=Blocked 3=Stopped 4=Terminated\n");
    FutexDumpWaiters();
    Ext2DumpLockState();
    FatFsDumpLockState();
    HangPuts("now="); HangDec((int64_t)ApicTickCount()); HangPuts("\n");
    HangPuts("==================== END HANG DUMP ====================\n\n");
}

static uint16_t SnapshotTgid(const Process* p) { return p->tgid ? p->tgid : p->pid; }
static uint64_t SnapshotGroup(const Process* p)
{ return p->isThread ? p->leaderIncarnation : p->incarnation; }

// Registry lock protects generation membership and the address-space pin.
static const Process* FindCoreTaskLocked(uint16_t pid)
{
    for(uint32_t i=0;i<g_processCount;++i){
        const auto* p=g_allProcesses[i];
        if(p && p->pid==pid && p->state!=ProcessState::Terminated && p->addressSpace && !p->addressSpace->kernel)
            return p;
    }
    return nullptr;
}

static Process* CoreGroupLeaderLocked(const Process* target)
{
    const uint16_t group=SnapshotTgid(target);
    const uint64_t generation=SnapshotGroup(target);
    for(uint32_t i=0;i<g_processCount;++i){
        auto* p=g_allProcesses[i];
        if(p && p->pid==group && SnapshotGroup(p)==generation)return p;
    }
    return nullptr;
}

static AddressSpaceState* CaptureCoreLocked(const Process* target,const Process* leader,
                                             CoreThreadNote* notes,uint32_t capacity,
                                             CoreProcessNote& info,CoreDumpResult& result,int signal)
{
    auto* space=target->addressSpace;
    const uint16_t group=SnapshotTgid(target);
    const uint64_t generation=SnapshotGroup(target);
    if(!leader)leader=target;
    const auto add=[&](const Process* p,int currentSignal){
        if(result.threads>=capacity)return;
        auto& note=notes[result.threads++];
        note={};note.pid=p->pid;note.ppid=p->parentPid;note.pgrp=p->pgid;note.sid=p->sid;
        note.signal[0]=currentSignal;note.currentSignal=static_cast<int16_t>(currentSignal);
        if(!CoreDumpReadRegisters(p,space->identity,note.registers))++result.missingRegisters;
    };
    add(target,signal);
    for(uint32_t i=0;i<g_processCount && result.threads<capacity;++i){
        const auto* p=g_allProcesses[i];
        if(!p || p==target || p->state==ProcessState::Terminated || SnapshotTgid(p)!=group ||
           SnapshotGroup(p)!=generation || p->addressSpace!=space)continue;
        add(p,0);
    }
    info.stateName='R';info.uid=leader->uid;info.gid=leader->gid;
    info.pid=group;info.ppid=leader->parentPid;info.pgrp=leader->pgid;info.sid=leader->sid;
    for(uint32_t i=0;i+1<sizeof(info.name) && leader->name[i];++i)info.name[i]=leader->name[i];
    for(uint32_t i=0;i+1<sizeof(result.executable) && leader->exePath[i];++i)result.executable[i]=leader->exePath[i];
    AddressSpaceRef(space);
    return space;
}

AddressSpaceState* SchedulerCoreDumpThreads(uint16_t pid,CoreThreadNote* notes,uint32_t capacity,
                                             CoreProcessNote& info,CoreDumpResult& result,uint64_t incarnation,
                                             uint64_t* capturedIncarnation)
{
    const auto lock=SchedLockAcquire(g_allProcLock);
    const auto* target=FindCoreTaskLocked(pid);
    const bool matches=target && (!incarnation || target->incarnation==incarnation);
    auto* space=matches?CaptureCoreLocked(target,CoreGroupLeaderLocked(target),notes,capacity,info,result,0):nullptr;
    if (capturedIncarnation) *capturedIncarnation = space ? target->incarnation : 0;
    SchedLockRelease(g_allProcLock,lock);
    return space;
}

static int QueueCoreDumpLocked(const Process* target,int signal)
{
    if(!target || target->isKernelThread || !target->addressSpace || target->addressSpace->kernel ||
       target->state==ProcessState::Terminated || target->tgidExiting)return -3;
    const auto* leader=CoreGroupLeaderLocked(target);
    if(!leader)leader=target;
    CoreAutoJob* job=CoreAutoClaim(target,leader,signal);
    if(!job)return -11;
    auto& snapshot=job->snapshot;
    snapshot.space=CaptureCoreLocked(target,leader,snapshot.threads,snapshot.capacity,snapshot.info,
                                     snapshot.result,signal);
    CoreAutoCommit(job);
    return 0;
}

int SchedulerCoreAutoQueue(uint16_t pid)
{
    const auto lock=SchedLockAcquire(g_allProcLock);
    const int result=QueueCoreDumpLocked(FindCoreTaskLocked(pid),0);
    SchedLockRelease(g_allProcLock,lock);
    return result;
}

int SchedulerCoreResourceLimit(Process* caller,uint32_t pid,const CoreResourceLimits* replace,
                               CoreResourceLimits& previous,bool privileged,uint32_t resource)
{
    const auto lock=SchedLockAcquire(g_allProcLock);
    const Process* target = !pid ? caller : nullptr;
    const auto* view = ProcessPidView(caller);
    if (pid) {
        for (uint32_t i = 0; i < g_processCount; ++i) {
            const Process* candidate = g_allProcesses[i];
            if (candidate && !candidate->isKernelThread && ProcessVisibleTid(candidate, view) == pid) {
                target = candidate;
                break;
            }
        }
    }
    Process* leader=target?CoreGroupLeaderLocked(target):nullptr;
    int result=-3;
    if(leader){
        const bool sameGroup=SnapshotTgid(caller)==SnapshotTgid(target) && SnapshotGroup(caller)==SnapshotGroup(target);
        if(!sameGroup && !privileged)result=-1;
        else {
            CoreResourceLimits& slot = resource == RlimitNofile ? leader->nofileLimits :
                resource == RlimitNice ? leader->niceLimits :
                resource == RlimitRtPriority ? leader->rtPriorityLimits : leader->coreLimits;
            previous=slot;
            result=0;
            if(replace){
                result=ResourceLimitAdmit(resource,previous,*replace,privileged);
                if(!result)slot=*replace;
            }
        }
    }
    SchedLockRelease(g_allProcLock,lock);
    return result;
}

static constexpr int AffinityNoTask = -3, AffinityDenied = -1, AffinityInvalid = -22;

static bool AffinityTargetLiveLocked(const Process* target)
{
    return target && !target->isKernelThread && target->pid < SCHED_MAX_PIDS &&
           g_pidToProcess[target->pid] == target && target->state != ProcessState::Terminated;
}

int SchedulerGetTaskAffinity(Process* target, uint64_t& mask)
{
    const auto flags = SchedLockAcquire(g_readyLock);
    const bool live = AffinityTargetLiveLocked(target);
    if (live) mask = ProcessAllowedCpus(target) & OnlineCpuMask();
    SchedLockRelease(g_readyLock, flags);
    return live ? 0 : AffinityNoTask;
}

int SchedulerSetTaskAffinity(Process* caller, Process* target, uint64_t requested)
{
    if (!caller || !target) return AffinityNoTask;
    const auto callerIds = ProcessReadIds(caller, false);
    const auto targetIds = ProcessReadIds(target, false);
    bool authorized = callerIds.effective == targetIds.real ||
                      callerIds.effective == targetIds.effective;
    if (!authorized) {
        auto* ns = ProcessUserNamespaceAcquire(target);
        authorized = ProcessCapable(caller, ns, CapSysNice);
        UserNamespaceRelease(ns);
    }

    const auto flags = SchedLockAcquire(g_readyLock);
    if (!AffinityTargetLiveLocked(target)) {
        SchedLockRelease(g_readyLock, flags);
        return AffinityNoTask;
    }
    if (!authorized) {
        SchedLockRelease(g_readyLock, flags);
        return AffinityDenied;
    }
    const auto online = OnlineCpuMask();
    const auto pin = __atomic_load_n(&target->cpuAffinity, __ATOMIC_RELAXED);
    const auto allowed = requested & online & SchedulerTaskCpuMask(pin, 0);
    if (!allowed) {
        SchedLockRelease(g_readyLock, flags);
        return AffinityInvalid;
    }
    __atomic_store_n(&target->userCpuMask, allowed == online ? 0 : allowed, __ATOMIC_RELEASE);
    const auto running = __atomic_load_n(&target->runningOnCpu, __ATOMIC_ACQUIRE);
    // Stopped can already be published while the old CPU still owns the
    // context. Kick that CPU as well so the timer can retire the owner.
    const bool reschedule = running >= 0 &&
                            !(allowed & SchedulerCpuBit(uint32_t(running)));
    const bool ready = target->state == ProcessState::Ready;
    const auto hint = SchedulerWakeHint(target);
    SchedLockRelease(g_readyLock, flags);

    // Publication orders against new ready-lock dispatch claims. A remote
    // owner already inside the kernel can finish its operation; preemptible
    // user execution takes the IPI. A self-set migrates at syscall return.
    if (reschedule && caller != target) SendKick(uint32_t(running));
    if (ready) KickIdleCpu(hint);
    return 0;
}

int SchedulerSetUserPolicy(Process* caller, Process* target, UserSchedConfig requested,
                           UserSchedChange change, bool keepPolicy, bool keepParams)
{
    if (!caller || !target || target->isKernelThread) return -3;
    const bool capable = ProcessCapable(caller, nullptr, CapSysNice);
    const auto callerIds = ProcessReadIds(caller, false);
    const auto targetIds = ProcessReadIds(target, false);
    bool owner = callerIds.effective == targetIds.real ||
                 callerIds.effective == targetIds.effective;
    // A delegated namespace capability may authorize acting on another
    // owner for setpriority, but cannot exceed the target's nice limit.
    if (!owner && !capable && change == UserSchedChange::Nice) {
        auto* ns = ProcessUserNamespaceAcquire(target);
        owner = ProcessCapable(caller, ns, CapSysNice);
        UserNamespaceRelease(ns);
    }
    const auto flags = SchedLockAcquire(g_readyLock);
    if (target->pid >= SCHED_MAX_PIDS || g_pidToProcess[target->pid] != target ||
        target->state == ProcessState::Terminated) {
        SchedLockRelease(g_readyLock, flags);
        return -3;
    }

    const auto allFlags = SchedLockAcquire(g_allProcLock);
    const auto* leader = CoreGroupLeaderLocked(target);
    const uint64_t niceLimit = leader ? leader->niceLimits.soft : 0;
    const uint64_t rtLimit = leader ? leader->rtPriorityLimits.soft : 0;
    SchedLockRelease(g_allProcLock, allFlags);
    const auto old = SchedulerGetUserPolicy(target);
    if (change == UserSchedChange::Nice) {
        const auto nice = requested.nice;
        requested = old;
        requested.nice = nice;
    } else if (change == UserSchedChange::Param) {
        const auto priority = requested.priority;
        requested = old;
        requested.priority = priority;
    } else if (change == UserSchedChange::Policy) {
        requested.nice = old.nice;
    } else {
        if (keepPolicy) requested.policy = old.policy;
        if (keepParams) {
            requested.priority = old.priority;
            requested.nice = old.nice;
        }
    }

    // sched_attr's nice is a fair-policy field. An RT reservation must
    // not allow unprivileged callers to bank a raise for demotion later.
    if (change != UserSchedChange::Nice && UserSchedRealtime(requested.policy))
        requested.nice = old.nice;
    const int result = change == UserSchedChange::Nice ?
        UserSchedAdmitNice(old.nice, requested.nice, owner, capable, niceLimit) :
        UserSchedAdmitPolicy(old, requested, owner, capable, niceLimit, rtLimit);
    bool changed = false;
    if (!result && UserSchedPack(requested) != UserSchedPack(old)) {
        const auto cpu = __atomic_load_n(&target->runningOnCpu, __ATOMIC_ACQUIRE);
        if (cpu >= 0 && uint32_t(cpu) < SCHED_MAX_CPUS && g_perCpu[cpu].currentProcess == target)
            RuntimeChargeLocked(cpu, RuntimeNow(cpu));
        if (UserShaped(old) != UserShaped(requested)) {
            if (UserShaped(requested)) ++g_userShapedCount;
            else --g_userShapedCount;
        }
        if (requested.priority != old.priority || requested.policy != old.policy ||
            (!UserSchedRealtime(old.policy) && requested.nice != old.nice)) {
            target->userSchedService = 0;
            if (target->userSchedVruntime < g_userFairFloor)
                target->userSchedVruntime = g_userFairFloor;
            // Lowering an RT priority puts the task at the head of its
            // new priority; raising it or changing policy takes the tail.
            if (UserSchedRealtime(old.policy) && UserSchedRealtime(requested.policy) &&
                requested.priority < old.priority)
                target->userSchedOrder = UserQueueOrderLocked(true);
            else if (requested.priority != old.priority || requested.policy != old.policy)
                target->userSchedOrder = UserQueueOrderLocked(false);
        }
        __atomic_store_n(&target->userSchedWord, UserSchedPack(requested), __ATOMIC_RELEASE);
        changed = true;
    }
    SchedLockRelease(g_readyLock, flags);
    if (changed) FutexRefreshTaskPriority(target);
    return result;
}

int SchedulerUserPriority(Process* caller, uint32_t which, uint32_t who, bool set, int8_t nice)
{
    constexpr unsigned ProcessTarget = 0, GroupTarget = 1, UserTarget = 2;
    if (!caller) return -3;
    if (which > UserTarget) return -22;
    const auto* view = ProcessPidView(caller);
    if (which == ProcessTarget) {
        auto* target = who ? SchedulerFindVisibleProcessReference(view, who) : caller;
        if (!target || target->isKernelThread || target->state == ProcessState::Terminated) {
            if (who && target) ProcessUnref(target);
            return -3;
        }
        const int result = set ? SchedulerSetUserPolicy(caller, target, {0, 0, nice, false},
                                                        UserSchedChange::Nice) :
            20 - SchedulerGetUserPolicy(target).nice;
        if (who) ProcessUnref(target);
        return result;
    }
    const auto targetId = which == UserTarget ?
        (who ? ProcessResolveId(caller, false, who) : ProcessReadIds(caller, false).real) :
        (who ? SchedulerTranslateProcessGroup(caller, who, true) : caller->pgid);
    if (targetId == UserIdInvalid || (which == GroupTarget && !targetId)) return -3;

    // Snapshot eligible identities with references. Setting priorities takes
    // the ready lock and can propagate PI, so never apply under the registry.
    auto** tasks = static_cast<Process**>(kmalloc(sizeof(Process*) * SCHED_MAX_PIDS));
    if (!tasks) return -12;
    unsigned count = 0;
    const auto flags = SchedLockAcquire(g_allProcLock);
    for (unsigned i = 0; i < g_processCount; ++i) {
        auto* task = g_allProcesses[i];
        if (!task || task->isKernelThread || task->state == ProcessState::Terminated ||
            !ProcessVisibleTid(task, view)) continue;
        if (which == GroupTarget ? task->pgid != targetId :
            __atomic_load_n(&task->uid, __ATOMIC_RELAXED) != targetId) continue;
        ProcessRef(task);
        tasks[count++] = task;
    }
    SchedLockRelease(g_allProcLock, flags);
    int result = -3;
    for (unsigned i = 0; i < count; ++i) {
        auto* task = tasks[i];
        if (set) {
            const int changed = SchedulerSetUserPolicy(caller, task, {0, 0, nice, false}, UserSchedChange::Nice);
            if (changed < 0 || result == -3) result = changed;
        } else {
            const int priority = 20 - SchedulerGetUserPolicy(task).nice;
            if (priority > result) result = priority;
        }
        ProcessUnref(task);
    }
    kfree(tasks);
    return result;
}

static uint32_t CountTasksLocked(uint16_t tgid, uint64_t generation)
{
    uint32_t count = 0;
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        const Process* p = g_allProcesses[i];
        if (p && SnapshotTgid(p) == tgid && SnapshotGroup(p) == generation &&
            p->state != ProcessState::Terminated) ++count;
    }
    return count;
}

static void FillProcessSnapshot(const Process* p, ProcessSnapshot* out,
                                const PidNamespace* view = nullptr)
{
    *out = {};
    const auto config = SchedulerGetUserPolicy(p);
    out->nice = config.nice;
    out->schedulingPolicy = config.policy;
    out->realtimePriority = config.priority;
    out->uid=p->uid;out->euid=p->euid;out->gid=p->gid;out->egid=p->egid;out->suid=p->suid;out->sgid=p->sgid;
    out->pid = p->pid; out->parentPid = p->parentPid;
    if (!view) out->namespaceTids[out->namespaceTidCount++] = p->pid;
    bool visible = !view;
    for (unsigned depth = 0; depth < p->pidNamespaceIds.count; ++depth) {
        const auto& entry = p->pidNamespaceIds.entries[depth];
        if (entry.ns == view) visible = true;
        if (visible) out->namespaceTids[out->namespaceTidCount++] = entry.tid;
    }
    out->tgid = SnapshotTgid(p); out->incarnation = p->incarnation;
    out->groupIncarnation = SnapshotGroup(p);
    out->threadCount = CountTasksLocked(out->tgid, out->groupIncarnation);
    out->pgid = p->pgid; out->sid = p->sid; out->state = p->state;
    out->runningOnCpu = p->runningOnCpu;
    out->stackBase = p->stackBase; out->stackTop = p->stackTop;
    out->programBreak = p->addressSpace->programBreak;
    out->userTicks = p->userTicks; out->sysTicks = p->sysTicks;
    uint32_t j = 0;
    for (; j + 1 < sizeof(out->name) && p->name[j]; ++j) out->name[j] = p->name[j];
    j = 0;
    for (; j + 1 < sizeof(out->exePath) && p->exePath[j]; ++j) out->exePath[j] = p->exePath[j];
    ProcessFsReadDisplay(p,out->cwd,sizeof(out->cwd));
    out->kernelThread = p->isKernelThread;
    out->blockedOnRwLock = p->blockedOnRwLock != nullptr;
    out->noNewPrivs = ProcessGetNoNewPrivs(p);
    {   // Limits are stored on the thread-group leader.
        const Process* limitOwner = p->isThread && p->threadLeader ? p->threadLeader : p;
        out->nofileSoft = __atomic_load_n(&limitOwner->nofileLimits.soft, __ATOMIC_RELAXED);
        out->nofileHard = __atomic_load_n(&limitOwner->nofileLimits.hard, __ATOMIC_RELAXED);
    }
    out->seccompFiltered = SeccompLoad(p) != nullptr;
    out->syscallNr = p->currentSyscallNum;
    out->syscallArgs[0] = p->syscallUserRdi; out->syscallArgs[1] = p->syscallUserRsi;
    out->syscallArgs[2] = p->syscallUserRdx; out->syscallArgs[3] = p->syscallUserR10;
    out->syscallArgs[4] = p->syscallUserR8;  out->syscallArgs[5] = p->syscallUserR9;
    out->syscallSp = p->syscallUserRsp; out->syscallPc = p->syscallUserRip;
    out->syscallEntryMs = __atomic_load_n(&p->syscallEntryMs, __ATOMIC_RELAXED);
    for (uint32_t k = 0; k + 1 < sizeof(out->comm); ++k) out->comm[k] = p->comm[k];
    out->blockedSinceMs = __atomic_load_n(&p->blockedSinceMs, __ATOMIC_RELAXED);
    out->wakeupTick = p->wakeupTick;
    for (uint32_t i = 0; i < ProcWaitSiteDepth; ++i) out->blockSites[i] = p->blockSites[i];
}

uint32_t SchedulerSnapshotProcesses(ProcessSnapshot* out, uint32_t maxCount)
{
    uint32_t count = 0;
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount && count < maxCount; ++i)
        if (g_allProcesses[i]) FillProcessSnapshot(g_allProcesses[i], &out[count++]);
    SchedLockRelease(g_allProcLock, flags);
    return count;
}

uint32_t SchedulerSnapshotDebugTasks(DebugTaskSnapshot* out,uint32_t capacity,
                                    uint32_t* total,uint64_t* beginTick,uint64_t* endTick)
{
    *beginTick=ApicTickCount();uint32_t count=0;*total=0;
    uint64_t flags=SchedLockAcquire(g_allProcLock);
    for(uint32_t i=0;i<g_processCount;++i) {
        const auto* p=g_allProcesses[i];if(!p)continue;++*total;
        if(count>=capacity)continue;auto& r=out[count++];r={};
        r.pid=p->pid;r.parentPid=p->parentPid;r.tgid=SnapshotTgid(p);
        r.incarnation=p->incarnation;r.groupIncarnation=SnapshotGroup(p);r.launchId=p->launchId;
        r.uid=p->uid;r.euid=p->euid;r.gid=p->gid;r.egid=p->egid;r.suid=p->suid;r.sgid=p->sgid;r.kernel=p->isKernelThread;
        r.systemService=!p->isKernelThread && p->lifecycleRole==ProcessLifecycleRole::Service;
        r.runningOnCpu=p->runningOnCpu;r.state=p->state;r.userTicks=p->userTicks;r.sysTicks=p->sysTicks;
        for(unsigned j=0;j+1<sizeof(r.name)&&p->name[j];++j)r.name[j]=p->name[j];
    }
    SchedLockRelease(g_allProcLock,flags);*endTick=ApicTickCount();return count;
}

bool SchedulerSnapshotProcView(const PidNamespace* view, uint32_t tid, uint32_t minTid,
                               uint16_t tgid, uint64_t group, bool leadersOnly,
                               ProcessSnapshot* out)
{
    const uint64_t flags = SchedLockAcquire(g_allProcLock);
    const Process* selected = nullptr;
    uint32_t lowest = 0;
    for (uint32_t i = 0; i < g_processCount; ++i) {
        const Process* p = g_allProcesses[i];
        if (!p || (leadersOnly && p->isThread)) continue;
        if (tgid && (SnapshotTgid(p) != tgid || SnapshotGroup(p) != group ||
                     p->state == ProcessState::Terminated)) continue;
        const uint32_t visible = ProcessVisibleTid(p, view);
        if (!visible || visible < minTid || (tid && tid != visible)) continue;
        if (!selected || visible < lowest) {
            selected = p;
            lowest = visible;
        }
    }
    if (selected) {
        FillProcessSnapshot(selected, out, view);
        out->viewTid = lowest;
        out->viewTgid = ProcessVisibleTgid(selected, view);
        out->viewGroup = ProcessVisibleGroup(selected, view, false);
        out->viewSession = ProcessVisibleGroup(selected, view, true);
        for (uint32_t i = 0; i < g_processCount; ++i) {
            const Process* parent = g_allProcesses[i];
            if (parent && !parent->isThread && parent->pid == selected->parentPid) {
                out->viewParent = ProcessVisibleTgid(parent, view);
                break;
            }
        }
    }
    SchedLockRelease(g_allProcLock, flags);
    return selected != nullptr;
}

bool SchedulerSnapshotProcess(uint16_t pid, ProcessSnapshot* out)
{
    bool found = false;
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
        if (g_allProcesses[i] && g_allProcesses[i]->pid == pid)
        { FillProcessSnapshot(g_allProcesses[i], out); found = true; break; }
    SchedLockRelease(g_allProcLock, flags);
    return found;
}

bool SchedulerSnapshotTask(uint16_t tgid, uint64_t generation,
                           uint16_t tid, uint32_t minTid, ProcessSnapshot* out)
{
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    Process* selected = nullptr;
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p || SnapshotTgid(p) != tgid || SnapshotGroup(p) != generation ||
            p->state == ProcessState::Terminated || p->pid < minTid ||
            (tid && p->pid != tid)) continue;
        if (!selected || p->pid < selected->pid) selected = p;
    }
    if (selected) FillProcessSnapshot(selected, out);
    SchedLockRelease(g_allProcLock, flags);
    return selected != nullptr;
}

uint32_t SchedulerCountTasks(uint16_t tgid, uint64_t generation)
{
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    uint32_t count = CountTasksLocked(tgid, generation);
    SchedLockRelease(g_allProcLock, flags);
    return count;
}

uint64_t SchedulerGetTotalForks() { return g_totalForks; }

void SchedulerGetReapedTicks(uint64_t& userTicks, uint64_t& sysTicks)
{
    userTicks = g_reapedUserTicks;
    sysTicks = g_reapedSysTicks;
}

#include "scheduler_proc_stats.inc"

void SchedulerGetProcessCounts(uint32_t& total, uint32_t& running)
{
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    total = 0;
    running = 0;
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p) continue;
        ++total;
        if (p->state == ProcessState::Ready || p->state == ProcessState::Running)
            ++running;
    }
    SchedLockRelease(g_allProcLock, flags);
}

void SchedulerGetLoadAvg(uint32_t& avg1, uint32_t& avg5, uint32_t& avg15)
{
    avg1 = g_loadAvg1;
    avg5 = g_loadAvg5;
    avg15 = g_loadAvg15;
}

void SchedulerGetCpuTicks(uint32_t cpuIndex, uint64_t& busyTicks, uint64_t& idleTicks)
{
    if (cpuIndex < SCHED_MAX_CPUS)
    {
        busyTicks = g_perCpu[cpuIndex].busyTicks;
        idleTicks = g_perCpu[cpuIndex].idleTicks;
    }
    else
    {
        busyTicks = 0;
        idleTicks = 0;
    }
}

// Stall watchdog: a scheduler lock with a ticket outstanding is held (or being handed over).
void SchedulerLockBusy(bool* readyLock,bool* allProcLock)
{
    auto busy=[](const SchedLock& l){return __atomic_load_n(&l.next,__ATOMIC_RELAXED)!=__atomic_load_n(&l.serving,__ATOMIC_RELAXED);};
    *readyLock=busy(g_readyLock);*allProcLock=busy(g_allProcLock);
}

Process* SchedulerGetCpuProcess(uint32_t cpuIndex)
{
    if (cpuIndex < SCHED_MAX_CPUS)
        return g_perCpu[cpuIndex].currentProcess;
    return nullptr;
}

// syscall_unix_socket.cpp: bytes queued in each direction of an AF_UNIX socket.
void UnixSocketQueuedBytes(const void* socket, uint32_t* rx, uint32_t* tx);
// The caller holds the fd lock, which keeps the slot and its socket alive.
static void FdQueuedBytes(const FdEntry& fde, uint32_t* rx, uint32_t* tx)
{
    *rx = *tx = ~0u;
    if (fde.type == FdType::UnixSocket && fde.handle) UnixSocketQueuedBytes(fde.handle, rx, tx);
}
#include "scheduler_fd_snapshot.inc"

bool SchedulerRegisterPolicy(const SchedOps* ops)
{
    // Pin the table before dereferencing it, then its name and callback owners
    // before publishing any pointer. Pins are permanent: inactive policies are
    // still registered and can be selected later. A failed registration may
    // conservatively retain its provider until reboot.
    const uintptr_t table = reinterpret_cast<uintptr_t>(ops);
    if (!ModuleRetainAddresses(&table, 1)) {
        SerialPuts("SCHED: register — provider not resident or unloading\n");
        return false;
    }
    if (!SchedOpsUsable(ops))
    {
        SerialPuts("SCHED: register — incomplete or oversized policy\n");
        return false;
    }
    const uintptr_t dependencies[] = {
        reinterpret_cast<uintptr_t>(ops->name),
        reinterpret_cast<uintptr_t>(ops->Init), reinterpret_cast<uintptr_t>(ops->InitProcess),
        reinterpret_cast<uintptr_t>(ops->Enqueue), reinterpret_cast<uintptr_t>(ops->PickNext),
        reinterpret_cast<uintptr_t>(ops->Remove), reinterpret_cast<uintptr_t>(ops->TimesliceExpired),
        reinterpret_cast<uintptr_t>(ops->VoluntaryYield), reinterpret_cast<uintptr_t>(ops->Tick),
        reinterpret_cast<uintptr_t>(ops->Timeslice), reinterpret_cast<uintptr_t>(ops->ReadyCount),
        reinterpret_cast<uintptr_t>(ops->AccountService),
        reinterpret_cast<uintptr_t>(ops->SetRunnable),
        reinterpret_cast<uintptr_t>(ops->ShouldPreempt),
        reinterpret_cast<uintptr_t>(ops->DebugDump ? ops->DebugDump : nullptr),
    };
    const uint32_t count = sizeof(dependencies) / sizeof(dependencies[0]) - (ops->DebugDump ? 0 : 1);
    if (!ModuleRetainAddresses(dependencies, count)) {
        SerialPuts("SCHED: register — callback provider not resident or unloading\n");
        return false;
    }
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    // Check for duplicate
    for (uint32_t i = 0; i < g_registeredPolicyCount; ++i)
    {
        if (g_registeredPolicies[i] == ops) {
            SchedLockRelease(g_readyLock, flags);
            return true; // already registered
        }
        // Compare names
        const char* a = g_registeredPolicies[i]->name;
        const char* b = ops->name;
        bool same = true;
        for (uint32_t j = 0; a[j] || b[j]; ++j)
        {
            if (a[j] != b[j]) { same = false; break; }
        }
        if (same)
        {
            // Replacing a name could orphan an active table and its module
            // lifetime. Registration is idempotent only for the same pointer.
            SerialPrintf("SCHED: policy name '%s' already registered\n", ops->name);
            SchedLockRelease(g_readyLock, flags);
            return false;
        }
    }
    if (g_registeredPolicyCount >= MAX_SCHED_POLICIES)
    {
        SerialPrintf("SCHED: policy registry full, cannot register '%s'\n", ops->name);
        SchedLockRelease(g_readyLock, flags);
        return false;
    }
    g_registeredPolicies[g_registeredPolicyCount++] = ops;
    SerialPrintf("SCHED: registered policy '%s' (state=%lu bytes)\n",
                 ops->name, ops->stateSize);
    SchedLockRelease(g_readyLock, flags);
    return true;
}

static bool StrEq(const char* a, const char* b)
{
    while (*a && *b) { if (*a++ != *b++) return false; }
    return *a == *b;
}

bool SchedulerSwitchPolicy(const char* name)
{
    if (!name) return false;
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    const SchedOps* newOps = nullptr;
    for (uint32_t i = 0; i < g_registeredPolicyCount; ++i)
    {
        if (StrEq(g_registeredPolicies[i]->name, name))
        {
            newOps = g_registeredPolicies[i];
            break;
        }
    }
    if (!newOps)
    {
        SerialPrintf("SCHED: policy '%s' not registered\n", name);
        SchedLockRelease(g_readyLock, flags);
        return false;
    }
    if (newOps == g_schedOps)
    {
        SerialPrintf("SCHED: already using '%s'\n", name);
        SchedLockRelease(g_readyLock, flags);
        return true;
    }
    if (newOps->stateSize > sizeof(g_schedStateStorage))
    {
        SerialPrintf("SCHED: policy '%s' state %lu > storage %lu\n",
                     name, newOps->stateSize, sizeof(g_schedStateStorage));
        SchedLockRelease(g_readyLock, flags);
        return false;
    }

    const SchedOps* oldOps = g_schedOps;
    SerialPrintf("SCHED: switching '%s' → '%s'\n", oldOps->name, newOps->name);

    // Charge the caller's final old-policy interval. Other CPUs begin the new
    // policy at their next local accounting boundary; hot-switch tests establish
    // safety, not a simultaneous cross-CPU fairness epoch. Performance cohorts
    // use fresh boots and settle before their measured workload starts.
    RuntimeChargeLocked(ThisCpu(), RuntimeNow(ThisCpu()));
    // Initialize new policy state
    __builtin_memset(g_schedStateStorage, 0, sizeof(g_schedStateStorage));
    g_schedOps = newOps;
    // Do not mix episodes spanning different policies in one report.
    g_readyLatency.Reset();
    newOps->Init(g_schedState);
    __builtin_memset(g_userReady, 0, sizeof(g_userReady));
    g_policyLedgerBaseNs = g_runtime.Diagnostics().chargedNs;

    // Re-register all active processes and enqueue ready ones
    uint64_t allFlags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p) continue;
        if (SchedRestoreProcess(newOps, g_schedState, p->pid, p->schedPriority,
                                p->state == ProcessState::Terminated,
                                p->state == ProcessState::Ready,
                                __atomic_load_n(&p->runningOnCpu, __ATOMIC_ACQUIRE),
                                p->state == ProcessState::Running)) {
            UserReadyMark(p);
                SchedRunQueue(p);
            RecordReadyEnqueue(p);
        }
    }
    SchedLockRelease(g_allProcLock, allFlags);

    SerialPrintf("SCHED: now using '%s' (%u ready)\n",
                 newOps->name, newOps->ReadyCount(g_schedState));
    SchedLockRelease(g_readyLock, flags);
    return true;
}

const char* SchedulerPolicyName()
{
    const uint64_t flags = SchedLockAcquire(g_readyLock);
    const char* name = g_schedOps ? g_schedOps->name : "none";
    SchedLockRelease(g_readyLock, flags);
    return name;
}

// Panic-safe process enumeration — no locks, assumes all other CPUs halted.
uint32_t PanicGetProcessCount()
{
    return g_processCount;
}

Process* PanicGetProcess(uint32_t index)
{
    if (index >= g_processCount) return nullptr;
    return g_allProcesses[index];
}

void SchedulerDumpThreadStates()
{
    static const char* stateNames[] = {
        "READY", "RUNNING", "BLOCKED", "ZOMBIE", "STOPPED", "SLEEPING"
    };
    SerialPrintf("\n=== THREAD STATE DUMP ===\n");
    uint64_t flags = SchedLockAcquire(g_allProcLock);
    for (uint32_t i = 0; i < g_processCount; ++i)
    {
        Process* p = g_allProcesses[i];
        if (!p) continue;
        const char* st = "?";
        int si = static_cast<int>(p->state);
        if (si >= 0 && si <= 5) st = stateNames[si];
        SerialPrintf("  pid=%u tgid=%u '%s' state=%s cpu=%d syscall=%lu wakeup=%lu\n",
                     p->pid, p->tgid, p->name, st,
                     p->runningOnCpu, p->currentSyscallNum, p->wakeupTick);
    }
    SerialPrintf("  now=%lu\n", ApicTickCount());
    Ext2DumpLockState();
    FatFsDumpLockState();
    SerialPrintf("=========================\n\n");
    SchedLockRelease(g_allProcLock, flags);
}

} // namespace brook
