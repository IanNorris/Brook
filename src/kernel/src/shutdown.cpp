#include "shutdown.h"
#include "platform/hardware_ids.h"
#include "boot_stick.h"
#include "boot_catalog_desktop.h"
#include "system_notification.h"
#include "hda_observe.h"
#include "window.h"
#include "debug_jobs.h"
#include "scheduler.h"
#include "ssd_install_qemu.h"
#include "device.h"
#include "audio.h"
#include "audio_settings_runtime.h"
#include "vfs.h"
#include "memory/file_object.h"
#include "ext2_vfs.h"
#if defined(BROOK_EFI_SHUTDOWN_TEST)
#include "fatfs_glue.h"
#endif
#include "writable_desktop.h"
#include "usb_system.h"
#include "cryptvol.h"
#include "ahci_system_volume.h"
#include "ahci_readonly.h"
#include "fw_cfg.h"
#include "platform_power.h"
#include "usb_boot_recovery.h"
#include "apic.h"
#include "compositor.h"
#include "shell_service.h"
#include "klog.h"
#include "kprintf.h"
#include "serial.h"
#include "string.h"
#include "shutdown_service_escalation.h"
#if defined(BROOK_SSD_GUARDED_DESKTOP)
#include "debug_epoch.h"
#include "guard_checker_runner.h"
#endif
#include "panic_test_reset.h"

namespace brook {
// Strong definition of vfs.cpp's weak sync failure hook: bridge-visible.
void VfsSyncFailureLog(int stage, uint8_t pdrv, const void* callback, int error, bool ignoredVolatile) {
    static const char* const names[]={"file writeback","backing sync","retired unmount"};
    KPrintf("vfs: sync: %s failed pdrv=%u callback=%p (%d)%s\n",names[stage>=0&&stage<3?stage:0],
            unsigned(pdrv),callback,error,ignoredVolatile?" ignored at shutdown (volatile backing)":"");
}
namespace {
enum class Phase { Empty,CheckingTrial,Prompting,Rejected,Closing,Services,Cleanup,Syncing,Ready,Committing,Failed,Cancelled };
struct Operation {
    char id[33];Phase phase;bool restart,automatic,cancel,commit,acLoss;
    bool forceRequested,forceDispatched,forceClosingRestart;
    // autoForced: Closing outlived closeForceMs and the worker escalated by itself.
    // superseded: a forced restart took this stuck request over (reported as cancelled).
    bool autoForced,superseded;
    uint64_t nextForceSignal,closingSince;
    // A session gate belongs to this existing checked request, not to a
    // separate desktop shutdown transaction.
    uint8_t xsmpAction;
    bool xsmpCommitClaimed;
    uint64_t xsmpDeadline;
    // syncFailed: Failed came from the final sync (an explicit retry may
    // repeat it). retry/forced: the explicit desktop actions after Failed.
    bool syncFailed,retry,forced,forcedReset;
    int error;
    RestartPrompt prompt;
    RestartReason reason;
    bool forceRestart,trialChoice,keepTrial;
    // keepChecked: keepTrial was re-validated against the live boot state
    // before anything irreversible (a confirm since boot leaves nothing to keep).
    bool keepChecked;
    // Bridge/lifecycle restarts: the resolved trial choice; confirmTrial asks
    // the worker to accept the running trial before anything closes.
    RestartTrialChoice trial;bool confirmTrial;
    char previousBuild[48];
    // Who asked (2 Dec, Ian): interactive requests never force close by themselves.
    ShutdownOrigin origin;
};
Operation operations[64]{};int current=-1;SpinLock lock{};
bool workerStarted=false,powerOff=false,powerRestart=false,irreversible=false;
uint32_t failureGeneration=0;
uint32_t restartTimeout=RestartDefaultSeconds;
RestartReason restartPending=RestartReason::None;
UsbBootRecoveryPolicy usbBootRecovery{};
constexpr uint64_t AcSampleFreshMs=2000;
constexpr uint64_t AcSampleIntervalMs=1000;
constexpr uint64_t AcOfflineConfirmMs=8000;
struct AcRecovery {
    AcPowerSource source=AcPowerSource::Unknown;
    uint64_t sampledAt=0,offlineSince=0;
    bool enabled=false,sampled=false,seenOnline=false,requested=false,dispatch=false;
} acRecovery;
const char* desktopNotice=nullptr;
uint64_t desktopSequence=0;bool closeCaptured=false,admissionReady=false,closePolling=false;
struct CloseTarget {uint32_t id;uint64_t incarnation;bool sent;};
struct ClientIdentity {uint32_t pid;uint64_t incarnation;};
struct Inhibitor {
    uint64_t token;
    ClientIdentity issuer,client;
    char reason[ShutdownInhibitReasonBytes];
};
Inhibitor inhibitors[64]{};
uint64_t lastInhibitorToken=0;
struct XsmpPeer { uint64_t token; ClientIdentity identity; };
XsmpPeer xsmpPeers[64]{};
ClientIdentity xsmpOwner{};
uint64_t lastXsmpToken=0;
uint32_t xsmpCount=0;
constexpr uint64_t XsmpCommitWaitMs=2000;
// Reserve the target under the same lock as registration. Do not hold it
// across signal delivery, which may wake a task through the scheduler.
ClientIdentity pendingAutomaticSignal{};
constexpr uint64_t ForceAppsGraceMs=10000;
constexpr uint64_t ForceAppsRetryMs=250;
// Closing is bounded (2 Dec, int30j): a hung client (Xwayland stuck on a dead game's GPU
// fence, still listing the game's window) never answers the close request, and an
// unattended restart then sat in Closing with every new request refused busy. After this
// long the worker force closes the remaining app groups itself (SIGKILL marks a group
// terminated at once, even a thread blocked in the kernel). The status shows the countdown
// and Cancel stays available until then. /etc/shutdown-force-close-seconds: 1..600, or 0
// for the old policy (an open window is never escalated).
// Only non-interactive requests (bridge, trial/update tool, console, lifecycle channel,
// system) use it: a restart from the desktop power menu holds until the user presses
// "Close anyway" or Cancel (2 Dec, Ian).
constexpr uint64_t CloseForceDefaultMs=15000;
uint64_t closeForceMs=CloseForceDefaultMs;
ClientIdentity closeClients[MAX_PROCESSES]{};uint32_t closeClientCount=0;
CloseTarget closeTargets[WM_MAX_WINDOWS]{};uint32_t closeCount=0,guiRemaining=0;
DebugTaskSnapshot tasks[MAX_PROCESSES];uint32_t taskCount=0;
ServiceStopPolicy serviceStop{};
WindowlessStopPolicy windowless{};
// Client/provider processes of the focusable windows still open, published by
// the compositor poll with guiRemaining (under lock). Used to name windowed
// blockers and to never signal a process that owns an open window.
// X11 windows behind Xwayland add their content (X client) pid, reported by brook-xwm.
constexpr uint32_t MaxWindowOwners=WM_MAX_WINDOWS*3;
uint32_t windowOwners[MaxWindowOwners]{};uint32_t windowOwnerCount=0;
WmDebugWindow workerWindows[WM_MAX_WINDOWS];
// Status and blockers for the current request (under lock). The last status
// byte is never written, so an unlocked reader always finds a terminator.
ShutdownBlockerReport blockerReport{};
void RequestDesktopPower(bool restart,bool acLoss,ShutdownOrigin origin);
const char* Name(Phase phase) {
    switch(phase) {
    case Phase::CheckingTrial:return "checking_trial";
    case Phase::Prompting:return "prompting";case Phase::Rejected:return "rejected";
    case Phase::Empty:return "missing";case Phase::Closing:return "closing";
    case Phase::Services:return "services";case Phase::Cleanup:return "cleanup";
    case Phase::Syncing:return "syncing";case Phase::Ready:return "ready";
    case Phase::Committing:return "committing";case Phase::Failed:return "failed";
    case Phase::Cancelled:return "cancelled";
    }return "failed";
}
ClientIdentity WindowClient(const WmDebugWindow& window) {
    if(window.clientPid && window.clientIncarnation)
        return {window.clientPid,window.clientIncarnation};
    // Native VFB apps own their windows. Do not fall back to a Wayland
    // provider for a missing client identity.
    if(window.apiWindow && window.clientOrigin==WmClientOrigin::Unknown)
        return {window.providerPid,window.providerIncarnation};
    return {};
}
bool SameClient(const ClientIdentity& a,const ClientIdentity& b) {
    return a.pid==b.pid && a.incarnation==b.incarnation;
}
ClientIdentity Group(const Process& process) {
    return {process.tgid?process.tgid:process.pid,
            process.isThread?process.leaderIncarnation:process.incarnation};
}
ClientIdentity Group(const DebugTaskSnapshot& task) {
    return {task.tgid?task.tgid:task.pid,task.groupIncarnation};
}
const Inhibitor* FindInhibitorLocked(ClientIdentity client) {
    for(const auto& hold:inhibitors)
        if(hold.token && SameClient(hold.client,client))return &hold;
    return nullptr;
}
bool GroupInCensus(ClientIdentity group) {
    for(uint32_t i=0;i<taskCount;++i)
        if(!tasks[i].kernel && tasks[i].state!=ProcessState::Terminated && SameClient(Group(tasks[i]),group))
            return true;
    return false;
}
bool CanForceAppsLocked(const Operation& op) {
    return op.phase==Phase::Closing && !op.cancel && (!op.forceRequested || op.autoForced);
}
bool XsmpWaitingLocked(const Operation& op) {
    return xsmpCount && op.phase==Phase::Closing && !op.cancel && !op.forceRequested &&
        op.xsmpAction!=BROOK_SHUTDOWN_XSMP_IDLE;
}
void BeginClosing(Operation& op) {
    op.phase=Phase::Closing;
    op.xsmpAction=xsmpCount ? BROOK_SHUTDOWN_XSMP_PREPARE : BROOK_SHUTDOWN_XSMP_IDLE;
    op.closingSince=ApicTickCount();
    op.nextForceSignal=op.closingSince+ForceAppsGraceMs;
}
// Under lock. True once the current request has been closing for closeForceMs without
// a force decision; it then escalates exactly like an explicit force_apps.
bool AutoForceLocked(const Operation& op) {
    return closeForceMs && !ShutdownOriginInteractive(op.origin);
}
bool CloseTimedOutLocked(int selected,uint64_t now) {
    const auto& op=operations[selected];
    return AutoForceLocked(op) && current==selected && op.phase==Phase::Closing && !op.cancel &&
        !op.forceRequested && now-op.closingSince>=closeForceMs;
}
bool Active(Phase phase) {return phase!=Phase::Empty&&phase!=Phase::Failed&&phase!=Phase::Cancelled&&phase!=Phase::Rejected;}
// Escalate a forced restart that reached Closing (and a stuck request it took over).
void ArmForcedRestart(Operation& op,bool stuckClosing,uint64_t stuckSince) {
    if(stuckClosing)op.closingSince=stuckSince;
    op.forceRequested=true;op.forceClosingRestart=true;op.automatic=true;
    const uint64_t graceEnd=op.closingSince+ForceAppsGraceMs,now=ApicTickCount();
    op.nextForceSignal=graceEnd>now?graceEnd:now;
}
void SetPhase(int index,Phase phase,int error=0) {
    SpinLockAcquire(&lock);operations[index].phase=phase;operations[index].error=error;
    if(phase==Phase::Failed)++failureGeneration;SpinLockRelease(&lock);
    SerialPrintf("shutdown: request=%s phase=%s result=%d\n",operations[index].id,Name(phase),error);
    CompositorMarkDirty();CompositorWake();
}
// Every fallible final write. Writeback is stopped and device writes are
// closed first; an explicit retry after failure repeats only this step.
// Each step's result goes to the kernel log ring (bridge-visible), so a
// failed checked shutdown names the step that failed.
int FinalSync() {
    int error=VfsSyncForShutdown();
    KPrintf("shutdown: final sync vfs=%d\n",error);
#if defined(BROOK_SSD_INSTALLER)
    if(!error){error=AhciPhysicalBlockToolsFinalSync();KPrintf("shutdown: final sync block-tools=%d\n",error);}
#endif
    if(!error){error=AhciSystemDirectFinalSync();KPrintf("shutdown: final sync ahci-direct=%d\n",error);}
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    if(!error){error=AhciSystemQemuLargeDataFinalSync();KPrintf("shutdown: final sync qemu-large=%d\n",error);}
#endif
    if(!error){error=WritableDesktopFinalSync();KPrintf("shutdown: final sync writable-desktop=%d\n",error);}
#if defined(BROOK_VOLUME_ENCRYPTION)
    (void)CryptVolFinalSync(error);
#endif
    error=UsbSystemFinalSync(error);
#if defined(BROOK_GENERIC_INSTALL)
    if (!error) {
        error = VfsFinishCheckedGenericBacking();
        KPrintf("shutdown: final sync generic checked data=%d\n", error);
    }
#endif
    KPrintf("shutdown: final storage completion=%d\n",error);
    return error;
}
void FinishSync(int index,int error) {
    SpinLockAcquire(&lock);
    auto& operation=operations[index];
    operation.syncFailed=error!=0;
    if (!error) {
        // A checked retry can follow a force request whose reset returned.
        operation.forced=false;
        operation.forcedReset=false;
    }
    const bool manualOff=!error && !operation.restart && !powerOff;
    SpinLockRelease(&lock);
    // Publish manual-safe-off only after its final device step. The user can
    // cut power immediately once Ready appears, even without a firmware S5.
    if(manualOff)PlatformPowerPrepareManualOff();
    SpinLockAcquire(&lock);operation.retry=false;SpinLockRelease(&lock);
    SetPhase(index,error?Phase::Failed:Phase::Ready,error);
}
uint32_t Census(uint32_t* applications) {
    SpinLockAcquire(&lock);
    const uint64_t cutoff=lastInhibitorToken,xsmpCutoff=lastXsmpToken;
    const auto censusXsmpOwner=xsmpOwner;
    SpinLockRelease(&lock);
    uint32_t total=0;uint64_t begin=0,end=0;
    const auto count=SchedulerSnapshotDebugTasks(tasks,MAX_PROCESSES,&total,&begin,&end);taskCount=count;
    if(total>count){*applications=MAX_PROCESSES;return MAX_PROCESSES;}
    for(auto& entry:inhibitors) {
        SpinLockAcquire(&lock);const auto hold=entry;SpinLockRelease(&lock);
        if(!hold.token || hold.token>cutoff ||
           (GroupInCensus(hold.client) && GroupInCensus(hold.issuer)))continue;
        SpinLockAcquire(&lock);if(entry.token==hold.token)entry={};SpinLockRelease(&lock);
    }
    if(censusXsmpOwner.incarnation) {
        const bool ownerAlive=GroupInCensus(censusXsmpOwner);
        for(auto& entry:xsmpPeers) {
            SpinLockAcquire(&lock);
            const auto peer=entry;
            SpinLockRelease(&lock);
            if(!peer.token || peer.token>xsmpCutoff || (ownerAlive && GroupInCensus(peer.identity)))continue;
            SpinLockAcquire(&lock);
            bool emptied=false;
            if(entry.token==peer.token) {
                entry={};
                if(!--xsmpCount){xsmpOwner={};emptied=true;}
            }
            SpinLockRelease(&lock);
            if(emptied)CompositorWake();
        }
    }
    uint32_t users=0;*applications=0;
    for(uint32_t i=0;i<count;++i)if(!tasks[i].kernel&&tasks[i].state!=ProcessState::Terminated) {
        ++users;if(!tasks[i].systemService)++*applications;
    }
    return users;
}
struct Text {
    char* out;uint32_t cap,n=0;
    void put(const char* x){while(*x&&n+1<cap)out[n++]=*x++;out[n]=0;}
    void num(uint64_t v){char d[21];int k=0;do{d[k++]=char('0'+v%10);v/=10;}while(v&&k<20);while(k&&n+1<cap)out[n++]=d[--k];out[n]=0;}
};
bool Member(const DebugTaskSnapshot& t,bool services) {
    return t.pid&&!t.kernel&&t.systemService==services&&t.state!=ProcessState::Terminated;
}
// First live census entry of its thread group (one entry per process).
bool FirstOfGroup(uint32_t i,bool services) {
    for(uint32_t j=0;j<i;++j)if(Member(tasks[j],services)&&tasks[j].tgid==tasks[i].tgid&&tasks[j].groupIncarnation==tasks[i].groupIncarnation)return false;
    return true;
}
bool OwnsWindow(const DebugTaskSnapshot& t,const uint32_t* owners,uint32_t count) {
    for(uint32_t i=0;i<count;++i)if(owners[i]&&(owners[i]==t.tgid||owners[i]==t.pid))return true;
    return false;
}
// Fills the blocker list from the last Census(): one entry per live process
// group of the selected kind, window owners listed first. Returns the count.
int BlockerPriority(const ShutdownBlocker& entry) {
    return entry.inhibited?0:entry.window?1:2;
}
uint32_t CollectBlockers(bool services,const uint32_t* owners,uint32_t ownerCount,
                         ShutdownBlockerReport& r,bool includeHeld=true) {
    r.count=r.listed=0;
    constexpr uint32_t capacity=sizeof(r.entries)/sizeof(r.entries[0]);
    for(uint32_t i=0;i<taskCount;++i) {
        const auto& t=tasks[i];if(!Member(t,services)||!FirstOfGroup(i,services))continue;
        ShutdownBlocker entry{};
        entry.pid=t.tgid?t.tgid:t.pid;entry.window=OwnsWindow(t,owners,ownerCount);entry.service=services;
        if(!services) {
            SpinLockAcquire(&lock);
            if(const auto* hold=FindInhibitorLocked(Group(t))) {
                entry.inhibited=true;memcpy(entry.reason,hold->reason,sizeof(entry.reason));
            }
            SpinLockRelease(&lock);
        }
        if(!includeHeld && entry.inhibited)continue;
        memcpy(entry.name,t.name,sizeof(entry.name));entry.name[sizeof(entry.name)-1]=0;
        ++r.count;
        uint32_t pos=0;
        while(pos<r.listed && BlockerPriority(r.entries[pos])<=BlockerPriority(entry))++pos;
        if(pos==capacity)continue;
        if(r.listed<capacity)++r.listed;
        for(uint32_t target=r.listed-1;target>pos;--target)r.entries[target]=r.entries[target-1];
        r.entries[pos]=entry;
    }
    return r.count;
}
void PutBlockers(Text& t,const ShutdownBlockerReport& r,uint32_t limit) {
    for(uint32_t i=0;i<r.listed&&i<limit;++i){if(i)t.put(", ");t.put(r.entries[i].name);t.put(" pid ");t.num(r.entries[i].pid);if(r.entries[i].inhibited){t.put(" (asked to hold: ");t.put(r.entries[i].reason);t.put(")");}
        else if(r.entries[i].window)t.put(" (window)");}
    const uint32_t shown=r.listed<limit?r.listed:limit;
    if(r.count>shown){t.put(" (+");t.num(r.count-shown);t.put(")");}
}
void Publish(ShutdownBlockerReport& r,const char* stage) {
    unsigned i=0;while(stage[i]&&i+1<sizeof(r.stage)){r.stage[i]=stage[i];++i;}r.stage[i]=0;
    SpinLockAcquire(&lock);
    const bool changed=strcmp(blockerReport.status,r.status)!=0;
    memcpy(&blockerReport,&r,sizeof(blockerReport)-sizeof(blockerReport.status));
    uint32_t n=0;while(r.status[n]&&n+1<sizeof(blockerReport.status)){blockerReport.status[n]=r.status[n];++n;}blockerReport.status[n]=0;
    SpinLockRelease(&lock);
    if(changed){CompositorMarkDirty();CompositorWake();}
}
void FormatServicesStatus(uint64_t now) {
    uint32_t unused=0;Census(&unused);
    ShutdownBlockerReport r{};CollectBlockers(true,nullptr,0,r);
    if(!r.count){
        // Remaining user tasks that are not tagged services still block.
        uint32_t remaining=0;
        for(uint32_t i=0;i<taskCount;++i)if(!tasks[i].kernel&&tasks[i].state!=ProcessState::Terminated)++remaining;
        r.count=remaining;
    }
    Text t{r.status,sizeof(r.status)};
    t.put("Stopping desktop services");
    if(r.listed){t.put(" - waiting for ");PutBlockers(t,r,3);}
    else if(r.count){t.put(" - waiting for ");t.num(r.count);t.put(" tasks");}
    const uint64_t left=serviceStop.MsUntilKill(now);r.nextSignalMs=left;
    if(r.count){if(left){t.put(", forcing in ");t.num((left+999)/1000);t.put(" s");}else t.put(", forced");}
    Publish(r,"services");
}
// Signals each live process group of one kind once, through an incarnation-
// checked member (preferring one that does not mask SIGTERM). Application
// groups that own an open window (owners) are never signalled.
uint32_t SignalGroups(bool services,int signal,const uint32_t* owners,uint32_t ownerCount,bool log,
                      bool honorInhibitors=false) {
    uint32_t unused=0;Census(&unused);uint32_t sent=0;
    for(uint32_t i=0;i<taskCount;++i) {
        const auto& t=tasks[i];if(!Member(t,services)||!FirstOfGroup(i,services))continue;
        if(!services&&OwnsWindow(t,owners,ownerCount))continue;
        Process* recipient=nullptr;
        for(uint32_t j=i;j<taskCount;++j) {
            const auto& member=tasks[j];
            if(!Member(member,services)||member.tgid!=t.tgid||member.groupIncarnation!=t.groupIncarnation)continue;
            auto* p=SchedulerFindProcessReference(member.pid);
            if(!p)continue;
            const bool service=p->lifecycleRole==ProcessLifecycleRole::Service;
            if(p->incarnation!=member.incarnation||p->isKernelThread||service!=services||p->state==ProcessState::Terminated){ProcessUnref(p);continue;}
            const bool unmasked=!(__atomic_load_n(&p->sigMask,__ATOMIC_ACQUIRE)&(1ULL<<14));
            if(!recipient||unmasked){if(recipient)ProcessUnref(recipient);recipient=p;}else ProcessUnref(p);
            if(unmasked)break;
        }
        if(recipient){
            if(honorInhibitors){
                SpinLockAcquire(&lock);
                const bool held=FindInhibitorLocked(Group(t))!=nullptr;
                if(!held)pendingAutomaticSignal=Group(t);
                SpinLockRelease(&lock);
                if(held){ProcessUnref(recipient);continue;}
            }
            if(log)SerialPrintf("shutdown: %s %s pid=%u signal=%d\n",services?"service":"windowless",t.name,t.tgid,signal);
            ProcessSendSignal(recipient,signal);
            // A stopped process acts on SIGTERM only once continued.
            if(!services&&signal==15&&recipient->state==ProcessState::Stopped)ProcessSendSignal(recipient,18);
            if(honorInhibitors){
                SpinLockAcquire(&lock);pendingAutomaticSignal={};SpinLockRelease(&lock);
            }
            ProcessUnref(recipient);++sent;}
    }
    return sent;
}
void ForceCloseApps(int selected,uint64_t now) {
    SpinLockAcquire(&lock);
    auto& op=operations[selected];
    const bool dispatch=current==selected && op.phase==Phase::Closing &&
        op.forceRequested && !op.cancel && now>=op.nextForceSignal;
    const bool first=dispatch && !op.forceDispatched;
    const bool automatic=op.autoForced;
    if(dispatch){op.forceDispatched=true;op.nextForceSignal=now+ForceAppsRetryMs;}
    SpinLockRelease(&lock);
    if(!dispatch)return;

    // A holder may need to create a helper to finish saving. Close the birth
    // gate once all holds are gone or an explicit force overrides them.
    bool hasInhibitor=false;
    if(automatic){
        uint32_t unused=0;Census(&unused);
        SpinLockAcquire(&lock);
        for(const auto& hold:inhibitors)if(hold.token){hasInhibitor=true;break;}
        SpinLockRelease(&lock);
    }
    SchedulerSetUserBirthClosed(!hasInhibitor);
    if(first)KLog(automatic?"shutdown: apps still open after the close timeout; terminating unheld app groups":
                                "shutdown: force close requested; terminating remaining app groups");
    SignalGroups(false,9,nullptr,0,false,automatic);
}
void StopServices(int signal=15) {SignalGroups(true,signal,nullptr,0,true);}
// Closing phase: bounded escalation for processes that have no window to
// answer the advisory close, and the status naming what still blocks.
void UpdateClosing(int selected,bool captured,uint32_t windows,uint32_t apps,uint64_t now) {
    uint32_t owners[MaxWindowOwners];uint32_t ownerCount=0;
    SpinLockAcquire(&lock);ownerCount=windowOwnerCount;memcpy(owners,windowOwners,ownerCount*sizeof(owners[0]));SpinLockRelease(&lock);
    const bool dispatching=WmLauncherDispatching();
    SpinLockAcquire(&lock);
    const auto& op=operations[selected];
    const bool forceRequested=op.forceRequested,forceDispatched=op.forceDispatched;
    const bool automatic=op.autoForced;
    const bool interactive=ShutdownOriginInteractive(op.origin);
    const bool forceAvailable=CanForceAppsLocked(op);
    const bool xsmpWaiting=XsmpWaitingLocked(op);
    const uint64_t signalAt=op.nextForceSignal;
    const uint64_t autoAt=AutoForceLocked(op)&&!forceRequested&&!op.cancel ? op.closingSince+closeForceMs : 0;
    SpinLockRelease(&lock);
    const bool eligible=!interactive&&!forceRequested&&captured&&!windows&&apps&&!dispatching;
    const auto action=windowless.Poll(now,eligible);
    if(action!=WindowlessStopPolicy::Action::None) {
        // Recheck from this thread: a window opened since the compositor's
        // last poll cancels this step and restarts the grace period.
        uint64_t tick=0;const uint32_t count=WmSnapshotDebugWindows(workerWindows,WM_MAX_WINDOWS,&tick);
        bool open=false;for(uint32_t i=0;i<count;++i)if(!workerWindows[i].providerKernel&&workerWindows[i].focusable)open=true;
        SpinLockAcquire(&lock);const bool cancelled=operations[selected].cancel;SpinLockRelease(&lock);
        if(open)windowless.Reset();
        else if(!cancelled) {
            const bool term=action==WindowlessStopPolicy::Action::Term;
            const bool first=term||windowless.since==windowless.lastKill;
            ShutdownBlockerReport named{};CollectBlockers(false,owners,ownerCount,named,false);
            if(first && named.count){
                char text[160];Text t{text,sizeof(text)};PutBlockers(t,named,4);
                if(term)KLog("shutdown: no window for %u s; SIGTERM to %s",unsigned(WindowlessStopPolicy::GraceMs/1000),text);
                else KLog("shutdown: still running %u s after SIGTERM; SIGKILL to %s",unsigned(WindowlessStopPolicy::KillMs/1000),text);
            }
            SignalGroups(false,term?15:9,owners,ownerCount,first,true);
        }
    }
    uint32_t unused=0;Census(&unused);
    ShutdownBlockerReport r{};CollectBlockers(false,owners,ownerCount,r);
    Text t{r.status,sizeof(r.status)};const char* stage="waiting";
    t.put("Closing apps - ");
    if(xsmpWaiting) {
        stage="session_save";
        t.put("waiting for X11 session clients");
        if(forceAvailable)t.put("; Close anyway or Cancel");
    }else if(r.listed && r.entries[0].inhibited && (!forceRequested||automatic)) {
        stage="inhibited";
        t.put("waiting for ");
        PutBlockers(t,r,3);
        if(forceAvailable)t.put("; Close anyway or Cancel");
    }else if(forceRequested) {
        stage="force_apps";
        if(forceDispatched)t.put("waiting for forced app exit");
        else {
            r.nextSignalMs=signalAt>now ? signalAt-now : 0;
            t.put("force close in ");t.num((r.nextSignalMs+999)/1000);t.put(" s");
        }
        if(r.listed){t.put("; ");PutBlockers(t,r,3);}
    }else if(windows) {
        stage="windows";
        if(autoAt){r.nextSignalMs=autoAt>now?autoAt-now:0;t.put("force close in ");t.num((r.nextSignalMs+999)/1000);t.put(" s; ");}
        if(forceAvailable)t.put("force close loses unsaved work; ");
        t.num(windows);t.put(windows==1?" window open":" windows open");
        if(r.listed){t.put("; waiting for ");PutBlockers(t,r,3);}
        if(!forceAvailable)t.put("; resolve save dialogs, or Cancel");
    }else if(r.count) {
        t.put("no window: ");PutBlockers(t,r,3);t.put("; ");
        r.nextSignalMs=windowless.MsUntilNext(now);stage=windowless.StageName();
        if(windowless.stage==WindowlessStopPolicy::Stage::Grace){t.put("SIGTERM in ");t.num((r.nextSignalMs+999)/1000);t.put(" s");}
        else if(windowless.stage==WindowlessStopPolicy::Stage::Terminated){t.put("SIGKILL in ");t.num((r.nextSignalMs+999)/1000);t.put(" s");}
        else if(windowless.stage==WindowlessStopPolicy::Stage::Killed)t.put("killed, waiting for exit");
        else t.put(dispatching?"waiting for an app launch":"waiting for window close");
        t.put(", or Cancel");
    }else if(dispatching) {stage="draining";t.put("waiting for an app launch, or Cancel");}
    else if(DebugJobsActive()) {stage="draining";t.put("waiting for bridge job output, or Cancel");}
    else t.put("resolve save dialogs, or Cancel");
    Publish(r,stage);
}
void FormatCleanupStatus(const ProcessCleanupStatus& c,bool closed,uint32_t births) {
    ShutdownBlockerReport r{};uint32_t unused=0;Census(&unused);CollectBlockers(false,nullptr,0,r);
    ShutdownBlockerReport services{};CollectBlockers(true,nullptr,0,services);
    for(uint32_t i=0;i<services.listed&&r.listed<4;++i)r.entries[r.listed++]=services.entries[i];
    r.count+=services.count;
    Text t{r.status,sizeof(r.status)};t.put("Waiting for process cleanup");
    if(r.listed){t.put(" - ");PutBlockers(t,r,3);}
    t.put(" (address spaces ");t.num(c.liveUserAddressSpaces);t.put(", queued ");t.num(c.queuedProcesses+c.queuedAddressSpaces);
    t.put(", finalizers ");t.num(c.activeFinalizers);if(!closed||births){t.put(", births ");t.num(births);}t.put(")");
    Publish(r,"cleanup");
}
void Worker(void*) {
    for(;;) {
        SpinLockAcquire(&lock);
        const bool acShutdown=acRecovery.dispatch;
        acRecovery.dispatch=false;
        SpinLockRelease(&lock);
        if(acShutdown) {
            KLog("shutdown: reason=ac-loss");
            RequestDesktopPower(false,true,ShutdownOrigin::AcLoss);
        }
        if(usbBootRecovery.enabled && !usbBootRecovery.decided && ApicTickCount()>=60000) {
            UsbBootResetReport report{};const bool available=UsbBootReadReset(report);
            const bool shutdown=usbBootRecovery.ShouldShutdown(ApicTickCount(),powerOff,available,report);
            SerialPrintf("shutdown: usb-boot-recovery uptime_ms=%lu report=%u poweroff=%u requested=%u\n",ApicTickCount(),available?1u:0u,powerOff?1u:0u,shutdown?1u:0u);
            if(shutdown)ShutdownDesktopRequest(false,ShutdownOrigin::System);
        }
        int selected;Operation op{};bool captured,ready,polling;uint32_t windows;
        SpinLockAcquire(&lock);selected=current;if(selected>=0)op=operations[selected];captured=closeCaptured;ready=admissionReady;polling=closePolling;windows=guiRemaining;SpinLockRelease(&lock);
        if(selected>=0 && op.phase==Phase::CheckingTrial && op.confirmTrial) {
            // Accept the running trial before anything closes: a refusal
            // leaves the desktop untouched and the request rejected.
            const int confirmed=BootStickConfirmRunningTrial();
            KLog(confirmed==-2?"restart: trial=confirm: the running build is not a trial":
                 confirmed?"restart: trial=confirm refused (%d); nothing closed":"restart: trial confirmed by the requester",
                 confirmed);
            bool admit=false;
            SpinLockAcquire(&lock);
            if(current==selected && operations[selected].phase==Phase::CheckingTrial) {
                auto& currentOp=operations[selected];
                currentOp.confirmTrial=false;
                if(confirmed && confirmed!=-2) {
                    currentOp.phase=Phase::Rejected;currentOp.error=confirmed;
                    currentOp.prompt.Choose(RestartDecision::Rejected);
                } else if(currentOp.prompt.decision==RestartDecision::Prompting) currentOp.phase=Phase::Prompting;
                else {
                    BeginClosing(currentOp);
                    if(currentOp.forceRestart&&currentOp.automatic)ArmForcedRestart(currentOp,false,0);
                    admit=true;
                }
            }
            SpinLockRelease(&lock);
            if(admit) {
                WmSetLaunchInhibited(true);DebugJobsSetLaunchInhibited(true);
                SpinLockAcquire(&lock);admissionReady=true;SpinLockRelease(&lock);
            }
            CompositorMarkDirty();CompositorWake();
        } else if(selected>=0 && op.phase==Phase::CheckingTrial) {
            char previous[48]{};
            const bool trial = BootStickReadTrialPrevious(previous);
            bool admit = false;
            SpinLockAcquire(&lock);
            if(current==selected && operations[selected].phase==Phase::CheckingTrial) {
                auto& currentOp=operations[selected];
                if(trial) {
                    currentOp.trialChoice=true;
                    memcpy(currentOp.previousBuild,previous,sizeof(previous));
                    currentOp.prompt.Begin(ApicTickCount(),restartTimeout,true,false);
                    currentOp.phase=Phase::Prompting;
                } else {
                    BeginClosing(currentOp);
                    admit=true;
                }
            }
            SpinLockRelease(&lock);
            if(admit) {
                WmSetLaunchInhibited(true);DebugJobsSetLaunchInhibited(true);
                SpinLockAcquire(&lock);admissionReady=true;SpinLockRelease(&lock);
            }
            CompositorMarkDirty();CompositorWake();
        }
        if(selected>=0 && op.phase==Phase::Prompting) {
            bool proceed=false;
            SpinLockAcquire(&lock);
            if (current==selected && !operations[selected].trialChoice && operations[selected].prompt.Tick(ApicTickCount())) {
                BeginClosing(operations[selected]);
                operations[selected].automatic=true;
                proceed=true;
            }
            SpinLockRelease(&lock);
            if (proceed) {
                KLog("restart: desktop prompt timed out");
                WmSetLaunchInhibited(true);DebugJobsSetLaunchInhibited(true);
                SpinLockAcquire(&lock);admissionReady=true;SpinLockRelease(&lock);
                CompositorMarkDirty();CompositorWake();
            }
        }
        if(selected<0||!ready||!Active(op.phase)){SchedulerSleepMs(25);continue;}
        if(op.phase==Phase::Closing) {
            if(op.cancel&&!polling) {
                windowless.Reset();
                SchedulerSetUserBirthClosed(false);WmSetLaunchInhibited(false);DebugJobsSetLaunchInhibited(false);
                SetPhase(selected,Phase::Cancelled);continue;
            }
            {
                const uint64_t now=ApicTickCount();
                SpinLockAcquire(&lock);
                const bool timedOut=CloseTimedOutLocked(selected,now);
                auto& cur=operations[selected];
                if(timedOut){cur.forceRequested=true;cur.autoForced=true;cur.nextForceSignal=now;}
                const bool deliverTimedOut=current==selected && XsmpWaitingLocked(cur) &&
                    cur.xsmpAction==BROOK_SHUTDOWN_XSMP_COMMIT && now>=cur.xsmpDeadline;
                if(deliverTimedOut)cur.xsmpAction=BROOK_SHUTDOWN_XSMP_IDLE;
                SpinLockRelease(&lock);
                if(deliverTimedOut){KLog("shutdown: XSMP completion timed out");CompositorWake();}
                if(timedOut)KLog("shutdown: apps did not close within %u s; force closing them",unsigned(closeForceMs/1000));
            }
            ForceCloseApps(selected,ApicTickCount());
            uint32_t apps=0;Census(&apps);
            if(!op.cancel){UpdateClosing(selected,captured,windows,apps,ApicTickCount());Census(&apps);}
            const bool windowsDrained=op.forceDispatched || (captured&&!windows);
            if(!op.cancel&&windowsDrained&&!apps&&!WmLauncherDispatching()&&!DebugJobsActive()) {
                SchedulerSetUserBirthClosed(true);
                bool closed=false;uint32_t births=0;SchedulerUserBirthStatus(&closed,&births);
                Census(&apps);
                if(apps&&!op.forceDispatched)SchedulerSetUserBirthClosed(false);
                if(closed&&!births&&!apps&&op.keepTrial&&!op.keepChecked) {
                    // Resolve trial=keep while storage is still live. The trial
                    // may have been confirmed (or the catalog changed) since
                    // boot: then there is nothing to keep and this is a plain
                    // restart. An unknown answer leaves keep to the commit,
                    // which falls back to a plain restart if it cannot save.
                    const int live=BootStickTrialKeepState();
                    if(!live)KLog("restart: trial=keep has no running trial to keep; plain restart");
                    SpinLockAcquire(&lock);
                    if(current==selected){operations[selected].keepChecked=true;if(!live)operations[selected].keepTrial=false;}
                    SpinLockRelease(&lock);
                }
                if(closed&&!births&&!apps) {
                    // Cancellation and irreversible service stop share this lock.
                    SpinLockAcquire(&lock);
                    if(!operations[selected].cancel&&!closePolling){operations[selected].phase=Phase::Services;irreversible=true;}
                    const bool proceed=operations[selected].phase==Phase::Services;SpinLockRelease(&lock);
                    if(proceed){serviceStop.Begin(ApicTickCount());StopServices();FormatServicesStatus(ApicTickCount());CompositorMarkDirty();}
                }
            }
        }else if(op.phase==Phase::Services) {
            uint32_t apps=0;
            if(!Census(&apps))SetPhase(selected,Phase::Cleanup);
            else {
                // Bounded escalation: a service that never exits must not
                // hold a checked restart in this phase indefinitely.
                const uint64_t now=ApicTickCount();
                const auto action=serviceStop.Poll(now);
                if(action==ServiceStopPolicy::Action::Term)StopServices(15);
                else if(action==ServiceStopPolicy::Action::Kill){KLog("shutdown: services did not stop; sending SIGKILL");StopServices(9);}
                FormatServicesStatus(now);
            }
        }else if(op.phase==Phase::Cleanup) {
            bool closed=false;uint32_t births=0;SchedulerUserBirthStatus(&closed,&births);
            const auto cleanup=ProcessGetCleanupStatus();uint32_t apps=0;
            FormatCleanupStatus(cleanup,closed,births);
            if(closed&&!births&&!Census(&apps)&&!cleanup.liveUserAddressSpaces&&!cleanup.queuedProcesses&&!cleanup.queuedAddressSpaces&&!cleanup.activeFinalizers) {
#if defined(BROOK_SSD_GUARDED_DESKTOP_RESET_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP_RESET) || \
    defined(BROOK_GENERIC_DELL_MEDIA)
                // The clean-marker transaction may fail after an uncertain
                // write. Do not force a reset across shutdown's final sync.
                PanicRecoveryResetDisarm();
#endif
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS) || defined(BROOK_SSD_INSTALLER)
                if(!SsdQemuInstallCloseReady()){SchedulerSleepMs(25);continue;}
#endif
                AudioSettingsFlush();
                FileObjectStopWriteback();
                Ext2StopWriteback();
#if defined(BROOK_EFI_SHUTDOWN_TEST)
                for(uint8_t i=0;i<16;++i){Ext2SyncProbe p{};if(Ext2GetSyncProbe(i,p))
                    SerialPrintf("EFI_SHUTDOWN_PRE_SYNC drive=%u pending=%lu dirty=%u\n",i,p.pendingOps,p.backingDirty?1u:0u);}
#endif
#if defined(BROOK_SSD_GUARDED_DESKTOP)
                GuardPrepareCheckedSlotShutdown();
#endif
                KLogStopFileWrites();
                if(!DeviceCloseWrites()){SchedulerSleepMs(25);continue;}
#if defined(BROOK_EFI_SHUTDOWN_TEST)
                char sticky[2]{};
                if (FwCfgReadFile("opt/brook/volatile-fat-error", sticky, sizeof(sticky)) == 1 && sticky[0] == '1')
                    KPrintf("VOLATILE_FAT_STICKY injected=%u\n", FatFsInjectRamWriteFailureForTest() ? 1u : 0u);
#endif
                SetPhase(selected,Phase::Syncing);AudioPrepareShutdown();AudioStop();HdaRuntimeShutdown();
                FinishSync(selected,FinalSync());
            }
        }else if(op.phase==Phase::Syncing&&op.retry) {
            KLog("shutdown: retrying final sync after failure");
            FinishSync(selected,FinalSync());
        }else if(op.phase==Phase::Committing&&op.forced) {
            // Explicit user choice after a failed checked shutdown: data the
            // failed sync could not write is lost. Services are already stopped.
            KLog(op.forcedReset?"shutdown: forced restart after failed shutdown":
                                "shutdown: forced power off after failed shutdown");
            SchedulerSleepMs(500);
            if(PlatformPowerIssueForcedAfterFailedSync(op.forcedReset))SchedulerSleepMs(1000);
            SetPhase(selected,Phase::Failed,-5);
        }else if(op.phase==Phase::Ready&&(op.automatic||op.commit)&&(op.restart?powerRestart:powerOff)) {
            SetPhase(selected,Phase::Committing);
            // Allow the UART reply and a final progress frame to be delivered.
            SchedulerSleepMs(500);
#if defined(BROOK_SSD_GUARDED_DESKTOP)
            GuardRecordCheckedSlotShutdown();
            if(op.acLoss) {
                char bootId[33];DebugEpochCopy(bootId);
                const bool recorded=GuardRecordCheckedAcShutdown(bootId);
                KLog("shutdown: AC-loss finalization record %s",recorded?"verified":"unavailable");
            }
#endif
            // All fallible sync/cleanup precedes this single selected write.
            // Keep the quiesced kernel available for diagnostics if it returns;
            // the panic-only SMP halt API cannot provide recoverable failure.
            // keepTrial needs a trial boot to re-arm (a confirmed build has
            // nothing to keep; machines without a trial loader ignore it).
            // Storage is already final-synced here, so a failed keep must not
            // strand the machine half shut down: restart plainly instead. An
            // unconfirmed trial then falls back to the last confirmed build
            // (the documented safe outcome); a confirmed set boots itself.
            bool keepTrial=op.keepTrial && BootStickBootedTrial();
            if(keepTrial) {
                const int kept=BootStickSetTrialKeep(true);
                if(kept) {
                    KLog("shutdown: could not save one more trial boot (%d); restarting without it",kept);
                    keepTrial=false;
                }
            }
            if(PlatformPowerIssueOrderly(op.restart))SchedulerSleepMs(1000);
            if(keepTrial && BootStickSetTrialKeep(false))
                KLog("shutdown: could not withdraw one more trial boot after reset returned");
            SetPhase(selected,Phase::Failed,-5);
        }
        SchedulerSleepMs(25);
    }
}
}
static bool ReadShutdownOptIn(const char* path) {
    auto* file=VfsOpen(path,VFS_O_STREAM);
    if(!file)return false;
    VnodeStat st{};char value[2]{};uint64_t offset=0;
    const bool enabled=!VfsStat(file,&st) && !st.isDir && !st.isSymlink && st.size==2 &&
        VfsRead(file,value,2,&offset)==2 && value[0]=='1' && value[1]=='\n';
    VfsRelease(file);
    return enabled;
}
int64_t ShutdownAcquireInhibitor(const Process& issuer,const Process& client,const char* reason) {
    const auto owner=Group(issuer),target=Group(client);
    if(!owner.incarnation || !target.incarnation || !target.pid || !owner.pid)return -3;
    if(issuer.isKernelThread || client.isKernelThread || client.lifecycleRole==ProcessLifecycleRole::Service ||
       (issuer.euid && issuer.euid!=client.euid))return -1;
    if(!SameClient(owner,target)) {
        // A Flatpak proxy is the bus peer, with a separate process group from
        // the application. An accepted hold would otherwise protect only it.
        const char* name=client.exePath;
        for(const char* p=name;*p;++p)if(*p=='/')name=p+1;
        if(!strcmp(name,"xdg-dbus-proxy"))return -95;
    }
    Inhibitor hold{};
    hold.issuer=owner;hold.client=target;
    uint32_t n=0;
    for(;reason && reason[n] && n+1<sizeof(hold.reason);++n) {
        const unsigned char c=reason[n];
        hold.reason[n]=c<32 || c==127?' ':char(c);
    }
    if(!n)memcpy(hold.reason,"App requested more time",sizeof("App requested more time"));
    for(int attempt=0;attempt<2;++attempt) {
        SpinLockAcquire(&lock);
        if(irreversible || SameClient(pendingAutomaticSignal,target)) {
            SpinLockRelease(&lock);return -16;
        }
        for(auto& entry:inhibitors)if(!entry.token) {
            hold.token=++lastInhibitorToken;entry=hold;
            SpinLockRelease(&lock);
            return static_cast<int64_t>(hold.token);
        }
        SpinLockRelease(&lock);
        if(attempt)break;
        // Normal close/disconnect frees a slot immediately. Reclaim abandoned
        // groups even when there has not been a shutdown census this boot.
        for(auto& entry:inhibitors) {
            SpinLockAcquire(&lock);const auto old=entry;SpinLockRelease(&lock);
            if(!old.token || (SchedulerCountTasks(old.client.pid,old.client.incarnation) &&
                              SchedulerCountTasks(old.issuer.pid,old.issuer.incarnation)))continue;
            SpinLockAcquire(&lock);if(entry.token==old.token)entry={};SpinLockRelease(&lock);
        }
    }
    return -28;
}

int ShutdownReleaseInhibitor(const Process& issuer,uint64_t token) {
    if(!token)return -22;
    const auto owner=Group(issuer);
    SpinLockAcquire(&lock);
    for(auto& hold:inhibitors)if(hold.token==token) {
        const bool matches=SameClient(hold.issuer,owner);
        if(matches)hold={};
        SpinLockRelease(&lock);
        return matches?0:-1;
    }
    SpinLockRelease(&lock);
    return -2;
}
int64_t ShutdownXsmpRegister(const Process& owner,const Process& client) {
    const auto service=Group(owner),target=Group(client);
    if(!service.incarnation || !target.incarnation || !target.pid || client.isKernelThread ||
       client.lifecycleRole==ProcessLifecycleRole::Service || owner.euid!=client.euid)
        return -1;

    SpinLockAcquire(&lock);
    const auto previous=xsmpOwner;
    if(xsmpCount && !SameClient(previous,service)) {
        SpinLockRelease(&lock);
        // Access the scheduler outside the shutdown lock. A restarted
        // service may replace a dead registration before the next census.
        if(SchedulerCountTasks(static_cast<uint16_t>(previous.pid),previous.incarnation))return -16;
        SpinLockAcquire(&lock);
        if(SameClient(xsmpOwner,previous)) {
            memset(xsmpPeers,0,sizeof(xsmpPeers));
            xsmpCount=0;
            xsmpOwner={};
        }
    }
    if(irreversible || (current>=0 && operations[current].phase==Phase::Closing) ||
       (xsmpCount && !SameClient(xsmpOwner,service))) {
        SpinLockRelease(&lock);
        return -16;
    }
    for(auto& peer:xsmpPeers)if(!peer.token) {
        peer={++lastXsmpToken,target};
        xsmpOwner=service;
        ++xsmpCount;
        const auto token=peer.token;
        SpinLockRelease(&lock);
        return static_cast<int64_t>(token);
    }
    SpinLockRelease(&lock);
    return -28;
}

int ShutdownXsmpUnregister(const Process& owner,uint64_t token) {
    SpinLockAcquire(&lock);
    if(!SameClient(xsmpOwner,Group(owner))) {
        SpinLockRelease(&lock);
        return -1;
    }
    for(auto& peer:xsmpPeers)if(peer.token && peer.token==token) {
        peer={};
        if(!--xsmpCount)xsmpOwner={};
        SpinLockRelease(&lock);
        CompositorWake();
        return 0;
    }
    SpinLockRelease(&lock);
    return -2;
}

int ShutdownXsmpPoll(const Process& owner,brook_shutdown_xsmp_request& out) {
    SpinLockAcquire(&lock);
    if(xsmpCount && !SameClient(xsmpOwner,Group(owner))) {
        SpinLockRelease(&lock);
        return -1;
    }
    if(current>=0 && admissionReady && XsmpWaitingLocked(operations[current])) {
        const auto& op=operations[current];
        memcpy(out.id,op.id,sizeof(out.id));
        out.action=op.xsmpAction;
        out.restart=op.restart;
    }
    SpinLockRelease(&lock);
    return 0;
}

int ShutdownXsmpReply(const Process& owner,const char* id,uint64_t disposition) {
    SpinLockAcquire(&lock);
    if(!SameClient(xsmpOwner,Group(owner))) {
        SpinLockRelease(&lock);
        return -1;
    }
    if(current<0 || strcmp(operations[current].id,id) ||
       !admissionReady || !XsmpWaitingLocked(operations[current])) {
        SpinLockRelease(&lock);
        return -2;
    }
    auto& op=operations[current];
    if(op.xsmpAction==BROOK_SHUTDOWN_XSMP_PREPARE && disposition==BROOK_SHUTDOWN_XSMP_PREPARED) {
        op.xsmpAction=BROOK_SHUTDOWN_XSMP_COMMIT;
        op.xsmpDeadline=ApicTickCount()+XsmpCommitWaitMs;
    }else if(op.xsmpAction==BROOK_SHUTDOWN_XSMP_PREPARE && disposition==BROOK_SHUTDOWN_XSMP_VETO) {
        op.cancel=true;
    }else if(op.xsmpAction==BROOK_SHUTDOWN_XSMP_COMMIT &&
             disposition==BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT &&
             !op.xsmpCommitClaimed && ApicTickCount()<op.xsmpDeadline) {
        // Serialize the irreversible protocol send against desktop cancel
        // and force, which both take this same lock.
        op.xsmpCommitClaimed=true;
    }else if(op.xsmpAction==BROOK_SHUTDOWN_XSMP_COMMIT &&
             disposition==BROOK_SHUTDOWN_XSMP_DELIVERED && op.xsmpCommitClaimed) {
        op.xsmpAction=BROOK_SHUTDOWN_XSMP_IDLE;
    }else {
        SpinLockRelease(&lock);
        return -22;
    }
    SpinLockRelease(&lock);
    if(disposition==BROOK_SHUTDOWN_XSMP_VETO)KLog("shutdown: X11 session client cancelled the request");
    CompositorMarkDirty();
    CompositorWake();
    return 0;
}

void ShutdownConfigure() {
    PlatformPowerConfigure();
    if (auto* file=VfsOpen("/etc/shutdown-force-close-seconds",VFS_O_STREAM)) {
        char text[5]{};uint64_t offset=0;
        const int count=VfsRead(file,text,sizeof(text),&offset);
        uint32_t seconds=0;int i=0;bool valid=count>0;
        for(;i<count&&text[i]>='0'&&text[i]<='9';++i)seconds=seconds*10+uint32_t(text[i]-'0');
        valid=valid&&i>0&&(i==count||text[i]=='\n')&&seconds<=600;
        if(valid)closeForceMs=uint64_t(seconds)*1000;
        VfsRelease(file);
    }
    if (auto* file=VfsOpen("/etc/restart-prompt-seconds",VFS_O_STREAM)) {
        char text[5]{};uint64_t offset=0;
        const int count=VfsRead(file,text,sizeof(text),&offset);
        if (count>0) restartTimeout=RestartTimeoutSeconds(text,uint32_t(count));
        VfsRelease(file);
    }
#if defined(BROOK_EFI_SHUTDOWN_TEST)
    char injection[2]{};
    if(FwCfgReadFile("opt/brook/usb-reset-inject",injection,sizeof(injection))==1 && injection[0]=='1') {
        UsbBootReportReset(platform::IntelVendor,platform::LynxPointLpXhciDevice,static_cast<uint32_t>(XhciResetPhase::ExistingReset),
            static_cast<uint32_t>(XhciResetError::Timeout),2,0x11,0x11,true,10002);
        SerialPuts("USB_BOOT_RESET_TEST_INJECTED\n");
    }
#endif
    if(ReadShutdownOptIn("/etc/efi-poweroff"))
        SerialPrintf("efi-runtime: power-off opt-in %s\n",PlatformPowerEnableEfi()?"enabled":"unavailable");
    const auto& plan=PlatformPowerGetPlan();powerOff=plan.CanPowerOff();powerRestart=plan.CanReset();
    usbBootRecovery.enabled=ReadShutdownOptIn("/etc/usb-boot-poweroff");
    acRecovery.enabled=ReadShutdownOptIn("/etc/ac-loss-poweroff");
}
void ShutdownReportAcSource(AcPowerSource source) {
    SpinLockAcquire(&lock);
    const uint64_t now=ApicTickCount();
    const uint64_t elapsed=now-acRecovery.sampledAt;
    if(acRecovery.sampled && elapsed<AcSampleIntervalMs) {
        SpinLockRelease(&lock);
        return;
    }
    if(!acRecovery.sampled || elapsed>AcSampleFreshMs || acRecovery.source!=AcPowerSource::Offline)
        acRecovery.offlineSince=now;
    acRecovery.sampled=true;
    acRecovery.sampledAt=now;
    acRecovery.source=source;
    if(source==AcPowerSource::Online)acRecovery.seenOnline=true;
    if(source==AcPowerSource::Offline && acRecovery.seenOnline &&
       now-acRecovery.offlineSince>=AcOfflineConfirmMs &&
       acRecovery.enabled && workerStarted && powerOff && !acRecovery.requested){
        acRecovery.requested=true;
        acRecovery.dispatch=true;
    }
    SpinLockRelease(&lock);
}
ShutdownAcStatus ShutdownGetAcStatus() {
    SpinLockAcquire(&lock);
    const auto age=acRecovery.sampled?ApicTickCount()-acRecovery.sampledAt:~uint64_t{0};
    const auto source=age<=AcSampleFreshMs?acRecovery.source:AcPowerSource::Unknown;
    const bool shutdownActive=irreversible || (current>=0 && Active(operations[current].phase));
    const bool ready=acRecovery.enabled && workerStarted && powerOff &&
        source==AcPowerSource::Online && !acRecovery.requested && !shutdownActive;
    const ShutdownAcStatus status{source,acRecovery.enabled,ready,acRecovery.requested,age};
    SpinLockRelease(&lock);
    return status;
}
ShutdownPowerCapabilities ShutdownGetPowerCapabilities() {
    const auto& plan=PlatformPowerGetPlan();
    return {workerStarted,powerRestart,powerOff,plan.ResetMethod(),plan.PowerOffMethod(),plan.ResetReason(),plan.PowerOffReason()};
}
void ShutdownStart() {
    // High priority: the worker mostly sleeps, but escalation deadlines and
    // Cancel must not wait behind the CPU-bound processes it is stopping.
    auto* worker=KernelThreadCreate("shutdown",Worker,nullptr,1);
    if(worker){if(PlatformPowerGetPlan().efiEntry)worker->cpuAffinity=0;workerStarted=true;SchedulerAddProcess(worker);}
}
bool ShutdownLaunchAllowed() {
    SpinLockAcquire(&lock);const bool result=!irreversible&&(current<0||!Active(operations[current].phase)||(operations[current].phase==Phase::Prompting || operations[current].phase==Phase::CheckingTrial));SpinLockRelease(&lock);return result;
}
namespace {
void HandleShutdownCommand(const char* id,const char* verb,char state[24],int* error,
                           bool automatic,bool acLoss,ShutdownOrigin origin,bool authenticated=false,
                           RestartTrialChoice trialRequest=RestartTrialChoice::Default) {
    const bool fromBridge=origin==ShutdownOrigin::Bridge,powerMenu=origin==ShutdownOrigin::PowerMenu;
    bool started=false;
    *error=0;bool admitted=false;int found=-1,empty=-1;char supersededId[33]{};
    const bool forceRestart=!strcmp(verb,"restart_force");
    const bool bootUpdate=!strcmp(verb,"restart_boot");
    const bool softwareUpdate=!strcmp(verb,"restart_software");
    const bool agentRestart=!strcmp(verb,"restart");
    const bool restart=agentRestart || forceRestart || bootUpdate || softwareUpdate;
    const bool start=!strcmp(verb,"shutdown") || restart;
    const RestartReason reason=bootUpdate ? RestartReason::BootUpdate :
        softwareUpdate ? RestartReason::SoftwareUpdate : fromBridge ? RestartReason::Agent : RestartReason::None;
    const bool probeTrial=powerMenu && restart && BootStickBootedTrial();
    const bool promptEligible=fromBridge && (agentRestart || bootUpdate);
    const bool desktop=promptEligible && WmIsActive() && ShellServiceHasSession() && CompositorGetPhysFb(nullptr);
    SpinLockAcquire(&lock);
    for(int i=0;i<64;++i){if(operations[i].id[0]&&!strcmp(operations[i].id,id))found=i;else if(!operations[i].id[0]&&empty<0)empty=i;}
    const bool forceApps=!strcmp(verb,"force_apps");
    const char* result=nullptr;
    // One rule on every machine (restart_trial_policy.h): bridge and lifecycle
    // restarts carry a trial choice; only an authenticated operator confirms.
    RestartTrialChoice trial=RestartTrialChoice::Fallback;
    if(restart && (fromBridge || origin==ShutdownOrigin::Lifecycle) &&
       ResolveRestartTrialChoice(trialRequest,fromBridge&&authenticated,trial)){result="forbidden";*error=-1;}
    if(result){}
    else if(start&&found>=0&&(operations[found].restart!=restart ||
        (restart && (operations[found].reason!=reason || operations[found].forceRestart!=forceRestart)))){result="conflict";*error=-22;}
    else if(start&&found<0) {
        // A forced restart takes over a request that is still reversible (prompting or
        // closing apps) instead of being refused busy: the stuck request's ID may be lost
        // (int30j), and the operator already chose to lose unsaved work.
        const bool takeover=forceRestart&&workerStarted&&powerRestart&&current>=0&&!irreversible&&empty>=0&&
            (operations[current].phase==Phase::CheckingTrial||operations[current].phase==Phase::Prompting||
             operations[current].phase==Phase::Closing);
        Operation* stuck=takeover?&operations[current]:nullptr;
        if(!workerStarted||(restart&&!powerRestart)){result="unsupported";*error=-95;}
        else if(!takeover&&current>=0&&(Active(operations[current].phase)||irreversible)){result="busy";*error=-16;}
        else if(empty<0){result="full";*error=-28;}
        else {
            const bool stuckClosing=stuck&&stuck->phase==Phase::Closing;
            const uint64_t stuckSince=stuckClosing?stuck->closingSince:0;
            if(stuck) {
                // cancel stops the worker acting on the old index mid-iteration (it checks
                // cancel under this lock before any irreversible step); admission stays closed.
                stuck->cancel=true;stuck->superseded=true;
                if(stuck->phase==Phase::Prompting||stuck->phase==Phase::CheckingTrial)stuck->prompt.Choose(RestartDecision::Rejected);
                stuck->phase=Phase::Cancelled;
                memcpy(supersededId,stuck->id,33);
            }
            found=empty;auto& op=operations[found];memcpy(op.id,id,33);op.restart=restart;
            op.reason=restart ? reason : RestartReason::None;
            op.forceRestart=forceRestart;
            op.trial=restart?trial:RestartTrialChoice::Fallback;
            op.keepTrial=op.trial==RestartTrialChoice::Keep;
            op.keepChecked=false;
            op.confirmTrial=op.trial==RestartTrialChoice::Confirm;
            op.prompt.Begin(ApicTickCount(),restartTimeout,desktop,forceRestart);
            if(probeTrial||op.confirmTrial)op.phase=Phase::CheckingTrial;
            else if(op.prompt.decision==RestartDecision::Prompting)op.phase=Phase::Prompting;
            else BeginClosing(op);
            if (fromBridge && (bootUpdate || softwareUpdate) && restartPending!=RestartReason::BootUpdate)
                restartPending=reason;
            op.automatic=automatic;op.acLoss=acLoss;op.origin=origin;started=true;
            // A takeover of a stuck request, and a fresh authenticated force
            // restart (the only one that auto-commits), escalate at once; the
            // stuck request's spent close grace carries over. A confirm request
            // escalates after the worker accepted the trial.
            if((stuck || (forceRestart&&automatic))&&op.phase==Phase::Closing)
                ArmForcedRestart(op,stuckClosing,stuckSince);
            // Admission closes under the launch/job locks before the worker can
            // observe this operation. Already dispatched work is awaited.
            current=found;closeCaptured=false;guiRemaining=0;windowOwnerCount=0;admissionReady=false;admitted=op.phase==Phase::Closing;
            windowless.Reset();memset(&blockerReport,0,sizeof(blockerReport));
        }
    }else if(!start&&!forceApps&&strcmp(verb,"power_status")&&strcmp(verb,"cancel")&&strcmp(verb,"commit")&&
             strcmp(verb,"retry")&&strcmp(verb,"force_power_off")&&strcmp(verb,"force_restart")){result="unsupported";*error=-95;}
    if(!result&&found<0){result="missing";*error=-2;}
    if(!result) {
        auto& op=operations[found];
        if(forceApps && (!op.forceRequested || op.autoForced)) {
            if(current!=found || !CanForceAppsLocked(op)){result="not_ready";*error=-16;}
            else {
                if(op.autoForced){op.nextForceSignal=ApicTickCount();op.forceDispatched=false;}
                op.forceRequested=true;op.autoForced=false;
            }
        }
        if(!strcmp(verb,"cancel")) {
            if(op.phase==Phase::CheckingTrial || op.phase==Phase::Prompting) {
                op.prompt.Choose(RestartDecision::Rejected);
                op.phase=Phase::Rejected;
            } else if(op.phase==Phase::Closing) op.cancel=true;
            else if(op.phase!=Phase::Cancelled && op.phase!=Phase::Rejected){result="too_late";*error=-16;}
        }
        // After a failed checked shutdown the services are gone and the
        // write barrier stays closed; only these explicit actions remain.
        if(!strcmp(verb,"retry")) {
            if(current==found&&op.phase==Phase::Failed&&op.syncFailed&&irreversible){op.phase=Phase::Syncing;op.retry=true;op.error=0;}
            else {result="not_ready";*error=-16;}
        }
        const bool forceReset=!strcmp(verb,"force_restart");
        if(forceReset || !strcmp(verb,"force_power_off")) {
            if(forceReset&&current==found&&op.phase==Phase::Closing&&op.restart&&!op.cancel&&powerRestart) {
                // While still closing, escalate the app drain. The request
                // continues through the checked restart, including final sync.
                op.forceRequested=true;op.forceClosingRestart=true;op.automatic=true;
            } else if(current==found&&op.phase==Phase::Failed&&irreversible&&(forceReset?(powerRestart || PlatformPowerGetPlan().CanForceEfiRestart()):powerOff)) {
                op.phase=Phase::Committing;op.forced=true;op.forcedReset=forceReset;op.error=0;
            }
            else if(!forceReset || !op.forceClosingRestart || op.cancel ||
                    op.phase==Phase::Cancelled || op.phase==Phase::Failed) {
                result="not_ready";*error=-16;
            }
        }
        if(!strcmp(verb,"commit")) {if(op.phase==Phase::Ready||op.phase==Phase::Committing) {
                if(op.restart?powerRestart:powerOff)op.commit=true;
                else {result="ready";*error=-95;}
            }else {result="not_ready";*error=-16;}}
        if(!result){result=Name(op.phase);*error=op.error;}
    }
    unsigned i=0;while(result[i]&&i<23){state[i]=result[i];++i;}state[i]=0;SpinLockRelease(&lock);
    if(started) {
        // The origin decides the close policy; log it so a trial log shows which applied.
        if(ShutdownOriginInteractive(origin)||!closeForceMs)
            KLog("shutdown: request %s %s from %s; apps close on request only (no automatic force close)",
                 id,restart?"restart":"shutdown",ShutdownOriginName(origin));
        else KLog("shutdown: request %s %s from %s; apps still open after %u s are force closed",
                  id,restart?"restart":"shutdown",ShutdownOriginName(origin),unsigned(closeForceMs/1000));
    }
    if(supersededId[0])KLog("shutdown: forced restart %s took over stuck request %s",id,supersededId);
    if(admitted) {
        if (forceRestart) KLog("restart: operator forced prompt bypass");
        WmSetLaunchInhibited(true);DebugJobsSetLaunchInhibited(true);
        SpinLockAcquire(&lock);admissionReady=true;SpinLockRelease(&lock);
    }
    CompositorMarkDirty();CompositorWake();
}
void RequestDesktopPower(bool restart,bool acLoss,ShutdownOrigin origin) {
    char id[33];const auto n=__atomic_add_fetch(&desktopSequence,1ULL,__ATOMIC_RELAXED);
    for(unsigned i=0;i<32;++i)id[i]=i<16?'d':"0123456789abcdef"[(n>>((31-i)*4))&15];id[32]=0;
    char state[24];int error;HandleShutdownCommand(id,restart?"restart":"shutdown",state,&error,true,acLoss,origin);
    if(error)__atomic_store_n(&desktopNotice,error==-95?"Requested power transition is unavailable on this machine":"Another shutdown operation is pending",__ATOMIC_RELEASE);
    else __atomic_store_n(&desktopNotice,static_cast<const char*>(nullptr),__ATOMIC_RELEASE);
}
}
const char* ShutdownOriginName(ShutdownOrigin origin) {
    switch(origin) {
    case ShutdownOrigin::System:return "system";
    case ShutdownOrigin::PowerMenu:return "power_menu";
    case ShutdownOrigin::Notice:return "restart_notice";
    case ShutdownOrigin::BuildPopup:return "build_popup";
    case ShutdownOrigin::Console:return "console";
    case ShutdownOrigin::Bridge:return "bridge";
    case ShutdownOrigin::Lifecycle:return "lifecycle";
    case ShutdownOrigin::AcLoss:return "ac_loss";
    }return "system";
}
void ShutdownCommand(const char* id,const char* verb,char state[24],int* error) {
    // Lifecycle: unauthenticated, never auto-commits, keeps a running trial.
    HandleShutdownCommand(id,verb,state,error,false,false,ShutdownOrigin::Lifecycle);
}
void ShutdownCommandFrom(const char* id,const char* verb,char state[24],int* error,ShutdownOrigin origin) {
    HandleShutdownCommand(id,verb,state,error,false,false,origin);
}
void ShutdownBridgeCommand(const char* id,const char* verb,char state[24],int* error, bool authenticated,
                           RestartTrialChoice trial) {
    // Automatic commit still requires the worker to reach Ready through app
    // drain, service stop and final sync (restart_trial_policy.h).
    const bool automatic=RestartAutoCommits(!strcmp(verb,"restart_force"),true,authenticated);
    HandleShutdownCommand(id,verb,state,error,automatic,false,ShutdownOrigin::Bridge,authenticated,trial);
}
void ShutdownDesktopRequest(bool restart,ShutdownOrigin origin) {RequestDesktopPower(restart,false,origin);}
void ShutdownRestartFromPowerMenu() {RequestDesktopPower(true,false,ShutdownOrigin::PowerMenu);}

ShutdownRestartStatus ShutdownRestartPromptStatus(const char* requestId) {
    SpinLockAcquire(&lock);
    int slot=current;
    if (requestId) {
        slot=-1;
        for (int i=0;i<64;++i)
            if (operations[i].id[0] && !strcmp(operations[i].id,requestId)) {slot=i;break;}
    }
    ShutdownRestartStatus status{restartPending,RestartDecision::Bypassed,0,0,
        restartPending!=RestartReason::None,false,false,{},RestartTrialChoice::Default};
    if (slot>=0 && operations[slot].restart && (requestId || operations[slot].phase==Phase::Prompting)) {
        const auto& op=operations[slot];
        status.reason=op.reason;
        status.decision=op.prompt.decision;
        status.remainingSeconds=op.prompt.Remaining(ApicTickCount());
        status.token=uint32_t(slot)+1;
        status.automatic=op.automatic;
        status.trialChoice=op.trialChoice;
        status.trial=op.trial;
        memcpy(status.previousBuild,op.previousBuild,sizeof(status.previousBuild));
    }
    SpinLockRelease(&lock);
    return status;
}
void ShutdownRestartPending(RestartReason reason) {
    SpinLockAcquire(&lock);
    if (restartPending!=RestartReason::BootUpdate) restartPending=reason;
    const auto pending = restartPending;
    SpinLockRelease(&lock);
    // Every pending restart is announced through the system notifications
    // (on the shell output), as well as the taskbar's restart entry.
    if (pending != RestartReason::None) {
        const SystemNotice update{0x52535441u, SystemNoticeSeverity::Warning,
            {0,2,"Brook","Restart needed","Restart to finish installing the update",{"Restart now","Later"}},
            [](uint32_t action){if (!action) ShutdownRestartPendingNow();}};
        const SystemNotice agent{0x52535441u, SystemNoticeSeverity::Warning,
            {0,2,"Brook","Restart needed","Restart to apply the changes an agent staged",{"Restart now","Later"}},
            [](uint32_t action){if (!action) ShutdownRestartPendingNow();}};
        SystemNoticePublish(pending == RestartReason::Agent ? agent : update);
    }
    CompositorMarkDirty();CompositorWake();
}
void ShutdownRestartPendingNow() {
    SpinLockAcquire(&lock);const auto reason=restartPending;SpinLockRelease(&lock);
    if (reason!=RestartReason::None) RequestDesktopPower(true,false,ShutdownOrigin::Notice);
}
void ShutdownRestartPromptChoose(uint32_t token,bool restart,bool keepTrial) {
    bool proceed=false;
    SpinLockAcquire(&lock);
    if (current>=0 && uint32_t(current)+1==token) {
        auto& op=operations[current];
        if (op.phase==Phase::Prompting &&
            op.prompt.Choose(restart?RestartDecision::Accepted:RestartDecision::Rejected)) {
            if (restart) {
                op.keepTrial=op.trialChoice && keepTrial;
                BeginClosing(op);
                op.automatic=true;
                proceed=true;
            } else {
                op.phase=Phase::Rejected;
            }
        }
    }
    SpinLockRelease(&lock);
    if (proceed) {
        WmSetLaunchInhibited(true);DebugJobsSetLaunchInhibited(true);
        SpinLockAcquire(&lock);admissionReady=true;SpinLockRelease(&lock);
    }
    CompositorMarkDirty();CompositorWake();
}
void ShutdownDesktopCancel() {
    char id[33]{};SpinLockAcquire(&lock);if(current>=0)memcpy(id,operations[current].id,33);SpinLockRelease(&lock);
    if(id[0]){char state[24];int error;ShutdownCommand(id,"cancel",state,&error);if(!error)__atomic_store_n(&desktopNotice,static_cast<const char*>(nullptr),__ATOMIC_RELEASE);}
}
void ShutdownDesktopForceApps() {
    char id[33]{};SpinLockAcquire(&lock);if(current>=0)memcpy(id,operations[current].id,33);SpinLockRelease(&lock);
    if(id[0]){char state[24];int error;ShutdownCommand(id,"force_apps",state,&error);}
}
void ShutdownDesktopRetry() {
    char id[33]{};SpinLockAcquire(&lock);if(current>=0)memcpy(id,operations[current].id,33);SpinLockRelease(&lock);
    if(id[0]){char state[24];int error;ShutdownCommand(id,"retry",state,&error);
        if(!error)SerialPrintf("shutdown: request=%s retry requested\n",id);}
}
void ShutdownDesktopForcePowerOff() {
    char id[33]{};SpinLockAcquire(&lock);if(current>=0)memcpy(id,operations[current].id,33);SpinLockRelease(&lock);
    if(id[0]){char state[24];int error;ShutdownCommand(id,"force_power_off",state,&error);
        if(!error)SerialPrintf("shutdown: request=%s forced power off requested\n",id);}
}
void ShutdownDesktopForceRestart() {
    char id[33]{};SpinLockAcquire(&lock);if(current>=0)memcpy(id,operations[current].id,33);SpinLockRelease(&lock);
    if(id[0]){char state[24];int error;ShutdownCommand(id,"force_restart",state,&error);
        if(!error)SerialPrintf("shutdown: request=%s forced restart requested\n",id);}
}
ShutdownFailureActions ShutdownDesktopFailureActions() {
    SpinLockAcquire(&lock);ShutdownFailureActions actions{};
    if(current>=0&&operations[current].phase==Phase::Failed&&irreversible) {
        actions.failed=true;actions.retry=operations[current].syncFailed;actions.forcePowerOff=powerOff;
        actions.forceRestart=powerRestart || PlatformPowerGetPlan().CanForceEfiRestart();
    }
    SpinLockRelease(&lock);return actions;
}
uint32_t ShutdownFailureGeneration() {
    return __atomic_load_n(&failureGeneration,__ATOMIC_ACQUIRE);
}
bool ShutdownCanForceApps(const char* id) {
    SpinLockAcquire(&lock);
    const bool result=current>=0 && (!id || !strcmp(operations[current].id,id)) &&
        CanForceAppsLocked(operations[current]);
    SpinLockRelease(&lock);
    return result;
}
bool ShutdownCanForceRestart(const char* id) {
    SpinLockAcquire(&lock);
    const auto* op=current>=0 ? &operations[current] : nullptr;
    const bool result=op && !strcmp(op->id,id) &&
        ((op->phase==Phase::Closing && op->restart && !op->cancel && powerRestart) ||
         (op->phase==Phase::Failed && irreversible && (powerRestart || PlatformPowerGetPlan().CanForceEfiRestart())));
    SpinLockRelease(&lock);
    return result;
}
// Failed: what the user can still do. Strings stay within the launcher
// notice and the shell model's 128-byte status text.
static const char* DescribeFailure(bool restart,bool syncFailed,int error) {
    if(!syncFailed)return powerOff?"Power off did not complete. Force power off, or power off manually.":
        restart?"Restart did not complete. Reset or power off manually.":"Power off did not complete. Power off manually.";
    if(powerOff)return error==-5?(restart?"Restart failed: could not save data (I/O error). Retry or force power off.":
                                      "Shutdown failed: could not save data (I/O error). Retry or force power off."):
        restart?"Restart failed: could not save data. Retry or force power off.":"Shutdown failed: could not save data. Retry or force power off.";
    return error==-5?(restart?"Restart failed: could not save data (I/O error). Retry or power off manually.":
                          "Shutdown failed: could not save data (I/O error). Retry or power off manually."):
        restart?"Restart failed: could not save data. Retry or power off manually.":"Shutdown failed: could not save data. Retry or power off manually.";
}
static const char* DescribePhase(Phase phase,bool restart,bool live=false,bool cancelling=false,
                                 bool syncFailed=false,int error=0) {
    // live: this is the current request, so the worker's detailed status applies.
    if(phase==Phase::Closing&&cancelling)return "Cancelling - reopening the desktop";
    if(live&&(phase==Phase::Closing||phase==Phase::Services||phase==Phase::Cleanup)&&blockerReport.status[0])return blockerReport.status;
    switch(phase) {
    case Phase::CheckingTrial:return "Checking the trial build";
    case Phase::Prompting:return "Waiting for restart confirmation";
    case Phase::Rejected:return "Restart rejected";
    case Phase::Closing:return "Closing apps - resolve save dialogs, or Cancel";
    case Phase::Services:return "Stopping desktop services";
    case Phase::Cleanup:return "Waiting for process cleanup";
    case Phase::Syncing:return "Saving filesystem changes";
    case Phase::Ready:return restart?"Ready to restart":powerOff?"Ready to power off":"Safe to power off manually";
    case Phase::Committing:return "Power transition";
    case Phase::Failed:return DescribeFailure(restart,syncFailed,error);
    case Phase::Cancelled:return "Shutdown cancelled";
    default:return "Unknown shutdown request";
    }
}
const char* ShutdownRequestStatus(const char* id) {
    Phase phase=Phase::Empty;bool restart=false,live=false,cancelling=false,syncFailed=false;int error=0;
    SpinLockAcquire(&lock);
    for(int i=0;i<64;++i){const auto& op=operations[i];if(op.id[0]&&!strcmp(op.id,id)){phase=op.phase;restart=op.restart;live=i==current;cancelling=op.cancel;syncFailed=op.syncFailed;error=op.error;break;}}
    SpinLockRelease(&lock);return DescribePhase(phase,restart,live,cancelling,syncFailed,error);
}
bool ShutdownActiveRequest(char id[33],bool* restart) {
    SpinLockAcquire(&lock);
    const bool found=current>=0&&(Active(operations[current].phase)||operations[current].phase==Phase::Failed);
    if(found){memcpy(id,operations[current].id,33);if(restart)*restart=operations[current].restart;}
    else id[0]=0;
    SpinLockRelease(&lock);
    return found;
}
ShutdownRequestInfo ShutdownRequestOrigin(const char* id) {
    ShutdownRequestInfo info{false,ShutdownOrigin::System,0};
    SpinLockAcquire(&lock);
    for(int i=0;i<64;++i){const auto& op=operations[i];if(op.id[0]&&!strcmp(op.id,id)){
        info.found=true;info.origin=op.origin;info.autoForceSeconds=AutoForceLocked(op)?uint32_t(closeForceMs/1000):0;break;}}
    SpinLockRelease(&lock);
    return info;
}
void ShutdownRequestBlockers(const char* id,ShutdownBlockerReport* out) {
    memset(out,0,sizeof(*out));
    Phase phase=Phase::Empty;bool restart=false,live=false,cancelling=false,syncFailed=false;int error=0;
    SpinLockAcquire(&lock);
    for(int i=0;i<64;++i){const auto& op=operations[i];if(op.id[0]&&!strcmp(op.id,id)){phase=op.phase;restart=op.restart;live=i==current;cancelling=op.cancel;syncFailed=op.syncFailed;error=op.error;break;}}
    const bool detailed=live&&!cancelling&&(phase==Phase::Closing||phase==Phase::Services||phase==Phase::Cleanup)&&blockerReport.status[0];
    if(detailed)memcpy(out,&blockerReport,sizeof(*out));
    else {
        const char* stage=phase==Phase::Closing&&cancelling?"cancelling":Name(phase);
        unsigned i=0;while(stage[i]&&i+1<sizeof(out->stage)){out->stage[i]=stage[i];++i;}
        const char* text=DescribePhase(phase,restart,false,cancelling,syncFailed,error);
        i=0;while(text[i]&&i+1<sizeof(out->status)){out->status[i]=text[i];++i;}
    }
    out->status[sizeof(out->status)-1]=0;
    SpinLockRelease(&lock);
}
const char* ShutdownDesktopStatus() {
    SpinLockAcquire(&lock);const auto phase=current<0?Phase::Empty:operations[current].phase;
    const bool restart=current>=0&&operations[current].restart,cancelling=current>=0&&operations[current].cancel;
    const bool syncFailed=current>=0&&operations[current].syncFailed;const int error=current>=0?operations[current].error:0;SpinLockRelease(&lock);
    if(phase!=Phase::Empty&&phase!=Phase::Cancelled&&phase!=Phase::Rejected)return DescribePhase(phase,restart,true,cancelling,syncFailed,error);
    const auto* notice=__atomic_load_n(&desktopNotice,__ATOMIC_ACQUIRE);return notice?notice:"Applications";
}
bool ShutdownReadyForManualPowerOff() {
    SpinLockAcquire(&lock);
    const bool ready = current >= 0 && operations[current].phase == Phase::Ready &&
                       !operations[current].restart && !powerOff;
    SpinLockRelease(&lock);
    return ready;
}
void ShutdownCompositorPoll() {
    SpinLockAcquire(&lock);const int selected=current;const bool closing=selected>=0&&
        operations[selected].phase==Phase::Closing&&!operations[selected].cancel&&
        admissionReady&&!XsmpWaitingLocked(operations[selected]);
    if(closing)closePolling=true;
    const bool capture=closing&&!closeCaptured;SpinLockRelease(&lock);if(!closing)return;
    WmDebugWindow windows[WM_MAX_WINDOWS];uint64_t tick=0;const auto count=WmSnapshotDebugWindows(windows,WM_MAX_WINDOWS,&tick);
    if(capture){closeCount=0;closeClientCount=0;}
    // Retry only previously admitted closes. New dialogs from the same client
    // must remain available for save/cancel decisions.
    uint32_t kept=0;
    for(uint32_t i=0;i<closeCount;++i)if(!closeTargets[i].sent)closeTargets[kept++]=closeTargets[i];
    closeCount=kept;
    const uint32_t seenBefore=closeClientCount;
    for(uint32_t i=0;i<count;++i) {
        const auto& w=windows[i];if(w.providerKernel||!w.focusable)continue;
        auto identity=WindowClient(w);
        bool known=false;for(uint32_t j=0;j<seenBefore;++j)if(SameClient(closeClients[j],identity))known=true;
        if(known||(!capture&&(!identity.pid||!identity.incarnation)))continue;
        if(closeCount==WM_MAX_WINDOWS||closeClientCount==MAX_PROCESSES)continue; // fail closed on finite tracking capacity
        closeTargets[closeCount++]={w.id,w.incarnation,false};
        bool added=false;for(uint32_t j=seenBefore;j<closeClientCount;++j)if(SameClient(closeClients[j],identity))added=true;
        if(!added)closeClients[closeClientCount++]=identity;
    }
    for(uint32_t i=0;i<closeCount;++i)if(!closeTargets[i].sent) {
        WmDebugWindow result{};uint32_t method=0;auto& target=closeTargets[i];
        const int error=WmApplyDebugAction(target.id,target.incarnation,WmDebugAction::Close,0,&result,&method);
        if(error!=-11)target.sent=true;
    }
    uint32_t remaining=0,owners[MaxWindowOwners];uint32_t ownerCount=0;
    for(uint32_t i=0;i<count;++i)if(!windows[i].providerKernel&&windows[i].focusable) {
        ++remaining;
        // contentPid: the X11 client behind the shared Xwayland (brook-xwm reports it).
        const uint32_t ids[3]={windows[i].clientPid,windows[i].providerPid,windows[i].contentPid};
        for(const uint32_t pid:ids){if(!pid)continue;bool seen=false;for(uint32_t j=0;j<ownerCount;++j)if(owners[j]==pid)seen=true;if(!seen&&ownerCount<MaxWindowOwners)owners[ownerCount++]=pid;}
    }
    SpinLockAcquire(&lock);closePolling=false;if(current==selected&&operations[selected].phase==Phase::Closing){closeCaptured=true;guiRemaining=remaining;
        memcpy(windowOwners,owners,ownerCount*sizeof(owners[0]));windowOwnerCount=ownerCount;}SpinLockRelease(&lock);
}
}
