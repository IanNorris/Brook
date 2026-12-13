#include <cassert>
#include <cstdio>
#include "ac_shutdown_record.h"
#include "../../kernel/src/shutdown.cpp"
namespace {
void TestAcShutdownRecord() {
    using namespace brook;
    struct Disk {
        uint8_t sectors[2][AcShutdownSectorBytes]{};
        unsigned reads=0,failRead=0;
        bool torn=false,failFlush=false;
        bool read(unsigned slot,uint8_t* out) {
            if(++reads==failRead)return false;
            memcpy(out,sectors[slot],AcShutdownSectorBytes);return true;
        }
        bool write(unsigned slot,const uint8_t* in) {
            memcpy(sectors[slot],in,torn?24:AcShutdownSectorBytes);return !torn;
        }
        bool flush(){return !failFlush;}
    } disk;
    constexpr char oldBoot[]="11111111111111111111111111111111";
    constexpr char newBoot[]="22222222222222222222222222222222";
    AcShutdownSelection selection{};
    assert(!AcShutdownWrite(disk,"00000000000000000000000000000000"));
    assert(AcShutdownRead(disk,selection) && selection.newest<0);
    assert(AcShutdownWrite(disk,oldBoot));
    disk.torn=true;
    assert(!AcShutdownWrite(disk,newBoot));
    assert(AcShutdownRead(disk,selection) && selection.newest==0 && selection.latest.sequence==1);
    assert(selection.kind[1]==AcShutdownSlotKind::Torn && !strcmp(selection.latest.bootId,oldBoot));
    disk.torn=false;
    assert(AcShutdownWrite(disk,newBoot));
    assert(AcShutdownRead(disk,selection) && selection.newest==1 && selection.latest.sequence==2);
    assert(!strcmp(selection.latest.bootId,newBoot));
    disk.sectors[0][0]=0xff;
    assert(!AcShutdownWrite(disk,oldBoot));
    memcpy(disk.sectors[0],disk.sectors[1],AcShutdownSectorBytes);
    assert(!AcShutdownRead(disk,selection) && !AcShutdownWrite(disk,oldBoot));
    Disk missingRead{};missingRead.failRead=3;
    assert(!AcShutdownWrite(missingRead,oldBoot));
    Disk failedFlush{};failedFlush.failFlush=true;
    assert(!AcShutdownWrite(failedFlush,oldBoot) && failedFlush.reads==2);
}
struct Yield {};
bool launched=true,jobsAllowed=true,jobsBusy=false,dispatching=false,gate=false,canFreeze=true;
uint32_t births=0;unsigned closes=0,signals=0,syncs=0,freezes=0;
unsigned writebackStops=0,powerWrites=0;
unsigned orderlyWrites=0,manualOffPrepared=0;
uint64_t tick=0;
bool terminalSleeps=false,lastRestart=false;
brook::PlatformPowerPlan powerPlan;
bool writebackStopped=false;
int syncError=0;
bool trialBoot=false;
unsigned trialArms=0,trialWithdrawals=0;
int finalError=0,directFinalError=0;unsigned finalCalls=0,directFinalCalls=0;
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
unsigned largeFinalCalls=0;
#endif
brook::ProcessCleanupStatus cleanup{};
brook::Process serviceTasks[2]{};unsigned signalPid=0;
brook::Process appTasks[3]{};int signalLog[32]{};unsigned signalPids[32]{};unsigned signalCount=0;
brook::DebugTaskSnapshot census[4]{};unsigned censusCount=0;
brook::WmDebugWindow window{};bool visible=false;
void step(){try{brook::Worker(nullptr);}catch(Yield&){} }
void command(const char* id,const char* verb,const char* expected,int expectedError=0,
             decltype(&brook::ShutdownCommand) dispatch=brook::ShutdownCommand){char state[24];int error=123;dispatch(id,verb,state,&error);if(strcmp(state,expected)||error!=expectedError)std::fprintf(stderr,"power test %s: expected %s/%d got %s/%d\n",verb,expected,expectedError,state,error);assert(!strcmp(state,expected));assert(error==expectedError);}
[[maybe_unused]] void BridgeCommand(const char* id,const char* verb,char state[24],int* error) {
    brook::ShutdownBridgeCommand(id,verb,state,error);
}
[[maybe_unused]] void AuthenticatedBridgeCommand(const char* id,const char* verb,char state[24],int* error) {
    brook::ShutdownBridgeCommand(id,verb,state,error,true);
}
brook::RestartTrialChoice trialRequest=brook::RestartTrialChoice::Default;
[[maybe_unused]] void TrialBridgeCommand(const char* id,const char* verb,char state[24],int* error) {
    brook::ShutdownBridgeCommand(id,verb,state,error,false,trialRequest);
}
[[maybe_unused]] void AuthenticatedTrialBridgeCommand(const char* id,const char* verb,char state[24],int* error) {
    brook::ShutdownBridgeCommand(id,verb,state,error,true,trialRequest);
}
const char* id="11111111111111111111111111111111";
const char* second="22222222222222222222222222222222";
}
namespace brook {
Process* KernelThreadCreate(const char*,void(*)(void*),void*,uint8_t){return nullptr;}
void SchedulerAddProcess(Process*){}
extern "C" void SchedulerSleepMs(uint32_t ms){if(terminalSleeps && ms!=25)return;throw Yield{};}
uint32_t SchedulerSnapshotDebugTasks(DebugTaskSnapshot* out,uint32_t cap,uint32_t* total,uint64_t* begin,uint64_t* end){*total=censusCount;*begin=*end=0;for(unsigned i=0;i<censusCount&&i<cap;++i)out[i]=census[i];return censusCount;}
uint32_t SchedulerCountTasks(uint16_t pid,uint64_t incarnation){
    uint32_t count=0;
    for(unsigned i=0;i<censusCount;++i)
        if(census[i].tgid==pid&&census[i].groupIncarnation==incarnation&&census[i].state!=ProcessState::Terminated)++count;
    return count;
}
uint32_t SchedulerSetUserBirthClosed(bool closed){gate=closed;return births;}
void SchedulerUserBirthStatus(bool* closed,uint32_t* pending){*closed=gate;*pending=births;}
Process* SchedulerFindProcessReference(uint16_t pid){for(auto& p:serviceTasks)if(p.pid==pid){ProcessRef(&p);return &p;}for(auto& p:appTasks)if(p.pid==pid){ProcessRef(&p);return &p;}return nullptr;}
int ProcessSendSignal(Process* p,int signal,const SignalInfo*,const Process*){++signals;signalPid=p->pid;if(signalCount<32){signalLog[signalCount]=signal;signalPids[signalCount++]=p->pid;}return 0;}
void WmSetLaunchInhibited(bool inhibited){launched=!inhibited;}
bool WmLauncherDispatching(){return dispatching;}
void DebugJobsSetLaunchInhibited(bool inhibited){jobsAllowed=!inhibited;}
bool DebugJobsActive(){return jobsBusy;}
uint32_t WmSnapshotDebugWindows(WmDebugWindow* out,uint32_t,uint64_t* tick){*tick=0;if(visible){*out=window;return 1;}return 0;}
int WmApplyDebugAction(uint32_t target,uint64_t incarnation,WmDebugAction,uint32_t,WmDebugWindow*,uint32_t*){assert(target==window.id&&incarnation==window.incarnation);++closes;return 0;}
ProcessCleanupStatus ProcessGetCleanupStatus(){return cleanup;}
void FileObjectStopWriteback(){++writebackStops;writebackStopped=true;assert(!cleanup.liveUserAddressSpaces&&!cleanup.activeFinalizers);}
void Ext2StopWriteback(){assert(writebackStopped);}
bool BootStickBootedTrial(){return trialBoot;}
bool BootStickReadTrialPrevious(char (&label)[48]){
    assert(trialBoot);
    strcpy(label,"verified-build");
    return true;
}
int confirmResult=0;unsigned confirmCalls=0;
int BootStickConfirmRunningTrial(){assert(!gate && !writebackStopped);++confirmCalls;return confirmResult;}
// trialKeepState: what the live boot volume says (1 keepable, 0 confirmed or
// replaced since boot, <0 unreadable). keepSaveError: the final-sync write.
int trialKeepState=1,keepSaveError=0;unsigned keepStateCalls=0,keepSaveFailures=0;
int BootStickTrialKeepState(){
    // Checked while storage is live: before services stop or writeback ends.
    assert(!irreversible && operations[current].phase==Phase::Closing);
    ++keepStateCalls;return trialBoot?trialKeepState:0;
}
int BootStickSetTrialKeep(bool rearm){
    assert(writebackStopped && gate && operations[current].phase==Phase::Committing);
    if(rearm && keepSaveError){++keepSaveFailures;return keepSaveError;}
    if(rearm)++trialArms;else ++trialWithdrawals;
    return 0;
}
void PlatformPowerConfigure(){}
const PlatformPowerPlan& PlatformPowerGetPlan(){return powerPlan;}
bool PlatformPowerIssue(bool restart, bool forceWarm){
    assert(operations[current].forced && forceWarm==restart && writebackStopped && gate);
    ++powerWrites;lastRestart=restart;return true;
}
// The forced path after a failed sync (TPM fix 1c5231d3) keeps the old
// PlatformPowerIssue(restart, restart) contract; it only adds the TPM Shutdown.
bool PlatformPowerIssueForcedAfterFailedSync(bool restart){
    return PlatformPowerIssue(restart,restart);
}
bool PlatformPowerIssueOrderly(bool restart) {
    assert(!operations[current].forced && operations[current].phase==Phase::Committing);
    assert(writebackStopped && gate && !syncError && !directFinalError && !finalError);
    ++orderlyWrites;++powerWrites;lastRestart=restart;return true;
}
void PlatformPowerPrepareManualOff() {
    assert(!powerOff && !operations[current].restart && operations[current].phase==Phase::Syncing);
    assert(writebackStopped && gate && !syncError && !directFinalError && !finalError);
    assert(!ShutdownReadyForManualPowerOff());
    ++manualOffPrepared;
}
static bool logWritesStopped;
void KLogStopFileWrites(){logWritesStopped=true;}
bool DeviceCloseWrites(){assert(writebackStopped && logWritesStopped);++freezes;return canFreeze;}
void AudioStop(){}
void AudioPrepareShutdown(){}
void AudioSettingsFlush(){}
void HdaRuntimeShutdown(){}
int VfsSyncForShutdown(){++syncs;return syncError;}
int AhciSystemDirectFinalSync(){assert(writebackStopped && canFreeze && !syncError);++directFinalCalls;return directFinalError;}
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
bool SsdQemuInstallCloseReady(){return true;}
int AhciSystemQemuLargeDataFinalSync(){assert(writebackStopped && canFreeze && !syncError);++largeFinalCalls;return 0;}
#endif
int UsbSystemFinalSync(int error){return error;}
int WritableDesktopFinalSync(){assert(writebackStopped && canFreeze && !syncError);++finalCalls;return finalError;}
static bool promptDesktop;
bool WmIsActive(){return true;}
bool ShellServiceHasSession(){return promptDesktop;}
volatile uint32_t* CompositorGetPhysFb(uint32_t*){static uint32_t pixel;return promptDesktop?&pixel:nullptr;}
void CompositorMarkDirty(){}
void CompositorWake(){}
uint32_t SystemNoticePublish(const SystemNotice&){return 0;}
uint32_t FwCfgReadFile(const char*,void*,uint32_t){return 0;}
bool UsbBootReadReset(UsbBootResetReport&){return false;}
void SerialPrintf(const char*,...){}
void SerialPuts(const char*){}
void KLog(const char*,...){}
uint64_t ApicTickCount(){return tick;}
}
namespace {
using namespace brook;
void App(unsigned slot,uint16_t pid,const char* name,ProcessState state=ProcessState::Ready) {
    auto& c=census[slot];c={};c.pid=c.tgid=pid;c.incarnation=c.groupIncarnation=1000+pid;c.state=state;
    {unsigned i=0;for(;name[i]&&i+1<sizeof(c.name);++i)c.name[i]=name[i];c.name[i]=0;}
    auto& p=appTasks[slot];p.pid=pid;p.tgid=pid;p.incarnation=1000+pid;p.lifecycleRole=ProcessLifecycleRole::Application;p.state=state;p.sigMask=0;p.refCount=1;
}
bool Contains(const char* haystack,const char* needle) {
    for(;*haystack;++haystack){unsigned i=0;while(needle[i]&&haystack[i]==needle[i])++i;if(!needle[i])return true;}
    return !*needle;
}
void Show(const char* request,const char* stage,const char* text) {
    ShutdownBlockerReport r{};ShutdownRequestBlockers(request,&r);
    if(strcmp(r.stage,stage)||!Contains(r.status,text))std::fprintf(stderr,"escalation: expected %s/'%s' got %s/'%s'\n",stage,text,r.stage,r.status);
    assert(!strcmp(r.stage,stage));assert(Contains(r.status,text));assert(!strcmp(ShutdownRequestStatus(request),r.status));
}
// Workstation gen quickwins-25f0ea6a: the final sync failed with -5 and the
// desktop sat silent. The failure is named with its remaining actions; an
// explicit retry repeats only the final sync, and a forced power off is an
// explicit, single attempt.
void TestFailureRecovery() {
    current=-1;irreversible=false;acRecovery={};powerOff=true;powerRestart=true;
    cleanup={};births=0;gate=false;jobsBusy=false;dispatching=false;visible=false;censusCount=0;canFreeze=true;
    finalError=0;directFinalError=0;syncError=-5;
    const char* req="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const auto generation=ShutdownFailureGeneration();
    assert(!ShutdownDesktopFailureActions().failed);
    command(req,"shutdown","closing");ShutdownCompositorPoll();
    for(unsigned i=0;i<10&&operations[current].phase!=Phase::Failed;++i)step();
    command(req,"power_status","failed",-5);
    assert(ShutdownFailureGeneration()==generation+1);
    const char* ioText="Shutdown failed: could not save data (I/O error). Retry or force power off.";
    assert(!strcmp(ShutdownDesktopStatus(),ioText)&&!strcmp(ShutdownRequestStatus(req),ioText));
    {ShutdownBlockerReport r{};ShutdownRequestBlockers(req,&r);assert(!strcmp(r.stage,"failed")&&!strcmp(r.status,ioText));}
    auto actions=ShutdownDesktopFailureActions();assert(actions.failed&&actions.retry&&actions.forcePowerOff);
    assert(!ShutdownLaunchAllowed()&&!ShutdownCanForceApps(req));
    const unsigned syncsBefore=syncs,freezesBefore=freezes,stopsBefore=writebackStops,finalBefore=finalCalls;
    step();assert(syncs==syncsBefore); // never an implicit retry
    command("bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","retry","missing",-2);
    command(req,"retry","syncing");command(req,"retry","not_ready",-16);
    assert(!ShutdownDesktopFailureActions().failed&&!strcmp(ShutdownDesktopStatus(),"Saving filesystem changes"));
    step();command(req,"power_status","failed",-5);
    assert(syncs==syncsBefore+1&&freezes==freezesBefore&&writebackStops==stopsBefore&&finalCalls==finalBefore);
    assert(ShutdownFailureGeneration()==generation+2);
    // Other errors, restarts and a missing soft-off method change the advice.
    operations[current].error=-28;
    assert(!strcmp(ShutdownDesktopStatus(),"Shutdown failed: could not save data. Retry or force power off."));
    operations[current].error=-5;operations[current].restart=true;
    assert(!strcmp(ShutdownDesktopStatus(),"Restart failed: could not save data (I/O error). Retry or force power off."));
    operations[current].restart=false;powerOff=false;
    assert(!strcmp(ShutdownDesktopStatus(),"Shutdown failed: could not save data (I/O error). Retry or power off manually."));
    command(req,"force_power_off","not_ready",-16);
    assert(ShutdownDesktopFailureActions().retry&&!ShutdownDesktopFailureActions().forcePowerOff);
    powerOff=true;
    // Forced power off: one explicit attempt, which may itself fail.
    const unsigned writesBefore=powerWrites,orderlyBefore=orderlyWrites;
    command(req,"force_power_off","committing");
    terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==writesBefore+1&&!lastRestart&&operations[current].phase==Phase::Failed);
    step();assert(powerWrites==writesBefore+1);
    assert(!strcmp(ShutdownDesktopStatus(),ioText));
    powerRestart=false;assert(!ShutdownCanForceRestart(req));command(req,"force_restart","not_ready",-16);
    powerRestart=true;assert(ShutdownCanForceRestart(req) && ShutdownDesktopFailureActions().forceRestart);
    ShutdownDesktopForceRestart();command(req,"power_status","committing");
    terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==writesBefore+2&&lastRestart&&operations[current].phase==Phase::Failed);
    step();assert(powerWrites==writesBefore+2 && orderlyWrites==orderlyBefore);
    // A successful explicit retry reaches the normal ready state.
    syncError=0;command(req,"retry","syncing");step();
    command(req,"power_status","ready");assert(syncs==syncsBefore+2&&finalCalls==finalBefore+1);
    assert(!ShutdownDesktopFailureActions().failed);
    command(req,"retry","not_ready",-16);command(req,"force_power_off","not_ready",-16);
    command(req,"force_restart","not_ready",-16);
    // A failed power transition (not a sync failure) offers no retry.
    command(req,"commit","ready");terminalSleeps=true;step();terminalSleeps=false;
    command(req,"power_status","failed",-5);
    actions=ShutdownDesktopFailureActions();assert(actions.failed&&!actions.retry&&actions.forcePowerOff);
    assert(!strcmp(ShutdownDesktopStatus(),"Power off did not complete. Force power off, or power off manually."));
    command(req,"retry","not_ready",-16);
    current=-1;irreversible=false;
}
// Windowless user processes (a bridge-started daemon) are escalated
// SIGTERM -> SIGKILL only while no client window is open; an open window
// (a save prompt) is never escalated and a reappearing one restarts grace.
void TestWindowlessEscalation() {
    current=-1;irreversible=false;acRecovery={};powerRestart=true;powerOff=true;tick=1000000;
    cleanup={};births=0;gate=false;jobsBusy=true;dispatching=false;visible=false;signalCount=0;signals=0;
    const char* req="99999999999999999999999999999999";
    command(req,"restart","closing");
    // Editor with a save prompt (pid 40) plus a windowless daemon (pid 50).
    censusCount=2;App(0,40,"mousepad");App(1,50,"pulseaudio");
    visible=true;window={};window.id=9;window.incarnation=90;window.focusable=true;window.clientPid=40;window.clientIncarnation=1040;
    const unsigned closesBefore=closes;ShutdownCompositorPoll();assert(closes==closesBefore+1);
    for(unsigned i=0;i<20;++i){tick+=5000;ShutdownCompositorPoll();step();}
    assert(!signalCount);Show(req,"windows","force close loses unsaved work; 1 window open");
    assert(ShutdownCanForceApps(req));
    {ShutdownBlockerReport r{};ShutdownRequestBlockers(req,&r);assert(r.count==2&&r.listed==2&&r.entries[0].pid==40&&r.entries[0].window&&r.entries[1].pid==50&&!r.entries[1].window);}
    // Prompt answered: the editor exits; only the daemon remains.
    visible=false;censusCount=1;App(0,50,"pulseaudio",ProcessState::Stopped);ShutdownCompositorPoll();
    step();Show(req,"grace","no window: pulseaudio pid 50; SIGTERM in 10 s");
    tick+=WindowlessStopPolicy::GraceMs-1;step();assert(!signalCount);
    // A window opened since the compositor's last poll vetoes the step.
    visible=true;window.clientPid=61;window.clientIncarnation=1061;window.incarnation=91;
    tick+=1;step();assert(!signalCount);Show(req,"waiting","no window: pulseaudio pid 50");
    ShutdownCompositorPoll();step();Show(req,"windows","1 window open");
    tick+=60000;step();assert(!signalCount);
    visible=false;ShutdownCompositorPoll();step();Show(req,"grace","SIGTERM in 10 s");
    tick+=WindowlessStopPolicy::GraceMs;step();
    // SIGTERM, then SIGCONT because the daemon was stopped.
    assert(signalCount==2&&signalLog[0]==15&&signalPids[0]==50&&signalLog[1]==18);
    Show(req,"sigterm","SIGKILL in 5 s");
    tick+=WindowlessStopPolicy::KillMs-1;step();assert(signalCount==2);
    tick+=1;step();assert(signalCount==3&&signalLog[2]==9&&signalPids[2]==50);Show(req,"sigkill","killed, waiting for exit");
    tick+=WindowlessStopPolicy::RekillMs;step();assert(signalCount==4&&signalLog[3]==9);
    assert(!gate&&operations[current].phase==Phase::Closing);
    // Exit observed; the bridge job drains, then the normal path continues.
    censusCount=0;step();assert(operations[current].phase==Phase::Closing);Show(req,"draining","bridge job output");
    jobsBusy=false;for(unsigned i=0;i<10&&operations[current].phase!=Phase::Ready;++i)step();
    command(req,"power_status","ready");assert(signalCount==4);
    // Cancel is honoured promptly during escalation and stops it.
    current=-1;irreversible=false;signalCount=0;
    const char* cancelled="aaaaaaaa999999999999999999999999";
    command(cancelled,"shutdown","closing");censusCount=1;App(0,70,"sleep");ShutdownCompositorPoll();
    step();tick+=WindowlessStopPolicy::GraceMs;step();assert(signalCount==1&&signalLog[0]==15);
    command(cancelled,"cancel","closing");Show(cancelled,"cancelling","Cancelling");
    step();command(cancelled,"power_status","cancelled");assert(launched&&jobsAllowed&&!gate);
    tick+=60000;step();assert(signalCount==1);
    censusCount=0;current=-1;irreversible=false;
}
void TestConfirmedForceApps() {
    const char* request="abababababababababababababababab";
    current=-1;irreversible=false;visible=true;tick=2000000;signalCount=signals=0;
    censusCount=2;App(0,40,"editor");App(1,50,"bwrap");
    window={};window.id=9;window.incarnation=90;window.focusable=true;
    // The compositor cannot resolve this window to a process.
    command(request,"restart","closing");ShutdownCompositorPoll();
    assert(ShutdownCanForceApps(request) && ShutdownCanForceRestart(request));
    command(request,"force_apps","closing");step();
    assert(!ShutdownCanForceApps(request) && !signals && !gate);
    Show(request,"force_apps","force close in 10 s");
    tick+=ForceAppsGraceMs;
    step();assert(signalCount==2 && signalLog[0]==9 && signalLog[1]==9);
    assert(signalPids[0]==40 && signalPids[1]==50 && gate);
    // No second signal before the retry deadline.
    command(request,"force_apps","closing");step();assert(signalCount==2);
    tick+=ForceAppsRetryMs;step();assert(signalCount==4);
    command(request,"cancel","closing");step();
    assert(!gate);

    const char* later="cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";
    signalCount=0;
    command(later,"restart","closing");
    command(later,"force_restart","closing");step();
    assert(!signalCount);
    ++appTasks[0].incarnation; // stale census entry must not signal a reused pid
    tick+=ForceAppsGraceMs;step();
    assert(signalCount==1 && signalPids[0]==50);
    // Even without another compositor close snapshot, the app gates close and
    // the checked sync completes once the apps have exited.
    censusCount=0;
    for(unsigned i=0;i<10&&operations[current].phase!=Phase::Ready;++i)step();
    command(later,"power_status","ready");
    command(later,"force_restart","ready");
    assert(operations[current].automatic && !operations[current].forced);
    current=-1;irreversible=false;visible=false;gate=false;
}
// int30j (2 Dec): an unattended restart reached Closing while Xwayland was hung on a dead
// game's GPU fence, still listing the game's window. Nothing escalated an open window,
// every new request was refused busy and the force verbs needed the lost request ID.
void TestCloseTimeoutAndTakeover() {
    closeForceMs=CloseForceDefaultMs;
    current=-1;irreversible=false;acRecovery={};powerRestart=true;powerOff=true;tick=5000000;
    cleanup={};births=0;gate=false;jobsBusy=false;dispatching=false;signalCount=0;signals=0;promptDesktop=false;
    syncError=0;finalError=0;directFinalError=0;canFreeze=true;
    {char none[33];assert(!ShutdownActiveRequest(none) && !none[0]);}
    // The close request is never answered: after 15 s the worker force closes on its own.
    const char* hung="eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    command(hung,"restart","closing");
    censusCount=1;App(0,77,"Xwayland");
    visible=true;window={};window.id=12;window.incarnation=120;window.focusable=true;window.clientPid=77;window.clientIncarnation=1077;
    ShutdownCompositorPoll();step();
    Show(hung,"windows","force close in 15 s; force close loses unsaved work; 1 window open");
    tick+=CloseForceDefaultMs-1;ShutdownCompositorPoll();step();assert(!signalCount);
    tick+=1;step();
    assert(signalCount==1 && signalLog[0]==9 && signalPids[0]==77 && gate && operations[current].autoForced);
    Show(hung,"force_apps","waiting for forced app exit");
    // SIGKILL marks the group terminated at once (even a thread blocked in the kernel).
    censusCount=0;visible=false;ShutdownCompositorPoll();
    for(unsigned i=0;i<10&&operations[current].phase!=Phase::Ready;++i)step();
    command(hung,"power_status","ready");
    current=-1;irreversible=false;gate=false;signalCount=0;launched=jobsAllowed=true;

    // Cancel inside the countdown stops it.
    const char* cancelled="edededededededededededededededed";
    command(cancelled,"shutdown","closing");censusCount=1;App(0,77,"Xwayland");visible=true;window.incarnation=121;
    ShutdownCompositorPoll();step();tick+=CloseForceDefaultMs/2;step();
    command(cancelled,"cancel","closing");step();command(cancelled,"power_status","cancelled");
    tick+=CloseForceDefaultMs;step();assert(!signalCount && launched && jobsAllowed);

    // A forced restart takes over a stuck request (old policy: it would wait forever).
    closeForceMs=0;
    const char* lost="ffffffffffffffffffffffffffffffff";
    const char* fresh="fafafafafafafafafafafafafafafafa";
    command(lost,"restart","closing");window.incarnation=122;ShutdownCompositorPoll();step();
    tick+=60000;ShutdownCompositorPoll();step();assert(!signalCount);
    command(fresh,"restart","busy",-16);
    {char active[33];bool restart=false;assert(ShutdownActiveRequest(active,&restart) && !strcmp(active,lost) && restart);}
    command(fresh,"restart_force","closing");
    command(lost,"power_status","cancelled");assert(operations[current].superseded==false && !strcmp(operations[current].id,fresh));
    {char active[33];assert(ShutdownActiveRequest(active) && !strcmp(active,fresh));}
    assert(!launched && !jobsAllowed);   // admission never reopened in between
    assert(operations[current].forceRequested && operations[current].forceClosingRestart && operations[current].automatic);
    ShutdownCompositorPoll();step();   // the stuck request already spent the grace: kill now
    assert(signalCount==1 && signalLog[0]==9 && signalPids[0]==77);
    censusCount=0;visible=false;ShutdownCompositorPoll();
    for(unsigned i=0;i<12&&operations[current].phase!=Phase::Committing;++i)step();
    assert(operations[current].phase==Phase::Committing);   // automatic restart after checked sync
    for(int i=0;i<64;++i)if(!strcmp(operations[i].id,lost))assert(operations[i].phase==Phase::Cancelled && operations[i].superseded);
    // Once irreversible, a forced restart can no longer take over.
    command("fbfbfbfbfbfbfbfbfbfbfbfbfbfbfbfb","restart_force","busy",-16);
    current=-1;irreversible=false;gate=false;closeForceMs=0;launched=jobsAllowed=true;
}

void TestShutdownInhibitors() {
    current=-1;irreversible=false;acRecovery={};powerRestart=true;tick=6000000;
    gate=false;jobsBusy=false;dispatching=false;signalCount=0;signals=0;visible=false;
    const char* requests[]={"15151515151515151515151515151515","16161616161616161616161616161616"};
    censusCount=2;App(0,81,"editor");App(1,82,"slow-app");
    appTasks[0].euid=appTasks[1].euid=1000;
    const auto own=ShutdownAcquireInhibitor(appTasks[0],appTasks[0],"Saving document");
    assert(own>0 && ShutdownReleaseInhibitor(appTasks[1],own)==-1);
    appTasks[1].euid=1001;
    assert(ShutdownAcquireInhibitor(appTasks[1],appTasks[0],"Wrong owner")==-1);
    appTasks[1].euid=1000;
    strcpy(appTasks[1].exePath,"/nix/store/example/bin/xdg-dbus-proxy");
    assert(ShutdownAcquireInhibitor(appTasks[0],appTasks[1],"Unknown proxied app")==-95);
    appTasks[1].exePath[0]=0;
    // A competing register cannot claim success once the worker has reserved a kill.
    pendingAutomaticSignal=Group(appTasks[0]);
    assert(ShutdownAcquireInhibitor(appTasks[0],appTasks[0],"Too late")==-16);
    pendingAutomaticSignal={};

    closeForceMs=CloseForceDefaultMs+WindowlessStopPolicy::GraceMs+WindowlessStopPolicy::KillMs;
    command(requests[0],"restart","closing",0,BridgeCommand);
    ShutdownCompositorPoll();step();
    Show(requests[0],"inhibited","editor pid 81 (asked to hold: Saving document)");
    tick+=WindowlessStopPolicy::GraceMs;step();
    tick+=WindowlessStopPolicy::KillMs;step();
    assert(signalCount==2 && signalPids[0]==82 && signalLog[0]==15 &&
           signalPids[1]==82 && signalLog[1]==9);
    tick+=closeForceMs;step();
    assert(signalCount==3 && signalPids[2]==82 && !gate && ShutdownCanForceApps(requests[0]));
    command(requests[0],"force_apps","closing",0,BridgeCommand);
    step();
    assert(signalCount>=4 && signalPids[3]==81 && signalLog[3]==9 && gate);
    command(requests[0],"cancel","closing");step();
    assert(ShutdownReleaseInhibitor(appTasks[0],own)==0);

    // A recycled PID gets no predecessor's hold.
    const auto old=ShutdownAcquireInhibitor(appTasks[0],appTasks[0],"Old incarnation");
    assert(old>0);
    ++appTasks[0].incarnation;++census[0].incarnation;++census[0].groupIncarnation;
    assert(ShutdownReleaseInhibitor(appTasks[0],old)==-1);
    current=-1;signalCount=0;gate=false;
    command(requests[1],"restart","closing",0,BridgeCommand);
    ShutdownCompositorPoll();step();
    tick+=closeForceMs;step();
    assert(signalCount==2 && signalPids[0]==81 && signalLog[0]==9);
    assert(ShutdownReleaseInhibitor(appTasks[0],old)==-2);
    command(requests[1],"cancel","closing");step();
    current=-1;
    closeForceMs=0;
}

void TestXsmpShutdownHandoff() {
    current=-1;irreversible=false;acRecovery={};powerRestart=true;tick=6200000;
    gate=false;jobsBusy=false;dispatching=false;closeForceMs=0;
    signals=signalCount=0;censusCount=3;
    App(0,91,"XSMP client");App(1,92,"ordinary app");App(2,93,"XSMP service");
    appTasks[0].euid=appTasks[1].euid=appTasks[2].euid=1000;
    appTasks[2].lifecycleRole=ProcessLifecycleRole::Service;
    census[2].systemService=true;
    auto& owner=appTasks[2];
    auto& client=appTasks[0];
    auto& other=appTasks[1];
    other.euid=1001;
    assert(ShutdownXsmpRegister(owner,other)==-1);
    other.euid=1000;
    const auto token=ShutdownXsmpRegister(owner,client);
    assert(token>0 && ShutdownXsmpRegister(other,client)==-16);
    assert(ShutdownXsmpUnregister(other,token)==-1);

    visible=true;window={};window.id=1;window.incarnation=1001;window.clientPid=92;
    window.clientIncarnation=other.incarnation;window.focusable=true;
    const auto initialCloses=closes;
    const char* veto="a1515151515151515151515151515151";
    const char* agree="a1616161616161616161616161616161";
    const char* force="a1717171717171717171717171717171";
    const char* lost="a1818181818181818181818181818181";
    const char* cancel="a1919191919191919191919191919191";
    auto action=[&](const char* request,uint8_t expected) {
        brook_shutdown_xsmp_request out{};
        assert(!ShutdownXsmpPoll(owner,out));
        assert(!strcmp(out.id,request) && out.action==expected);
    };

    command(veto,"restart","closing");
    ShutdownCompositorPoll();step();assert(closes==initialCloses && !signalCount);
    Show(veto,"session_save","waiting for X11 session clients");
    action(veto,BROOK_SHUTDOWN_XSMP_PREPARE);
    assert(ShutdownXsmpReply(other,veto,BROOK_SHUTDOWN_XSMP_PREPARED)==-1);
    assert(ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_PREPARED)==-2);
    assert(ShutdownXsmpReply(owner,veto,BROOK_SHUTDOWN_XSMP_DELIVERED)==-22);
    assert(!ShutdownXsmpReply(owner,veto,BROOK_SHUTDOWN_XSMP_VETO));
    action("",BROOK_SHUTDOWN_XSMP_IDLE);
    step();command(veto,"power_status","cancelled");assert(closes==initialCloses);

    command(agree,"restart","closing");
    action(agree,BROOK_SHUTDOWN_XSMP_PREPARE);
    assert(ShutdownXsmpReply(owner,veto,BROOK_SHUTDOWN_XSMP_PREPARED)==-2);
    assert(!ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_PREPARED));
    action(agree,BROOK_SHUTDOWN_XSMP_COMMIT);
    ShutdownCompositorPoll();assert(closes==initialCloses);
    assert(ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_DELIVERED)==-22);
    assert(!ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT));
    assert(ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT)==-22);
    assert(!ShutdownXsmpReply(owner,agree,BROOK_SHUTDOWN_XSMP_DELIVERED));
    action("",BROOK_SHUTDOWN_XSMP_IDLE);
    ShutdownCompositorPoll();assert(closes==initialCloses+1);
    command(agree,"cancel","closing");step();

    command(cancel,"restart","closing");
    assert(!ShutdownXsmpReply(owner,cancel,BROOK_SHUTDOWN_XSMP_PREPARED));
    action(cancel,BROOK_SHUTDOWN_XSMP_COMMIT);
    command(cancel,"cancel","closing");
    assert(ShutdownXsmpReply(owner,cancel,BROOK_SHUTDOWN_XSMP_CLAIM_COMMIT)==-2);
    step();assert(closes==initialCloses+1);

    command(force,"restart","closing");
    action(force,BROOK_SHUTDOWN_XSMP_PREPARE);
    command(force,"force_apps","closing");
    action("",BROOK_SHUTDOWN_XSMP_IDLE);
    assert(ShutdownXsmpReply(owner,force,BROOK_SHUTDOWN_XSMP_PREPARED)==-2);
    ShutdownCompositorPoll();assert(closes==initialCloses+2);
    command(force,"cancel","closing");step();

    command(lost,"restart","closing");
    action(lost,BROOK_SHUTDOWN_XSMP_PREPARE);
    ++owner.incarnation; // same PID, new process incarnation
    ++census[2].groupIncarnation;
    assert(ShutdownXsmpReply(owner,lost,BROOK_SHUTDOWN_XSMP_PREPARED)==-1);
    step();assert(xsmpCount==0);
    ShutdownCompositorPoll();assert(closes==initialCloses+3);
    command(lost,"cancel","closing");step();
    current=-1;visible=false;censusCount=0;
}

// 2 Dec (Ian): a restart from the desktop power menu holds until the user presses
// "Close anyway" or Cancel; only remote/agent/system requests force close after 15 s.
// X11 windows (an X client behind the shared Xwayland) count as window owners.
void TestOriginPolicy() {
    closeForceMs=CloseForceDefaultMs;trialBoot=false;
    current=-1;irreversible=false;acRecovery={};powerRestart=true;powerOff=true;tick=9000000;
    cleanup={};births=0;gate=false;jobsBusy=false;dispatching=false;signalCount=0;signals=0;promptDesktop=false;
    syncError=0;finalError=0;directFinalError=0;canFreeze=true;launched=jobsAllowed=true;
    // glxgears (pid 156, stopped, ignores SIGTERM) shows an X11 window: waylandd (pid 30)
    // provides it and brook-xwm reported the X client's pid (WM_SET_CONTENT_PROCESS).
    auto x11=[]{
        censusCount=2;App(0,156,"glxgears",ProcessState::Stopped);App(1,30,"waylandd");
        visible=true;window={};window.id=14;window.incarnation=140;window.focusable=true;window.apiWindow=true;
        window.providerPid=30;window.providerIncarnation=1030;window.contentPid=156;window.contentIncarnation=1156;
    };
    x11();
    ShutdownRestartFromPowerMenu();
    char menu[33];assert(ShutdownActiveRequest(menu));
    {const auto info=ShutdownRequestOrigin(menu);assert(info.found&&info.origin==ShutdownOrigin::PowerMenu&&!info.autoForceSeconds);}
    ShutdownCompositorPoll();step();
    for(unsigned i=0;i<12;++i){tick+=10000;ShutdownCompositorPoll();step();}
    // Two minutes later: nothing signalled, no countdown, the X client named as a window owner.
    assert(!signalCount&&!gate&&operations[current].phase==Phase::Closing&&!operations[current].autoForced);
    Show(menu,"windows","force close loses unsaved work; 1 window open; waiting for glxgears pid 156 (window)");
    {ShutdownBlockerReport r{};ShutdownRequestBlockers(menu,&r);assert(!Contains(r.status,"force close in")&&r.entries[0].pid==156&&r.entries[0].window);}
    // The user presses "Close anyway".
    assert(ShutdownCanForceApps());ShutdownDesktopForceApps();step();
    tick+=ForceAppsGraceMs;step();
    assert(signalCount>=1&&signalLog[0]==9&&gate);
    ShutdownDesktopCancel();step();command(menu,"power_status","cancelled");
    current=-1;gate=false;signalCount=0;launched=jobsAllowed=true;

    // The same blocker on a bridge (agent/trial tool) restart: force closed after 15 s.
    const char* remote="12121212121212121212121212121212";
    x11();command(remote,"restart","closing",0,BridgeCommand);
    {const auto info=ShutdownRequestOrigin(remote);assert(info.origin==ShutdownOrigin::Bridge&&info.autoForceSeconds==15);}
    ShutdownCompositorPoll();step();Show(remote,"windows","force close in 15 s");
    tick+=CloseForceDefaultMs;ShutdownCompositorPoll();step();
    assert(signalCount>=1&&signalLog[0]==9&&operations[current].autoForced);
    command(remote,"cancel","closing");step();
    current=-1;gate=false;signalCount=0;launched=jobsAllowed=true;

    // Console, lifecycle and system requests are not interactive either; the notice is.
    ShutdownDesktopRequest(true,ShutdownOrigin::Console);
    {char a[33];assert(ShutdownActiveRequest(a));assert(ShutdownRequestOrigin(a).autoForceSeconds==15);ShutdownDesktopCancel();step();}
    current=-1;
    const char* lifecycle="13131313131313131313131313131313";
    command(lifecycle,"restart","closing");
    assert(ShutdownRequestOrigin(lifecycle).origin==ShutdownOrigin::Lifecycle&&ShutdownRequestOrigin(lifecycle).autoForceSeconds==15);
    command(lifecycle,"cancel","closing");step();current=-1;
    ShutdownDesktopRequest(true,ShutdownOrigin::BuildPopup);
    {char a[33];assert(ShutdownActiveRequest(a));assert(!ShutdownRequestOrigin(a).autoForceSeconds);ShutdownDesktopCancel();step();}
    current=-1;
    restartPending=RestartReason::SoftwareUpdate;ShutdownRestartPendingNow();
    {char a[33];assert(ShutdownActiveRequest(a));const auto info=ShutdownRequestOrigin(a);
     assert(info.origin==ShutdownOrigin::Notice&&!info.autoForceSeconds);ShutdownDesktopCancel();step();}
    restartPending=RestartReason::None;
    // Without the content pid (the int30k behaviour) the X client is a windowless blocker.
    current=-1;x11();window.contentPid=0;
    ShutdownRestartFromPowerMenu();{char a[33];assert(ShutdownActiveRequest(a));ShutdownCompositorPoll();step();
     ShutdownBlockerReport r{};ShutdownRequestBlockers(a,&r);
     bool glxWindow=true;for(uint32_t i=0;i<r.listed;++i)if(r.entries[i].pid==156)glxWindow=r.entries[i].window;assert(!glxWindow);
     ShutdownDesktopCancel();step();}
    current=-1;irreversible=false;gate=false;closeForceMs=0;launched=jobsAllowed=true;visible=false;censusCount=0;signalCount=0;
}
}
static void TestRestartPromptPolicy() {
    using namespace brook;
    RestartPrompt prompt;
    assert(RestartTimeoutSeconds("60\n",3)==60);
    assert(RestartTimeoutSeconds("15\n",3)==15);
    assert(RestartTimeoutSeconds("0",1)==60 && RestartTimeoutSeconds("601",3)==60);
    assert(RestartTimeoutSeconds("1x",2)==60);
    prompt.Begin(100,60,true,false);
    assert(prompt.decision==RestartDecision::Prompting && prompt.Remaining(100)==60);
    assert(prompt.Remaining(60099)==1 && !prompt.Tick(60099));
    assert(prompt.Tick(60100) && prompt.decision==RestartDecision::Timeout);
    assert(!prompt.Choose(RestartDecision::Rejected));
    prompt.Begin(200,10,true,false);
    assert(prompt.Choose(RestartDecision::Rejected) && !prompt.Tick(10200));
    prompt.Begin(200,10,true,false);
    assert(prompt.Choose(RestartDecision::Accepted) && !prompt.Tick(10200));
    prompt.Begin(200,10,false,false);
    assert(prompt.decision==RestartDecision::Bypassed && !prompt.Tick(20000));
    prompt.Begin(200,10,true,true);
    assert(prompt.decision==RestartDecision::Bypassed);
}

static void TestRestartPromptCoordinator() {
    using namespace brook;
    current=-1;irreversible=false;acRecovery={};powerRestart=true;
    launched=jobsAllowed=true;promptDesktop=true;restartTimeout=2;
    const char* rejected="baaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const char* accepted="bbaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const char* timeout="bbbaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    command(rejected,"restart_boot","prompting",0,BridgeCommand);
    const auto first=ShutdownRestartPromptStatus(rejected);
    assert(first.remainingSeconds==2&&first.reason==RestartReason::BootUpdate);
    assert(launched&&jobsAllowed&&ShutdownLaunchAllowed());
    ShutdownRestartPromptChoose(first.token,false);
    command(rejected,"power_status","rejected");
    assert(ShutdownRestartPromptStatus().pending&&launched&&jobsAllowed);
    command(accepted,"restart_boot","prompting",0,BridgeCommand);
    ShutdownRestartPromptChoose(first.token,true); // stale click
    command(accepted,"power_status","prompting");
    ShutdownRestartPromptChoose(ShutdownRestartPromptStatus(accepted).token,true);
    command(accepted,"power_status","closing");
    assert(ShutdownRestartPromptStatus(accepted).decision==RestartDecision::Accepted);
    assert(!launched&&!jobsAllowed&&ShutdownRestartPromptStatus(accepted).automatic);
    command(accepted,"cancel","closing");
    step();
    command(timeout,"restart","prompting",0,BridgeCommand);
    tick+=2000;
    step();
    command(timeout,"power_status","closing");
    assert(ShutdownRestartPromptStatus(timeout).decision==RestartDecision::Timeout);
    command(timeout,"cancel","closing");
    step();

    restartPending=RestartReason::None;
    const char* agent="b1aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    command(agent,"restart","prompting",0,BridgeCommand);
    ShutdownRestartPromptChoose(ShutdownRestartPromptStatus(agent).token,false);
    command(agent,"power_status","rejected");
    assert(!ShutdownRestartPromptStatus().pending);
    const char* cancelled="b2aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    command(cancelled,"restart","prompting",0,BridgeCommand);
    command(cancelled,"cancel","rejected",0,BridgeCommand);
    assert(!ShutdownRestartPromptStatus().pending);

    // The confirmed launcher, kconsole reboot, VMware GuestRPC and guarded
    // recovery all call the same internal entry point.
    ShutdownDesktopRequest(true,ShutdownOrigin::Console);
    assert(operations[current].phase==Phase::Closing && operations[current].automatic);
    assert(operations[current].prompt.decision==RestartDecision::Bypassed);
    ShutdownDesktopCancel();
    step();

    // COM2 lifecycle preserves checked, host-driven commit on an active desktop.
    const char* lifecycle="b3aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    command(lifecycle,"restart","closing");
    assert(ShutdownRestartPromptStatus(lifecycle).decision==RestartDecision::Bypassed);
    assert(!ShutdownRestartPromptStatus(lifecycle).automatic);
    command(lifecycle,"cancel","closing");
    step();

    const char* software="b4aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    command(software,"restart_software","closing",0,BridgeCommand);
    assert(ShutdownRestartPromptStatus(software).decision==RestartDecision::Bypassed);
    assert(ShutdownRestartPromptStatus().pending);
    command(software,"cancel","closing");
    step();

    ShutdownRestartPending(RestartReason::BootUpdate);
    ShutdownRestartPendingNow();
    assert(operations[current].phase==Phase::Closing && operations[current].automatic);
    assert(operations[current].prompt.decision==RestartDecision::Bypassed);
}

static void TestPowerMenuTrial() {
    using namespace brook;
    trialBoot=true;
    const bool choices[]{false,true};
    for (bool keep : choices) {
        current=-1;irreversible=false;acRecovery={};
        gate=false;writebackStopped=false;
        visible=false;censusCount=0;cleanup={};
        ShutdownRestartFromPowerMenu();
        assert(operations[current].phase==Phase::CheckingTrial && ShutdownLaunchAllowed());
        step();
        const auto prompt=ShutdownRestartPromptStatus();
        assert(prompt.trialChoice && !strcmp(prompt.previousBuild,"verified-build"));
        assert(prompt.decision==RestartDecision::Prompting);
        tick+=60000;step();
        assert(ShutdownRestartPromptStatus().decision==RestartDecision::Prompting);
        ShutdownRestartPromptChoose(prompt.token+1,true,true);
        assert(ShutdownRestartPromptStatus().decision==RestartDecision::Prompting);
        ShutdownRestartPromptChoose(prompt.token,true,keep);
        ShutdownCompositorPoll();
        for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
        assert(operations[current].phase==Phase::Ready && !trialArms && !trialWithdrawals);
        terminalSleeps=true;step();terminalSleeps=false;
        assert(lastRestart && trialArms==unsigned(keep) && trialWithdrawals==unsigned(keep));
    }
    trialBoot=false;
}

// One rule on every machine (restart_trial_policy.h): only an authenticated
// bridge force restart auto-commits; a restart keeps a running trial unless
// the requester chose otherwise; only an authenticated operator confirms.
static void FreshBoot()
{
    current=-1;irreversible=false;acRecovery={};
    powerRestart=true;powerOff=true;cleanup={};births=0;gate=false;
    jobsBusy=false;dispatching=false;visible=false;censusCount=0;
    canFreeze=true;writebackStopped=false;syncError=0;finalError=0;directFinalError=0;
    closeForceMs=CloseForceDefaultMs;trialRequest=RestartTrialChoice::Default;confirmResult=0;
}

static void TestPolicyHelpers()
{
    RestartTrialChoice c{};
    assert(ParseRestartTrialChoice("keep",c) && c==RestartTrialChoice::Keep);
    assert(ParseRestartTrialChoice("confirm",c) && c==RestartTrialChoice::Confirm);
    assert(ParseRestartTrialChoice("fallback",c) && c==RestartTrialChoice::Fallback);
    assert(!ParseRestartTrialChoice("keepx",c) && !ParseRestartTrialChoice("",c) && !ParseRestartTrialChoice(nullptr,c));
    assert(!ResolveRestartTrialChoice(RestartTrialChoice::Default,false,c) && c==RestartTrialChoice::Keep);
    assert(!ResolveRestartTrialChoice(RestartTrialChoice::Fallback,false,c) && c==RestartTrialChoice::Fallback);
    assert(ResolveRestartTrialChoice(RestartTrialChoice::Confirm,false,c)==-1);
    assert(!ResolveRestartTrialChoice(RestartTrialChoice::Confirm,true,c) && c==RestartTrialChoice::Confirm);
    assert(RestartAutoCommits(true,true,true));
    assert(!RestartAutoCommits(true,true,false) && !RestartAutoCommits(true,false,false) && !RestartAutoCommits(false,true,true));
}

static void TestAuthenticatedForceRestart()
{
    FreshBoot();
    promptDesktop=true;
    trialBoot=true;
    const auto before=powerWrites, beforeSync=syncs, beforeFinal=finalCalls;
    const auto beforeTrialArms=trialArms, beforeTrialWithdrawals=trialWithdrawals;
    const char* forced="e1d1e1d1e1d1e1d1e1d1e1d1e1d1e1d1";
    command(forced,"restart_force","closing",0,AuthenticatedBridgeCommand);
    const auto forcedStatus=ShutdownRestartPromptStatus(forced);
    assert(forcedStatus.automatic && forcedStatus.decision==RestartDecision::Bypassed);
    assert(!forcedStatus.trialChoice && !operations[current].forced && operations[current].forceRequested);
    assert(forcedStatus.trial==RestartTrialChoice::Keep);
    App(0,70,"application");censusCount=1;
    ShutdownCompositorPoll();step();
    assert(powerWrites==before && syncs==beforeSync);
    censusCount=0;
    cleanup.activeFinalizers=1;
    for(unsigned i=0;i<5;++i)step();
    command(forced,"power_status","cleanup");
    assert(powerWrites==before && syncs==beforeSync);
    cleanup.activeFinalizers=0;
    step();
    command(forced,"power_status","ready");
    assert(powerWrites==before && syncs==beforeSync+1 && finalCalls==beforeFinal+1);
    assert(!operations[current].commit);
    terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==before+1 && lastRestart);
    // Default trial choice: the same trial boots again, still unconfirmed.
    assert(trialArms==beforeTrialArms+1 && trialWithdrawals==beforeTrialWithdrawals+1 && !confirmCalls);
    trialBoot=false;

    FreshBoot();
    const char* failed="e2d2e2d2e2d2e2d2e2d2e2d2e2d2e2d2";
    finalError=-5;
    command(failed,"restart_force","closing",0,AuthenticatedBridgeCommand);
    ShutdownCompositorPoll();
    for(unsigned i=0;i<5;++i)step();
    command(failed,"power_status","failed",-5);
    assert(powerWrites==before+1);

    // A normal headless bridge restart, an unauthenticated forced restart,
    // and a lifecycle forced restart stop at Ready pending explicit commit.
    struct ExplicitCommitCase {
        const char* request;
        const char* verb;
        decltype(&brook::ShutdownCommand) dispatch;
    };
    const ExplicitCommitCase cases[]{
        {"e3d3e3d3e3d3e3d3e3d3e3d3e3d3e3d3","restart",AuthenticatedBridgeCommand},
        {"e4d4e4d4e4d4e4d4e4d4e4d4e4d4e4d4","restart_force",BridgeCommand},
        {"e5d5e5d5e5d5e5d5e5d5e5d5e5d5e5d5","restart_force",brook::ShutdownCommand}
    };
    promptDesktop=false;
    for(const auto& test:cases) {
        FreshBoot();
        command(test.request,test.verb,"closing",0,test.dispatch);
        assert(!ShutdownRestartPromptStatus(test.request).automatic && !operations[current].forceRequested);
        assert(ShutdownRestartPromptStatus(test.request).trial==RestartTrialChoice::Keep);
        ShutdownCompositorPoll();
        for(unsigned i=0;i<5;++i)step();
        command(test.request,"power_status","ready");
        assert(powerWrites==before+1);
    }
    FreshBoot();
    powerRestart=false;
    command("e6d6e6d6e6d6e6d6e6d6e6d6e6d6e6d6","restart_force","unsupported",-95,
            AuthenticatedBridgeCommand);
    assert(powerWrites==before+1);
}

// Runs a restart to its power write and returns whether the trial was re-armed.
static bool RestartRearmsTrial(const char* id,RestartTrialChoice choice)
{
    FreshBoot();
    trialRequest=choice;
    const auto arms=trialArms,writes=powerWrites;
    const bool confirm=choice==RestartTrialChoice::Confirm;
    command(id,"restart",confirm?"checking_trial":"closing",0,AuthenticatedTrialBridgeCommand);
    if(confirm){assert(ShutdownLaunchAllowed());step();}
    ShutdownCompositorPoll();
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
    command(id,"commit","ready");
    terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==writes+1 && lastRestart);
    return trialArms==arms+1;
}

static void TestRestartTrialChoice()
{
    promptDesktop=false;
    trialBoot=true;
    assert(RestartRearmsTrial("f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1f1",RestartTrialChoice::Default));
    assert(RestartRearmsTrial("f2f2f2f2f2f2f2f2f2f2f2f2f2f2f2f2",RestartTrialChoice::Keep));
    // Fallback: no keep record, the loader returns to the confirmed build.
    assert(!RestartRearmsTrial("f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3",RestartTrialChoice::Fallback));
    // A confirmed build has nothing to keep.
    trialBoot=false;
    assert(!RestartRearmsTrial("f4f4f4f4f4f4f4f4f4f4f4f4f4f4f4f4",RestartTrialChoice::Keep));
    trialBoot=true;

    // RTX 13 Dec: the trial was confirmed (and a loader promoted) after boot,
    // then a bridge restart_force with the default trial=keep failed after the
    // final sync with -116 and stranded the machine. The live state says there
    // is nothing to keep: a plain restart, decided before storage quiesces.
    {
        const auto checks=keepStateCalls,failures=keepSaveFailures;
        trialKeepState=0;
        assert(!RestartRearmsTrial("91919191919191919191919191919191",RestartTrialChoice::Keep));
        assert(keepStateCalls==checks+1 && keepSaveFailures==failures && !operations[current].keepTrial);
        // An active trial still gets its marker.
        trialKeepState=1;
        assert(RestartRearmsTrial("92929292929292929292929292929292",RestartTrialChoice::Keep));
        assert(keepStateCalls==checks+2);
        // Unreadable before the sync: keep is attempted at the commit as before.
        trialKeepState=-5;
        assert(RestartRearmsTrial("93939393939393939393939393939393",RestartTrialChoice::Keep));
        // The marker write fails after the final sync (stale or I/O): the
        // restart still happens, with no keep (falls back to the confirmed build).
        const struct { int error; const char* id; } saves[]{
            {-116,"94949494949494949494949494949494"},{-5,"95959595959595959595959595959595"}};
        trialKeepState=1;
        for(const auto& save:saves) {
            keepSaveError=save.error;
            const auto withdrawals=trialWithdrawals;
            assert(!RestartRearmsTrial(save.id,RestartTrialChoice::Keep));
            assert(trialWithdrawals==withdrawals);
        }
        assert(keepSaveFailures==failures+2);
        keepSaveError=0;

        // The field sequence itself: authenticated bridge restart_force with
        // the default trial choice (keep) after a confirm. It auto-commits.
        FreshBoot();
        trialKeepState=0;
        const auto writes=powerWrites,arms=trialArms;
        const char* field="96969696969696969696969696969696";
        command(field,"restart_force","closing",0,AuthenticatedBridgeCommand);
        assert(ShutdownRestartPromptStatus(field).automatic);
        ShutdownCompositorPoll();
        for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
        assert(operations[current].phase==Phase::Ready && !operations[current].keepTrial);
        terminalSleeps=true;step();terminalSleeps=false;
        assert(powerWrites==writes+1 && lastRestart && trialArms==arms && keepSaveFailures==failures+2);
        trialKeepState=1;
    }

    // Confirm: accepted before anything closes, then an ordinary restart.
    const auto confirms=confirmCalls;
    assert(!RestartRearmsTrial("f5f5f5f5f5f5f5f5f5f5f5f5f5f5f5f5",RestartTrialChoice::Confirm));
    assert(confirmCalls==confirms+1);

    // Only an authenticated operator may confirm (bridge or lifecycle).
    FreshBoot();
    trialRequest=RestartTrialChoice::Confirm;
    command("f6f6f6f6f6f6f6f6f6f6f6f6f6f6f6f6","restart","forbidden",-1,TrialBridgeCommand);
    assert(current<0 && confirmCalls==confirms+1 && ShutdownLaunchAllowed());

    // A refused confirmation rejects the restart with nothing closed.
    FreshBoot();
    trialRequest=RestartTrialChoice::Confirm;confirmResult=-11;
    const char* refused="f7f7f7f7f7f7f7f7f7f7f7f7f7f7f7f7";
    command(refused,"restart_force","checking_trial",0,AuthenticatedTrialBridgeCommand);
    assert(ShutdownLaunchAllowed());
    step();
    assert(confirmCalls==confirms+2 && operations[current].phase==Phase::Rejected && operations[current].error==-11);
    assert(!gate && !writebackStopped && ShutdownLaunchAllowed());

    // Confirm on a forced restart escalates once the trial is accepted.
    FreshBoot();
    trialRequest=RestartTrialChoice::Confirm;
    const char* forced="f8f8f8f8f8f8f8f8f8f8f8f8f8f8f8f8";
    command(forced,"restart_force","checking_trial",0,AuthenticatedTrialBridgeCommand);
    step();
    assert(operations[current].phase==Phase::Closing && operations[current].forceRequested && operations[current].automatic);
    // Not on a trial (-2): nothing to confirm, the restart proceeds.
    FreshBoot();
    trialRequest=RestartTrialChoice::Confirm;confirmResult=-2;
    command("f9f9f9f9f9f9f9f9f9f9f9f9f9f9f9f9","restart","checking_trial",0,AuthenticatedTrialBridgeCommand);
    step();
    assert(operations[current].phase!=Phase::Rejected && operations[current].phase!=Phase::CheckingTrial);
    FreshBoot();
    trialBoot=false;
}

int main(){
    TestAcShutdownRecord();
    TestRestartPromptPolicy();
    using namespace brook;workerStarted=false;
    closeForceMs=0;   // the original no-escalation policy; TestCloseTimeoutAndTakeover covers the bound
    command(id,"shutdown","unsupported",-95);assert(launched&&jobsAllowed);
    workerStarted=true;powerOff=true;powerRestart=true;
    command(id,"shutdown","closing");assert(!launched&&!jobsAllowed);
    command(id,"shutdown","closing");command(id,"restart","conflict",-22);command(second,"restart","busy",-16);
    // A normal close is sent once. Keeping that window (save dialog or hung
    // client) must neither close it repeatedly nor stop its service provider.
    visible=true;window.id=1;window.incarnation=12;window.focusable=true;window.clientPid=7;window.clientIncarnation=12;
    censusCount=1;census[0].pid=7;census[0].state=ProcessState::Ready;
    ShutdownCompositorPoll();ShutdownCompositorPoll();assert(closes==1);
    window.incarnation=13;ShutdownCompositorPoll();assert(closes==1); // same-client save dialog
    window.clientPid=8;window.clientIncarnation=14;window.incarnation=14;ShutdownCompositorPoll();assert(closes==2); // late new app
step();assert(!signals&&!syncs&&!gate);
    command(id,"cancel","closing");step();command(id,"power_status","cancelled");assert(launched&&jobsAllowed&&!gate);
    // Same old identity stays cancelled; a new explicit request is required.
    command(id,"shutdown","cancelled");command(second,"shutdown","closing");
    visible=false;censusCount=0;ShutdownCompositorPoll();jobsBusy=true;step();assert(!gate);
    jobsBusy=false;dispatching=true;step();assert(!gate);dispatching=false;
    births=1;step();assert(gate);command(second,"power_status","closing");assert(!signals&&!syncs);
    births=0;censusCount=3;
    for(unsigned i=0;i<3;++i){census[i]={};census[i].pid=20+i;census[i].tgid=20;census[i].groupIncarnation=30;census[i].incarnation=30+i;census[i].systemService=true;census[i].state=i?ProcessState::Ready:ProcessState::Terminated;}
    for(unsigned i=0;i<2;++i){auto& p=serviceTasks[i];p.pid=21+i;p.incarnation=31+i;p.lifecycleRole=ProcessLifecycleRole::Service;p.state=ProcessState::Ready;p.sigMask=i?0:1ULL<<14;p.refCount=1;}
    step();assert(signals==1&&signalPid==22);assert(serviceTasks[0].refCount==1&&serviceTasks[1].refCount==1);command(second,"power_status","services");command(second,"cancel","too_late",-16);
    censusCount=0;step();command(second,"power_status","cleanup");
    cleanup.liveUserAddressSpaces=1;step();assert(!freezes&&!syncs&&!writebackStops);
    cleanup.liveUserAddressSpaces=0;cleanup.activeFinalizers=1;step();assert(!freezes&&!syncs&&!writebackStops);
    cleanup.activeFinalizers=0;canFreeze=false;step();assert(freezes==1&&!syncs);
    canFreeze=true;syncError=-5;step();command(second,"power_status","failed",-5);assert(syncs==1 && !finalCalls && !directFinalCalls);
    assert(!ShutdownReadyForManualPowerOff());
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    assert(!largeFinalCalls); // failed global sync must not mark the large store clean
#endif
    step();assert(syncs==1);command(second,"shutdown","failed",-5);
    // A fresh explicit attempt may retry a failed flush; no implicit retry.
    const char* third="33333333333333333333333333333333";
    command(third,"shutdown","busy",-16);assert(!launched&&!jobsAllowed&&gate);
    // Simulate a fresh boot for the successful transition case. Production
    // must not undo the irreversible service/write-barrier stage after error.
    current=-1;irreversible=false;
    command(third,"shutdown","closing");ShutdownCompositorPoll();step();step();syncError=0;step();
    command(third,"power_status","ready");assert(syncs==2&&gate && finalCalls==1);
    assert(!ShutdownReadyForManualPowerOff());
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    assert(largeFinalCalls==1);
#endif
    command(third,"cancel","too_late",-16);
    command(third,"commit","ready");assert(operations[current].commit);
    // Mocked hardware writes are reached only after successful sync, once.
    assert(!powerWrites);terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==1 && orderlyWrites==1 && !lastRestart && operations[current].phase==Phase::Failed);
    current=-1;irreversible=false;powerOff=false;powerRestart=true;
    const char* fourth="44444444444444444444444444444444";
    command(fourth,"shutdown","closing");operations[current].automatic=true;ShutdownCompositorPoll();
    assert(!ShutdownReadyForManualPowerOff());
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
    command(fourth,"power_status","ready");assert(!strcmp(ShutdownRequestStatus(id),"Shutdown cancelled"));assert(!strcmp(ShutdownDesktopStatus(),"Safe to power off manually"));
    command(fourth,"commit","ready",-95);step();assert(powerWrites==1 && operations[current].phase==Phase::Ready);
    assert(ShutdownReadyForManualPowerOff() && manualOffPrepared==1);
    // Firmware reset availability is independent of automatic soft-off.
    current=-1;irreversible=false;
    const char* fifth="55555555555555555555555555555555";
    command(fifth,"restart","closing");ShutdownCompositorPoll();
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
    assert(!ShutdownReadyForManualPowerOff());
    command(fifth,"commit","ready");terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==2 && orderlyWrites==2 && manualOffPrepared==1 && lastRestart);
    current=-1;irreversible=false;powerRestart=false;
    command("66666666666666666666666666666666","restart","unsupported",-95);assert(powerWrites==2);
    current=-1;irreversible=false;powerRestart=true;finalError=-5;
    const char* failedClean="77777777777777777777777777777777";
    command(failedClean,"restart","closing");ShutdownCompositorPoll();
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Failed;++i)step();
    command(failedClean,"power_status","failed",-5);const auto calls=finalCalls;step();
    assert(finalCalls==calls && powerWrites==2); // no implicit clean-write retry or reset
    current=-1;irreversible=false;finalError=0;directFinalError=-5;
    const char* failedDirect="88888888888888888888888888888888";
    const auto legacyBefore=finalCalls;
    command(failedDirect,"restart","closing");ShutdownCompositorPoll();
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Failed;++i)step();
    command(failedDirect,"power_status","failed",-5);const auto directBefore=directFinalCalls;step();
    assert(directFinalCalls==directBefore && finalCalls==legacyBefore && powerWrites==2);
    current=-1;irreversible=false;powerOff=true;directFinalError=0;
    auto sample=[](AcPowerSource source){tick+=1000;ShutdownReportAcSource(source);};
    assert(!ShutdownGetAcStatus().enabled && !ShutdownGetAcStatus().ready);
    sample(AcPowerSource::Online);
    for(unsigned i=0;i<10;++i)sample(AcPowerSource::Offline);
    step();assert(current<0 && !ShutdownGetAcStatus().requested);
    acRecovery={};acRecovery.enabled=true;
    for(unsigned i=0;i<10;++i)sample(AcPowerSource::Offline);
    step();assert(current<0 && !ShutdownGetAcStatus().requested); // boot on battery
    sample(AcPowerSource::Online);
    assert(ShutdownGetAcStatus().ready);
    // The real Dell kept reporting Offline for nearly three seconds after
    // restoring AC. A brief relay interruption must not close the desktop.
    for(unsigned i=0;i<4;++i)sample(AcPowerSource::Offline);
    sample(AcPowerSource::Online);
    step();assert(current<0 && ShutdownGetAcStatus().ready);
    sample(AcPowerSource::Offline);
    sample(AcPowerSource::Unknown);
    sample(AcPowerSource::Offline);
    ShutdownReportAcSource(AcPowerSource::Offline); // same-tick duplicates do not count
    sample(AcPowerSource::Offline);
    tick+=3000;assert(ShutdownGetAcStatus().source==AcPowerSource::Unknown);
    for(unsigned i=0;i<8;++i)sample(AcPowerSource::Offline);
    step();assert(current<0);
    sample(AcPowerSource::Offline);
    step();assert(ShutdownGetAcStatus().requested && operations[current].automatic && operations[current].acLoss);
    assert(!ShutdownGetAcStatus().ready && operations[current].phase==Phase::Closing);
    ShutdownCompositorPoll();
    for(unsigned i=0;i<10 && operations[current].phase!=Phase::Ready;++i)step();
    assert(operations[current].phase==Phase::Ready && powerWrites==2);
    terminalSleeps=true;step();terminalSleeps=false;
    assert(powerWrites==3 && !lastRestart);
    current=-1;irreversible=false;
    sample(AcPowerSource::Online);
    for(unsigned i=0;i<10;++i)sample(AcPowerSource::Offline);
    step();assert(current<0 && powerWrites==3); // one attempt per boot
    TestWindowlessEscalation();
    TestConfirmedForceApps();
    TestFailureRecovery();
    TestRestartPromptCoordinator();
    TestPowerMenuTrial();
    TestCloseTimeoutAndTakeover();
    TestShutdownInhibitors();
    TestXsmpShutdownHandoff();
    TestOriginPolicy();
    TestPolicyHelpers();
    TestAuthenticatedForceRestart();
    TestRestartTrialChoice();
    // Never execute the host's actual power I/O from this native fixture.
    std::puts("SHUTDOWN_COORDINATOR PASS");
}
extern "C" void KPrintf(const char*,...){}
