#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <vector>
#include "../../kernel/src/scheduler_proc_stats.h"
#include "../../kernel/src/signal_restart.h"
#include "../../kernel/src/signal_defaults.h"
namespace brook {
enum class ProcessState{Running,Ready,Blocked,Stopped,Terminated};
constexpr uint64_t PROCESS_MAGIC=0x12345;
struct PidNamespace { const PidNamespace* parent; };
struct Process{const PidNamespace* view=nullptr;bool pidNamespaceInit=false;uint64_t magic=PROCESS_MAGIC;uint16_t pid=1,tgid=1;ProcessState state=ProcessState::Running;bool wakeAfterSwitch=false;bool waitingForBlockIo=false;bool interruptibleWait=false,terminalPending=false,resumePending=false,continuedPending=false,stopReported=false;int runningOnCpu=-1;uint32_t pendingWakeup=0,syncGrantWakeup=0;uint64_t sigPending=0,sigMask=0,wakeupTick=0,incarnation=1;unsigned depth=0;};
struct SchedLock{};static SchedLock g_readyLock,g_allProcLock;static std::mutex ready,allProc;
static std::function<void()> afterReadyRelease;
static std::vector<int>* lockTrace = nullptr;
static bool irq=true;static unsigned removes=0,voluntary=0,yields=0;
static ProcessState stateAtYield=ProcessState::Running;
static uint64_t timerPending=0;static std::function<void(Process*)> hook;
static struct {Process* currentProcess=nullptr;} g_perCpu[1];
static unsigned ThisCpu(){return 0;}
static uint64_t SchedLockAcquire(SchedLock& lock){
    (&lock==&g_readyLock?ready:allProc).lock();
    if(lockTrace)lockTrace->push_back(&lock==&g_readyLock?1:2);
    return 0;
}
static void SchedLockRelease(SchedLock& lock,uint64_t){
    if(lockTrace)lockTrace->push_back(&lock==&g_readyLock?-1:-2);
    (&lock==&g_readyLock?ready:allProc).unlock();
    if(&lock==&g_readyLock && afterReadyRelease){auto call=afterReadyRelease;afterReadyRelease={};call();}
}
static uint64_t BlockHostSaveIrq(){bool old=irq;irq=false;return old?0x200:0;}
static void BlockHostRestoreIrq(uint64_t f){if(f&0x200)irq=true;}
static void BlockHostBeforeReadyLock(Process* p){if(hook)hook(p);}
[[noreturn]] static void KernelPanic(const char*,...){throw std::runtime_error("panic");}
static void ReadyQueueRemoveLocked(Process*){++removes;}
static void SchedTrace(Process*,unsigned){}
enum{STR_BLOCK_SKIP,STR_BLOCK,STR_UNBLOCK_DEFER_RR,STR_UNBLOCK_DEFER_CPU,STR_READY_UNBLOCK};
static void YieldPolicy(void*,uint16_t){++voluntary;}
static struct{void(*VoluntaryYield)(void*,uint16_t)=YieldPolicy;} ops;
static auto* g_schedOps=&ops;static void* g_schedState=nullptr;
static void SchedulerYield(){stateAtYield=g_perCpu[0].currentProcess->state;++yields;g_perCpu[0].currentProcess->state=ProcessState::Running;}
static void SchedulerKernelRegionEnter(Process* p){++p->depth;}
static void SchedulerKernelRegionLeave(Process* p){--p->depth;}
[[maybe_unused]] static uint64_t PosixTimerPending(Process*){return timerPending;}
static bool SchedulerArmHighresBlockLocked(Process* p, uint64_t, uint64_t fallbackTick) {
    p->wakeupTick = fallbackTick;
    return true;
}
static void SchedulerCancelHighresBlockLocked(Process*) {}
#define BROOK_SCHED_BLOCK_HOST_TEST
uint64_t ProcessPendingSignals(Process* p){return p->sigPending;}
#include "../../kernel/src/scheduler_block.inc"
static unsigned inserts=0,notifications=0,kicks=0,queued=0;
static void ReadyQueueInsertLocked(Process*){++inserts;}
static void NotifyParentGroupLocked(Process*){++notifications;}
struct WakeHint{};static WakeHint SchedulerWakeHint(Process*){return {};}
static void KickIdleCpu(WakeHint){++kicks;}
static uint64_t ApicTickCount(){return 1;}
static struct {bool Watching(uint16_t,uint64_t){return false;}void Deadline(uint16_t,uint64_t,uint64_t,uint64_t){}} g_readyLatency;
#include "../../kernel/src/scheduler_unblock.inc"
static constexpr uint32_t SCHED_MAX_CPUS=4;
static uint64_t switchGeneration[SCHED_MAX_CPUS]={0,1,24,7};
static uint32_t SmpGetCpuCount() { return SCHED_MAX_CPUS; }
static uint64_t SchedulerContextSwitchGeneration(unsigned cpu) { return switchGeneration[cpu]; }
static Process* g_allProcesses[8];
static uint32_t g_processCount=0;
#include "../../kernel/src/scheduler_proc_stats.inc"
struct SignalInfo{int32_t si_code=0;};
struct KernelSigaction{uint64_t handler=0;};
static KernelSigaction action;
static KernelSigaction ReadSignalAction(uint16_t,int){return action;}
static void QueueSignal(Process* p,int sig,const SignalInfo*){++queued;__atomic_or_fetch(&p->sigPending,uint64_t(1)<<(sig-1),__ATOMIC_RELEASE);}
static void DbgPrintf(const char*,...){}
static constexpr int SIGKILL=9,SIGSTOP=19;
static unsigned fatalSignals = 0;
static void SchedulerRequestFatalSignal(Process*,int){++fatalSignals;}
static unsigned abortLogs=0;
static int32_t abortCode=0;
static void QueueDefaultAbortLog(Process*,int32_t code){++abortLogs;abortCode=code;}
static bool ProcessPidIsNamespaceInit(const Process* proc) { return proc->pidNamespaceInit; }
static const PidNamespace* ProcessPidView(const Process* proc) { return proc->view; }
static bool PidNamespaceContains(const PidNamespace* ancestor, const PidNamespace* view) {
    if (!ancestor) return true;
    for (; view; view = view->parent) if (ancestor == view) return true;
    return false;
}
int ProcessSendSignal(Process*, int, const SignalInfo*, const Process* sender=nullptr);
static void SchedulerStop(Process* p,int){p->state=ProcessState::Stopped;}
#include "../../kernel/src/process_signal_send.inc"
}
static unsigned failures=0;
#define CHECK(x) do{if(!(x)){std::fprintf(stderr,"signal wait line %d: %s\n",__LINE__,#x);++failures;}}while(0)
static void ProcStatsTransitions() {
    using namespace brook;
    Process idle, running, readyTask, generic, io, stopped, dead;
    idle.pid=0;
    generic.state=readyTask.state=ProcessState::Ready;
    stopped.state=ProcessState::Stopped;
    dead.state=ProcessState::Terminated;
    stopped.waitingForBlockIo=dead.waitingForBlockIo=true;
    g_perCpu[0].currentProcess=&running;
    g_processCount=0;
    for(Process* task:{&idle,&running,&readyTask,&generic,&io,&stopped,&dead})
        g_allProcesses[g_processCount++]=task;
    auto snapshot=[] {
        std::vector<int> events;
        lockTrace=&events;
        const auto result=SchedulerReadProcStats();
        lockTrace=nullptr;
        CHECK(events==std::vector<int>({1,2,-2,-1}));
        return result;
    };
    auto stats=snapshot();
    CHECK(stats.contextSwitches==29 && stats.runnable==4 && stats.ioBlocked==0);
    switchGeneration[1]=2;
    SchedulerBlock(&generic);
    io.pendingWakeup=1;
    SchedulerBlockIo(&io); // completion won before admission
    CHECK(io.state==ProcessState::Running && !io.waitingForBlockIo);
    stats=snapshot();
    CHECK(stats.contextSwitches==30 && stats.runnable==3 && stats.ioBlocked==0);
    io.wakeupTick=20;
    SchedulerBlockIo(&io);
    stats=snapshot();
    CHECK(stats.runnable==2 && stats.ioBlocked==1);
    CHECK(!SchedulerConsumeDeferredWake(&io,19,false));
    CHECK(snapshot().ioBlocked==1);
    CHECK(SchedulerConsumeDeferredWake(&io,20,false));
    CHECK(!io.waitingForBlockIo && snapshot().ioBlocked==0 && snapshot().runnable==3);
    SchedulerBlockIo(&io);
    SchedulerUnblock(&io); // explicit completion, including clearing the wait tag
    CHECK(io.state==ProcessState::Ready && !io.waitingForBlockIo && snapshot().ioBlocked==0);
    io.runningOnCpu=0;
    SchedulerBlockIo(&io);
    SchedulerUnblock(&io); // a completion on the pre-switch IRQ window defers the wake
    CHECK(io.wakeAfterSwitch && snapshot().ioBlocked==1);
    io.runningOnCpu=-1;
    CHECK(SchedulerConsumeDeferredWake(&io,21,true));
    CHECK(!io.waitingForBlockIo && snapshot().ioBlocked==0);
    SchedulerBlock(&io); // later unrelated block must not reuse I/O status
    CHECK(!io.waitingForBlockIo && snapshot().ioBlocked==0);
    g_processCount=0;
    g_perCpu[0].currentProcess=nullptr;
}
int main(){using namespace brook;
    ProcStatsTransitions();
    {
        Process p;
        const SignalInfo abort{-6};
        CHECK(ProcessSendSignal(&p,6,&abort)==0 && abortLogs==1 && abortCode==-6);
        p.sigMask=1ULL<<5;
        CHECK(ProcessSendSignal(&p,6,&abort)==0 && abortLogs==1 && (p.sigPending&p.sigMask));
        p.sigMask=0;
        action.handler=42;
        CHECK(ProcessSendSignal(&p,6,&abort)==0 && abortLogs==1);
        action={};
        fatalSignals=0;
        queued=0;
    }
    for(uint64_t n:{7,35,230,23,270,271,232,281,34,128,130})CHECK(!SignalSyscallMayRestart(n,0,0));
    for(uint64_t n:{0,1,2,16,17,18,19,20,61})CHECK(SignalSyscallMayRestart(n,0,0));
    for(uint64_t op:{0,128,9,137,393}){CHECK(SignalSyscallMayRestart(202,op,0));CHECK(!SignalSyscallMayRestart(202,op,0x1234));}
    CHECK(!SignalSyscallMayRestart(202,6,0));
    CHECK(SignalSyscallMayRestart(449,0,0));CHECK(SignalSyscallMayRestart(449,0,0x1234)); // futex_waitv: ERESTARTSYS
    for(uint64_t op:{6,134,13,141,269,397}) {
        uint64_t rip=0x1234;int64_t result=-4;
        CHECK(SignalPrepareUnconditionalRestart(202,op,SignalRestartNoIntr,&rip,&result));
        CHECK(rip==0x1232 && result==202);
    }
    for(uint64_t op:{0,128,7,8,9,137,11,12}) {
        uint64_t rip=0x1234;int64_t result=-4;
        CHECK(!SignalPrepareUnconditionalRestart(202,op,SignalRestartNoIntr,&rip,&result));
        CHECK(rip==0x1234 && result==-4);
    }
    {uint64_t rip=1;int64_t result=-4;CHECK(!SignalPrepareUnconditionalRestart(202,6,SignalRestartNoIntr,&rip,&result));}
    auto run=[&](uint64_t pending,uint64_t mask,bool terminal,bool interruptible,ProcessState state=ProcessState::Running){
        Process p;p.state=state;p.sigPending=pending;p.sigMask=mask;p.terminalPending=terminal;g_perCpu[0].currentProcess=&p;
        removes=voluntary=yields=0;irq=true;
        if(interruptible)SchedulerBlockInterruptible(&p);else SchedulerBlock(&p);
        CHECK(irq && !p.interruptibleWait && !p.depth);return yields;
    };
    CHECK(run(1,0,false,true)==0); // already pending, even if a futex cleared its wake latch
    CHECK(run(1,1,false,true)==1); // masked signal must not busy-loop an ordinary wait
    CHECK(run(1,0,false,false)==1); // uninterruptible mutex wait still needs an ownership grant
    CHECK(run(0,0,true,true)==0);
    // Ordinary signal delivery cannot bypass an already published SIGSTOP.
    CHECK(run(1,0,false,true,ProcessState::Stopped)==1);
    CHECK(stateAtYield==ProcessState::Stopped && removes==0 && voluntary==0);
    timerPending=1;CHECK(run(0,0,false,true)==0);timerPending=0;
    // Killable waits (socket receives, tty input, vfork, wait4): a pending
    // ordinary signal does not refuse admission (the caller checks signals
    // itself); group termination does, and the wait is registered so
    // SchedulerMarkTerminated resumes it while blocked.
    auto killable=[&](uint64_t pending,bool terminal){
        Process p;p.sigPending=pending;p.terminalPending=terminal;g_perCpu[0].currentProcess=&p;
        removes=voluntary=yields=0;irq=true;bool registered=false;
        hook=[&](Process* q){registered=q->depth==1;};
        SchedulerBlockKillable(&p);hook={};
        CHECK(irq && !p.interruptibleWait && !p.depth && registered);return yields;
    };
    CHECK(killable(0,false)==1);
    CHECK(killable(1,false)==1);
    CHECK(killable(0,true)==0);
    CHECK(killable(1,true)==0);
    {
        // Registration is visible to the terminator while blocked.
        Process p;g_perCpu[0].currentProcess=&p;bool seen=false;irq=true;
        afterReadyRelease=[&]{seen=p.interruptibleWait && p.state==ProcessState::Blocked;};
        hook=[&](Process*){};
        SchedulerBlockKillable(&p);hook={};afterReadyRelease={};
        CHECK(seen && !p.interruptibleWait);
    }
    // Deterministic actual-body interleaving: last unlocked signal check found
    // none, signal publishes before block admission, unrelated code clears wake.
    hook=[](Process* p){__atomic_fetch_or(&p->sigPending,uint64_t(1),__ATOMIC_RELEASE);p->pendingWakeup=0;};
    CHECK(run(0,0,false,true)==0);hook={};
    // A retained ordinary wake still returns without becoming Blocked.
    hook=[](Process* p){p->pendingWakeup=1;};CHECK(run(0,0,false,true)==0);hook={};
    // Actual sender plus actual unblock body; only signal publication and
    // scheduler queue/parent/IRQ side effects are mocked at the boundaries.
    constexpr uint64_t cont=uint64_t(1)<<17;
    for(auto state:{ProcessState::Running,ProcessState::Ready,ProcessState::Blocked,ProcessState::Terminated})
        for(uint64_t disposition:{0,1}){
            Process p;p.state=state;action.handler=disposition;
            inserts=notifications=kicks=queued=0;
            CHECK(ProcessSendSignal(&p,18,nullptr)==0);
            CHECK(p.state==state && !p.sigPending && !p.pendingWakeup);
            CHECK(!inserts && !notifications && !kicks && !queued);
        }
    for(uint64_t disposition:{0,1,42})for(bool masked:{false,true})for(bool onCpu:{false,true}){
        Process p;p.state=ProcessState::Stopped;p.runningOnCpu=onCpu?0:-1;p.sigMask=masked?cont:0;action.handler=disposition;
        inserts=notifications=kicks=queued=0;
        CHECK(ProcessSendSignal(&p,18,nullptr)==0);
        const bool pending=masked||disposition==42;
        CHECK(p.sigPending==(pending?cont:0) && queued==(pending?1u:0u));
        CHECK(p.continuedPending && p.stopReported && notifications==1);
        CHECK(p.state==(onCpu?ProcessState::Stopped:ProcessState::Ready));
        CHECK(p.resumePending==onCpu && inserts==(onCpu?0u:1u));
        // Already continued: no duplicate event, including while its owned
        // stack still has to switch out of Stopped.
        if(onCpu){p.continuedPending=false;p.stopReported=false;} // parent consumes event
        CHECK(ProcessSendSignal(&p,18,nullptr)==0 && notifications==1);
        CHECK(inserts==(onCpu?0u:1u));
        if(onCpu)CHECK(p.resumePending && !p.continuedPending);
        if(!pending)CHECK(!p.pendingWakeup);
    }
    for(uint64_t disposition:{0,1,42}){
        Process p;p.state=ProcessState::Blocked;p.sigMask=cont;action.handler=disposition;
        inserts=notifications=kicks=queued=0;
        CHECK(ProcessSendSignal(&p,18,nullptr)==0);
        CHECK(p.state==ProcessState::Ready && p.sigPending==cont && inserts==1 && !notifications);
    }
    Process caught;caught.state=ProcessState::Blocked;action.handler=42;
    inserts=notifications=queued=0;CHECK(ProcessSendSignal(&caught,18,nullptr)==0);
    CHECK(caught.state==ProcessState::Ready && caught.sigPending==cont && inserts==1 && !notifications);
    hook=[](Process* p){action.handler=42;ProcessSendSignal(p,18,nullptr);p->pendingWakeup=0;};
    CHECK(run(0,0,false,true)==0);hook={}; // SIGCONT publication before admission
    Process restopped;restopped.state=ProcessState::Stopped;restopped.runningOnCpu=0;action.handler=42;
    inserts=notifications=queued=0;
    afterReadyRelease=[&]{ // newer SIGSTOP wins between continue and ordinary wake
        CHECK(restopped.resumePending);
        restopped.state=ProcessState::Stopped;restopped.resumePending=false;
        restopped.continuedPending=false;restopped.stopReported=false;
    };
    CHECK(ProcessSendSignal(&restopped,18,nullptr)==0);
    CHECK(restopped.state==ProcessState::Stopped && !restopped.resumePending && !inserts && notifications==1);
    // The production send path also carries terminal-originated signals.
    PidNamespace view{}, unrelated{};
    Process init, sameView, ancestor, sibling;
    init.view = sameView.view = &view;
    init.pidNamespaceInit = true;
    sibling.view = &unrelated;
    action.handler = 0;
    CHECK(ProcessSendSignal(&init, 2, nullptr) == 0 && !fatalSignals);
    CHECK(ProcessSendSignal(&init, 20, nullptr, &ancestor) == 0 && init.state == ProcessState::Running);
    CHECK(ProcessSendSignal(&init, SIGKILL, nullptr, &sameView) == 0 && !fatalSignals);
    CHECK(ProcessSendSignal(&init, SIGKILL, nullptr, &sibling) == 0 && !fatalSignals);
    CHECK(ProcessSendSignal(&init, SIGSTOP, nullptr, &ancestor) == 0 && init.state == ProcessState::Stopped);
    CHECK(ProcessSendSignal(&init, 18, nullptr, &ancestor) == 0 && init.state == ProcessState::Ready);
    CHECK(ProcessSendSignal(&init, SIGKILL, nullptr, &ancestor) == 0 && fatalSignals == 1);
    action.handler = 42;
    CHECK(ProcessSendSignal(&init, 2, nullptr) == 0 && (init.sigPending & (1u << 1)));
    Process handoff;
    handoff.state=ProcessState::Blocked;
    handoff.runningOnCpu=2;
    inserts=kicks=0;
    SchedulerUnblock(&handoff);
    CHECK(handoff.pendingWakeup && !inserts && !kicks);
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 10, true));
    handoff.runningOnCpu=-1;
    CHECK(SchedulerConsumeDeferredWake(&handoff, 10, true));
    CHECK(handoff.state==ProcessState::Ready && !handoff.pendingWakeup);
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 10, true) && inserts==1 && kicks==1);
    // A stale scan reference cannot wake a new blocked operation.
    handoff.state=ProcessState::Blocked;
    handoff.pendingWakeup=1;
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 0, true) && inserts==1);
    handoff.pendingWakeup=0;
    handoff.wakeupTick=11;
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 10, false) && inserts==1);
    CHECK(SchedulerConsumeDeferredWake(&handoff, 11, false) && inserts==2);
    handoff.state=ProcessState::Stopped;
    handoff.pendingWakeup=1;
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 11, false));
    handoff.resumePending=true;
    CHECK(SchedulerConsumeDeferredWake(&handoff, 11, false) && inserts==3);
    handoff.state=ProcessState::Terminated;
    handoff.pendingWakeup=1;
    CHECK(!SchedulerConsumeDeferredWake(&handoff, 11, false) && inserts==3);
    std::printf("SIGNAL_WAIT %s\n",failures?"FAIL":"PASS");return failures?1:0;
}
