#include "debug_jobs.h"
#include "debug_bridge_v3.h"
#include "boot_stick.h"
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
#include "debug_bridge_v3.h"
#include "dell_receiver_scope.h"
#endif
#include "apic.h"
#include "debug_epoch.h"
#include "debug_job_wire.h"
#include "process.h"
#include "scheduler.h"
#include "shell.h"
#include "pipe.h"
#include "net.h"
#include "sync/kmutex.h"
#include "memory/heap.h"
#include "string.h"

namespace brook {
namespace {
// Bound live requests and retained results to 32 MiB of output plus 8 MiB
// of requests. Keep a separate bounded window of recently evicted IDs.
constexpr uint32_t MaxJobs=256,MaxActive=8,Retain=65536;
constexpr uint32_t EvictedIds=1024;
constexpr uint64_t UploadIdleMs=120000;
char evicted[EvictedIds][33]{};
uint32_t nextEvicted=0;
uint64_t accessClock=0;
static_assert(DebugJobMaxTaskLimit<MAX_PROCESSES,"debug budget must fit the PID pool");
enum class State { Uploading,Queued,Running,Complete,Failed };
struct Output {
    char* bytes;
    uint64_t total,fullWaits,fetched;
    bool eof,fetchedEof;
};
struct Job {
    char id[33];State state;uint8_t* request;uint32_t size,received;
    uint16_t pid;uint64_t incarnation;uint64_t tag;
    uint64_t lastAccess,lastUploadProgress;
    bool leaderExited,waited,terminateRequested;int waitStatus;
    uint32_t tasks,groupTasks;
    Output output[2];
    const char* error;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    DebugPairedGrant pairedGrant;
    PairedHelperLifecycle receiver;
    ScopedHelperAction helperAction;
    bool staticHelper;
#endif
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    bool dellReceiver;
    DellReceiverOperation dellOperation;
    DellReceiverCommandAdmission dellAdmission;
    uint8_t dellTransaction[16], dellBulk[16];
    bool dellResultReady;
    uint8_t dellOutcome, dellResultSlot, dellPublisherStatus;
    uint64_t dellTrialId;
#endif
};
Job jobs[MaxJobs]{};
KMutex lock{};bool launchInhibited=false;
struct Guard { Guard(){KMutexLock(&lock);} ~Guard(){KMutexUnlock(&lock);} };
char responseBytes[4096];uint32_t responseLength;
struct Response {
    Guard guard;
    Response(){responseLength=0;}
    ~Response(){responseBytes[responseLength]=0;DebugChannelSend(responseBytes);}
};
const char* StateName(State state) {
    switch(state) {
    case State::Uploading:return "uploading";case State::Queued:return "queued";
    case State::Running:return "running";case State::Complete:return "completed";
    case State::Failed:return "failed";
    }return "unknown";
}
void Send(const char* text) {
    while(*text && responseLength<sizeof(responseBytes)-1) responseBytes[responseLength++]=*text++;
}
void Number(uint64_t value) {
    char buf[24];uint32_t n=0;
    do {buf[n++]=char('0'+value%10);value/=10;} while(value);
    char forward[24];for(uint32_t i=0;i<n;++i) forward[i]=buf[n-i-1];forward[n]=0;Send(forward);
}
void Field(const char* name,uint64_t value) {Send(",\"");Send(name);Send("\":");Number(value);}
void Error(const char* error) {Send("{\"job_error\":\"");Send(error);Send("\"}\n");}
void Status(const Job& job) {
    Send("{\"job_id\":\"");Send(job.id);Send("\",\"state\":\"");Send(StateName(job.state));Send("\"");
    Field("received",job.received);Field("request_size",job.size);Field("pid",job.pid);
    Field("incarnation",job.incarnation);Field("live_tasks",job.tasks);Field("original_group_tasks",job.groupTasks);
    Send(",\"leader_exited\":");Send(job.leaderExited?"true":"false");
    Send(",\"terminate_requested\":");Send(job.terminateRequested?"true":"false");
    Send(",\"exit_collected\":");Send(job.waited?"true":"false");
    Field("wait_status",static_cast<uint32_t>(job.waitStatus));
    Send(",\"stdout_eof\":");Send(job.output[0].eof?"true":"false");
    Send(",\"stderr_eof\":");Send(job.output[1].eof?"true":"false");
    Field("stdout_bytes",job.output[0].total);Field("stderr_bytes",job.output[1].total);
    Field("stdout_full_waits",job.output[0].fullWaits);Field("stderr_full_waits",job.output[1].fullWaits);
    DebugJobBudgetSnapshot budget{};
    if(SchedulerDebugJobBudgetSnapshot(job.tag,budget)) {
        Field("task_limit",budget.limit);Field("reserved_tasks",budget.reserved);
        Field("peak_reserved_tasks",budget.peak);Field("denied_births",budget.denied);
    }
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    if (job.dellResultReady) {
        Send(",\"dell_update_result\":{\"outcome\":"); Number(job.dellOutcome);
        Field("slot_ascii", job.dellResultSlot);
        Field("trial_id", job.dellTrialId);
        Field("publisher_status", job.dellPublisherStatus);
        Send("}");
    }
#endif
    if (job.error) {Send(",\"error\":\"");Send(job.error);Send("\"");}
    Send("}\n");
}
bool Recyclable(const Job& job) {
    return (job.state==State::Complete || job.state==State::Failed) &&
           job.output[0].fetchedEof && job.output[1].fetchedEof;
}
bool WasEvicted(const char* id) {
    for(const auto& old:evicted)
        if(old[0] && !strcmp(old,id))return true;
    return false;
}
bool Recycle(Job& job) {
    // A failed commit can register a budget before allocating its worker.
    // Clear that unused budget before anyone reuses the slot's tag.
    if(!SchedulerForgetDebugJobBudget(job.tag))return false;
    memcpy(evicted[nextEvicted],job.id,sizeof(job.id));
    nextEvicted=(nextEvicted+1)%EvictedIds;
    kfree(job.request);
    kfree(job.output[0].bytes);
    kfree(job.output[1].bytes);
    job={};
    return true;
}
void SweepUploads(uint64_t now) {
    for(auto& job:jobs)
        if(job.id[0] && job.state==State::Uploading && now-job.lastUploadProgress>=UploadIdleMs)
            Recycle(job);
}
void ListUploads(uint64_t now) {
    Send("{\"uploads\":[");
    bool first=true;
    for(const auto& job:jobs) {
        if(!job.id[0] || job.state!=State::Uploading)continue;
        if(!first)Send(",");
        first=false;
        Send("{\"job_id\":\"");Send(job.id);Send("\"");
        Field("received",job.received);Field("request_size",job.size);
        Field("idle_ms",now-job.lastUploadProgress);Send("}");
    }
    Send("]");Field("upload_idle_ms",UploadIdleMs);Send("}\n");
}
void Fail(Job& job,const char* error) {
    Guard guard;
    job.error=error;
    job.output[0].eof=job.output[1].eof=true;
    job.state=State::Failed;
}
int Hex(char c) {return c>='0' && c<='9'?c-'0':c>='a' && c<='f'?c-'a'+10:-1;}
bool Decimal(const char* text,uint64_t* out) {
    if (!*text) return false;
    uint64_t v=0;for(;*text;++text) {
        if (*text<'0' || *text>'9' || v>(~uint64_t(0)-uint64_t(*text-'0'))/10) return false;
        v=v*10+uint64_t(*text-'0');
    }*out=v;return true;
}
bool Id(const char* text) {
    for(uint32_t i=0;i<32;++i) if (!text[i] || Hex(text[i])<0) return false;
    return !text[32];
}
void Drain(Output& output,PipeBuffer* pipe) {
    char bytes[4096];uint32_t n;
    // Bound each turn so continuous stdout cannot starve stderr or control.
    for (uint32_t turn=0;turn<16 && (n=pipe->read(bytes,sizeof(bytes)));++turn) {
        { Guard guard;
          for(uint32_t i=0;i<n;++i) output.bytes[(output.total+i)%Retain]=bytes[i];
          output.total+=n; }
        // Ordinary pipe writers already retry on a 10 ms timeout. Their
        // legacy raw waiter pointer is not lifetime-pinned, so this diagnostic
        // reader must never dereference it after a signalled producer exits.
    }
    SpinLockAcquire(&pipe->lock);
    bool eof=pipe->writers==0 && pipe->empty();
    SpinLockRelease(&pipe->lock);
    {Guard guard;output.eof=eof;output.fullWaits=__atomic_load_n(&pipe->fullWriteWaits,__ATOMIC_RELAXED);}
}
void Worker(void* argument) {
    auto& job=*static_cast<Job*>(argument);
    DebugJobRequest request{};
    if (
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
        !job.dellReceiver &&
#endif
        !DebugJobDecode(job.request,job.size,&request)) {
        Fail(job,"Invalid structured request");return;
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    const bool coexistence=DebugBridgeV3HelperCoexistenceImage();
    const auto image=PairedHelperImageKind(request.argv[0]);
    const bool scoped=coexistence && image!=PairedHelperImage::None;
    const bool update=DebugBridgeV3PairedHelperImage() && HelperRole(image)==PairedHelperImage::Update;
    if(scoped) {
        const bool transaction=request.argc>=3 && Id(request.argv[1]) && Id(request.argv[2]) &&
            DebugEpochMatches(request.argv[1]) && !strcmp(request.argv[2],job.id);
        const unsigned suite=job.staticHelper ? BrookBridgeV3OperatorSuite :
            job.pairedGrant.generation ? BrookBridgeV3DeviceIdentitySuite : 0;
        const auto action=HelperLaunchAction(image,suite,coexistence,request.argc,request.argv,transaction);
        if(action==ScopedHelperAction::Denied || request.uid || request.envc) {
            Fail(job,"Receiver launch requires the authenticated suite and exact helper operation");
            return;
        }
        job.helperAction=action;
    } else if(update && !PairedHelperStatusLaunch(request.argv[0],request.argc,request.argv[1]) &&
              !(job.pairedGrant.generation && (request.argc==3 ||
                (request.argc==4 && HelperArgumentEquals(request.argv[3],"--loader"))) &&
                Id(request.argv[1]) && Id(request.argv[2]))) {
        Fail(job,"Paired updater accepts signed STICK transactions or status");return;
    }
    const uint8_t requiredImage=scoped?uint8_t(image):0;
#else
    constexpr uint8_t requiredImage=0;
#endif
    auto* out=PipeBufferCreate(PIPE_BUF_DEFAULT_SIZE);
    auto* err=PipeBufferCreate(PIPE_BUF_DEFAULT_SIZE);
    if (!out || !err) {
        PipeBufferDestroy(out);PipeBufferDestroy(err);
        Fail(job,"Pipe allocation failed");return;
    }
    out->readers=out->writers=1;err->readers=err->writers=1;
    FdEntry fds[3]{};fds[0].type=FdType::DevNull;
    fds[1].type=fds[2].type=FdType::Pipe;
    fds[1].flags=fds[2].flags=1; // ProcessCreate opens fd 1/2 O_WRONLY
    fds[1].handle=out;fds[2].handle=err;
    Process* child = nullptr;
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
    if (job.dellReceiver)
        child = DebugBridgeV3PrepareDellReceiver(job.dellOperation, job.dellAdmission,
            job.dellTransaction, job.dellBulk, fds, job.tag);
    else
#endif
        child=ShellCreateDebugJob(request.argc,request.argv,request.cwd,
                                  request.envc,request.env,request.uid,fds,job.tag,requiredImage);
    if (!child) {
        PipeBufferDestroy(out);PipeBufferDestroy(err);
        Fail(job,"Executable, cwd or process creation failed");return;
    }
    child->parentPid=ProcessCurrent()->tgid;
    {Guard guard;job.pid=child->pid;job.incarnation=child->incarnation;job.tasks=1;job.groupTasks=1;job.state=State::Running;}
    SchedulerAddProcess(child);
    for (;;) {
        Drain(job.output[0],out);Drain(job.output[1],err);
        auto snapshot=SchedulerDebugJobSnapshot(job.tag,job.pid,job.incarnation);
        bool waited;{Guard guard;waited=job.waited;}
        ChildWaitSnapshot result{};
        int wait=waited?0:SchedulerWaitChild(ProcessCurrent(),1,job.pid,4|1,&result);
        bool complete;
        { Guard guard;
          job.leaderExited=job.leaderExited || snapshot.leaderExited || wait==1;
          job.tasks=snapshot.liveTasks;job.groupTasks=snapshot.originalGroupTasks;
          if (wait==1) {job.waited=true;job.waitStatus=result.status;}
          complete=job.waited && !job.tasks && job.output[0].eof && job.output[1].eof;
        }
        if (complete) break;
        SchedulerSleepMs(10);
    }
    // EOF proves there are no remaining writer references. Discard the legacy
    // raw waiter before releasing the final diagnostic reader endpoint.
    PipeBuffer* pipes[2]={out,err};
    for (auto* pipe : pipes) {
        SpinLockAcquire(&pipe->lock);pipe->writerWaiter=nullptr;SpinLockRelease(&pipe->lock);
        PipeReleaseEnd(pipe,false);
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(job.staticHelper && job.helperAction!=ScopedHelperAction::Denied)
        BootStickDrainPairedReceiver(job.incarnation);
    if(job.receiver.Prepared()) {
        BootStickDrainPairedReceiver(job.incarnation);
        DebugBridgeV3HelperDrained();
    }
#endif
    // Publish the terminal state after the worker's final use of the job.
    Guard guard;
    job.state=State::Complete;
}
bool QueueJob(Job& job, uint32_t taskLimit) {
    if (!SchedulerRegisterDebugJobBudget(job.tag, taskLimit)) { Error("Invalid task budget"); return false; }
    auto* out = static_cast<char*>(kmalloc(Retain));
    auto* err = static_cast<char*>(kmalloc(Retain));
    if (!out || !err) {
        kfree(out); kfree(err); Error("Output allocation failed"); return false;
    }
    auto* worker = KernelThreadCreate("debug_job", Worker, &job);
    if (!worker) {
        kfree(out); kfree(err); Error("Worker allocation failed"); return false;
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    (void)DebugBridgeV3CopyJobGrant(job.pairedGrant, job.staticHelper);
#endif
    job.output[0].bytes = out;
    job.output[1].bytes = err;
    job.state = State::Queued;
    SchedulerAddProcess(worker);
    Status(job);
    return true;
}
} // namespace

#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
void DebugJobDellUpdateResult(const Process& owner, uint8_t outcome, uint8_t slot,
                              uint64_t trialId, uint8_t publisherStatus)
{
    Guard guard;
    if (!owner.debugJobId || owner.debugJobId > MaxJobs) return;
    auto& job = jobs[owner.debugJobId - 1];
    if (!job.dellReceiver || job.dellOperation != DellReceiverOperation::Update ||
        job.state != State::Running || job.pid != owner.pid || job.incarnation != owner.incarnation ||
        job.dellResultReady) return;
    job.dellResultReady = true;
    job.dellOutcome = outcome;
    job.dellResultSlot = slot;
    job.dellPublisherStatus = publisherStatus;
    job.dellTrialId = trialId;
}

void DebugJobStartDellReceiver(const char (&id)[33], DellReceiverOperation operation,
    const DellReceiverCommandAdmission& admission, const uint8_t (&transaction)[16], const uint8_t (&bulkId)[16])
{
    Response response;
    if (launchInhibited) { Error("Shutdown in progress"); return; }
    const auto now = ApicTickCount();
    SweepUploads(now);
    Job* spare = nullptr;
    unsigned active = 0;
    for (auto& job : jobs) {
        if (!job.id[0]) {
            if (!spare) spare = &job;
            continue;
        }
        if (!strcmp(job.id, id)) {
            if (!job.dellReceiver || job.dellOperation != operation ||
                !BrookUpdateEqual(job.dellTransaction, transaction, sizeof(transaction)) ||
                !BrookUpdateEqual(job.dellBulk, bulkId, sizeof(bulkId)) ||
                !BrookUpdateEqual(job.dellAdmission.operatorId, admission.operatorId, sizeof(admission.operatorId)))
                Error("Request ID data mismatch");
            else Status(job);
            return;
        }
        if (job.dellReceiver && BrookUpdateEqual(job.dellTransaction, transaction, sizeof(transaction))) {
            Error("Use the original job ID for this receiver transaction");
            return;
        }
        if (job.state == State::Uploading || job.state == State::Queued || job.state == State::Running) ++active;
    }
    if (WasEvicted(id)) { Error("Job result expired"); return; }
    if (active >= MaxActive) { Error("Job capacity exceeded"); return; }
    if (!spare) {
        for (auto& job : jobs) {
            if (!Recyclable(job) || (spare && job.lastAccess >= spare->lastAccess)) continue;
            DebugJobBudgetSnapshot budget{};
            if (SchedulerDebugJobBudgetSnapshot(job.tag, budget) && budget.reserved) continue;
            spare = &job;
        }
        if (!spare || !Recycle(*spare)) { Error("Job capacity exceeded"); return; }
    }
    memcpy(spare->id, id, sizeof(id));
    spare->tag = uint64_t(spare - jobs) + 1;
    spare->lastAccess = ++accessClock;
    spare->dellReceiver = true;
    spare->dellOperation = operation;
    spare->dellAdmission = admission;
    memcpy(spare->dellTransaction, transaction, sizeof(transaction));
    memcpy(spare->dellBulk, bulkId, sizeof(bulkId));
    if (!QueueJob(*spare, 4)) {
        SchedulerForgetDebugJobBudget(spare->tag);
        *spare = {};
    }
}
#endif

void DebugJobsSweepUploads() {
    Guard guard;
    SweepUploads(ApicTickCount());
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
ScopedHelperAction DebugJobStaticHelperAction(const Process& process)
{
    if(!DebugBridgeV3HelperCoexistenceImage() || process.euid || process.userNamespace ||
       !process.debugJobId || process.debugJobId>MaxJobs ||
       HelperSuite(PairedHelperImage(process.debugPairedHelperImage),true)!=BrookBridgeV3OperatorSuite)
        return ScopedHelperAction::Denied;
    Guard guard;
    const auto& job=jobs[process.debugJobId-1];
    if(!job.staticHelper || job.state!=State::Running || job.incarnation!=process.incarnation || job.pid!=process.pid)
        return ScopedHelperAction::Denied;
    return job.helperAction;
}

bool DebugJobHelperBindAllowed(const Process& process,uint16_t port)
{
    if(!DebugBridgeV3HelperCoexistenceImage() || (port!=1235 && port!=1236))return true;
    if(!process.debugJobId)return !process.debugRemoteShell;
    const auto action=DebugJobStaticHelperAction(process);
    if(action==ScopedHelperAction::Update)return port==1235;
    if(action==ScopedHelperAction::Bulk)return port==1236;
    const auto image=PairedHelperImage(process.debugPairedHelperImage);
    if(process.euid || process.userNamespace || process.debugJobId>MaxJobs ||
       HelperSuite(image,true)!=BrookBridgeV3DeviceIdentitySuite ||
       port!=(HelperRole(image)==PairedHelperImage::Update?1235:1236))return false;
    Guard guard;
    const auto& job=jobs[process.debugJobId-1];
    return job.pairedGrant.generation && job.state==State::Running && job.receiver.Prepared() &&
           job.incarnation==process.incarnation && job.pid==process.pid;
}

bool DebugJobPairedStickDispatched(const Process& process)
{
    const auto image=PairedHelperImage(process.debugPairedHelperImage);
    if(process.euid || process.userNamespace || !process.debugJobId || process.debugJobId>MaxJobs ||
       HelperRole(image)!=PairedHelperImage::Update ||
       HelperSuite(image,DebugBridgeV3HelperCoexistenceImage())!=BrookBridgeV3DeviceIdentitySuite)return false;
    Guard guard;
    const auto& job=jobs[process.debugJobId-1];
    return job.pairedGrant.generation && job.state==State::Running && job.receiver.Dispatched() &&
           job.incarnation==process.incarnation && job.pid==process.pid;
}

bool DebugJobPairedStickStatusGrant(const Process& process,DebugPairedGrant& grant)
{
    const auto image=PairedHelperImage(process.debugPairedHelperImage);
    if(process.euid || process.userNamespace || !process.debugJobId || process.debugJobId>MaxJobs ||
       HelperRole(image)!=PairedHelperImage::Update ||
       HelperSuite(image,DebugBridgeV3HelperCoexistenceImage())!=BrookBridgeV3DeviceIdentitySuite)return false;
    Guard guard;
    const auto& job=jobs[process.debugJobId-1];
    if(!job.pairedGrant.generation || !Id(job.id) || job.state!=State::Running ||
       job.incarnation!=process.incarnation || job.pid!=process.pid || job.receiver.Prepared())return false;
    DebugJobRequest launch{};
    if(!DebugJobDecode(job.request,job.size,&launch) ||
       !PairedHelperStatusLaunch(launch.argv[0],launch.argc,launch.argc==2?launch.argv[1]:nullptr))return false;
    grant=job.pairedGrant;
    return true;
}

bool DebugJobPairedReceiver(Process& process,const BrookPairedHelperRequest& receiver,
                            DebugPairedGrant& grant,uint32_t phase,bool transition)
{
    if(process.euid || process.userNamespace || !process.debugJobId || process.debugJobId>MaxJobs ||
       !BrookPairedHelperSupported(receiver))
        return false;
    Guard guard;
    auto& job=jobs[process.debugJobId-1];
    if(!job.pairedGrant.generation || job.state!=State::Running ||
       job.incarnation!=process.incarnation || job.pid!=process.pid)
        return false;
    DebugJobRequest launch{};
    const auto image=PairedHelperImage(process.debugPairedHelperImage);
    if(!DebugJobDecode(job.request,job.size,&launch) || launch.argc<3 ||
       HelperSuite(image,DebugBridgeV3HelperCoexistenceImage())!=BrookBridgeV3DeviceIdentitySuite ||
       image!=PairedHelperImageKind(launch.argv[0]) ||
       !Id(launch.argv[1]) || !Id(launch.argv[2]) ||
       strcmp(job.id,launch.argv[2]))
        return false;
    for(unsigned i=0;i<16;++i) {
        const auto decode=[i](const char* text){return uint8_t((Hex(text[2*i])<<4)|Hex(text[2*i+1]));};
        if(decode(launch.argv[1])!=receiver.boot[i] || decode(job.id)!=receiver.transaction[i])
            return false;
    }
    if(receiver.protocol==BrookBridgeV3Update) {
        if(HelperRole(image)!=PairedHelperImage::Update || receiver.operation!=3 ||
           launch.argc!=3)
            return false;
    } else if(receiver.protocol==BrookBridgeV3Bulk) {
        static constexpr const char* actions[]={"put","get","getz","frame","framez"};
        const bool profile=HelperRole(image)==PairedHelperImage::Profile;
        if((!profile && HelperRole(image)!=PairedHelperImage::Bulk) ||
           launch.argc<4 || launch.argc>5 || !receiver.operation ||
           receiver.operation>sizeof(actions)/sizeof(actions[0]) ||
           (profile && receiver.operation!=1) || strcmp(launch.argv[3],actions[receiver.operation-1]))
            return false;
    } else return false;
    if(!job.receiver.Apply(phase,transition))return false;
    grant=job.pairedGrant;
    return true;
}
#endif

void DebugJobsSetLaunchInhibited(bool inhibited) {Guard guard;launchInhibited=inhibited;}
bool DebugJobsActive() {
    Guard guard;for(const auto& job:jobs)if(job.id[0]&&(job.state==State::Queued||job.state==State::Running))return true;
    return false;
}
bool DebugJobHandleCommand(const char* command) {
    const char* prefix="bridge job ";uint32_t p=0;
    while(prefix[p] && command[p]==prefix[p]) ++p;
    if(prefix[p]) return false;
    Response response;
    char line[224];uint32_t n=0;
    while(command[p] && n<sizeof(line)-1) line[n++]=command[p++];
    if(command[p]) {Error("Command too long");return true;}line[n]=0;
    const char* args[6];uint32_t count=0;char* at=line;
    while(*at && count<6) {
        args[count++]=at;while(*at && *at!=' ') ++at;
        if(*at) {*at++=0;if(!*at) {Error("Invalid fields");return true;}}
    }
    if(*at || !count) {Error("Invalid fields");return true;}
    if(count==1 && !strcmp(args[0],"caps")) {
        char boot[33];DebugEpochCopy(boot);Send("{\"boot_id\":\"");Send(boot);Send("\",\"job_api\":2,\"terminate_api\":1,\"task_budget_version\":1,\"max_task_limit\":1023,\"max_request_bytes\":32768,\"max_jobs\":256,\"max_active\":8,\"retained_stream_bytes\":65536,\"dedup_retention\":\"recent\",\"evicted_id_window\":1024,\"stdin\":\"null\",\"auto_window\":false,\"upload_control_api\":1");Field("upload_idle_ms",UploadIdleMs);Send("}\n");return true;
    }
    if(count<2 || !DebugEpochMatches(args[count-1])) {Error("Stale guest boot");return true;}
    --count; // All operation reads and writes carry the expected boot epoch.
    const uint64_t now=ApicTickCount();
    SweepUploads(now);
    if(count==1 && !strcmp(args[0],"uploads")) {ListUploads(now);return true;}
    if(count<2 || !Id(args[1])) {Error("Invalid job ID");return true;}
    Job* job=nullptr;Job* free=nullptr;uint32_t active=0;
    for(uint32_t i=0;i<MaxJobs;++i) {
        if(!jobs[i].id[0]) {if(!free) free=&jobs[i];continue;}
        if(!strcmp(jobs[i].id,args[1])) job=&jobs[i];
        if(jobs[i].state==State::Uploading || jobs[i].state==State::Queued || jobs[i].state==State::Running) ++active;
    }
    if(job) job->lastAccess=++accessClock;
    if(!job && WasEvicted(args[1])) {Error("Job result expired");return true;}
    if(!strcmp(args[0],"begin") && count==3) {
        uint64_t size;if(!Decimal(args[2],&size) || size<16 || size>DebugJobMaxRequest) {Error("Invalid request size");return true;}
        if(job) {
            if(job->size!=size) Error("Request ID size mismatch");else Status(*job);
            return true;
        }
        if(launchInhibited){Error("Shutdown in progress");return true;}
        if(active>=MaxActive) {Error("Job capacity exceeded");return true;}
        Job* victim=nullptr;
        if(!free) {
            for(auto& candidate:jobs) {
                if(!Recyclable(candidate) || (victim && candidate.lastAccess>=victim->lastAccess))
                    continue;
                DebugJobBudgetSnapshot budget{};
                if(SchedulerDebugJobBudgetSnapshot(candidate.tag,budget) && budget.reserved)
                    continue;
                victim=&candidate;
            }
            if(!victim) {Error("Job capacity exceeded");return true;}
        }
        auto* request=static_cast<uint8_t*>(kmalloc(size));
        if(!request) {Error("Request allocation failed");return true;}
        if(victim) {
            if(!Recycle(*victim)) {
                kfree(request);Error("Job capacity exceeded");return true;
            }
            free=victim;
        }
        job=free;memcpy(job->id,args[1],33);job->request=request;job->size=size;
        job->lastAccess=++accessClock;job->lastUploadProgress=now;
        job->tag=uint64_t(job-jobs)+1;job->state=State::Uploading;Status(*job);return true;
    }
    if(!job) {Error("Unknown job");return true;}
    if(!strcmp(args[0],"cancel-upload") && count==2) {
        if(job->state!=State::Uploading) {Error("Job is not uploading");return true;}
        if(!Recycle(*job)) {Error("Job slot is still in use");return true;}
        Send("{\"job_id\":\"");Send(args[1]);Send("\",\"state\":\"cancelled\"}\n");
        return true;
    }
    if(!strcmp(args[0],"put") && count==4) {
        uint64_t offset;if(!Decimal(args[2],&offset)) {Error("Invalid offset");return true;}
        uint32_t length=0;while(args[3][length]) ++length;
        if(!length || length>128 || length%2 || offset>job->received || offset+length/2>job->size ||
           (offset<job->received && offset+length/2>job->received)) {Error("Invalid chunk extent");return true;}
        uint8_t bytes[64];for(uint32_t i=0;i<length/2;++i) {
            int a=Hex(args[3][i*2]),b=Hex(args[3][i*2+1]);
            if(a<0 || b<0) {Error("Invalid chunk encoding");return true;}bytes[i]=uint8_t(a*16+b);
        }
        if(offset<job->received) {
            if(memcmp(job->request+offset,bytes,length/2)) {Error("Request ID data mismatch");return true;}
        } else {
            if(job->state!=State::Uploading) {Error("Request is immutable");return true;}
            memcpy(job->request+offset,bytes,length/2);job->received+=length/2;
            job->lastUploadProgress=now;
        }
        Status(*job);return true;
    }
    if(!strcmp(args[0],"commit") && count==2) {
        if(job->state!=State::Uploading) {Status(*job);return true;}
        if(launchInhibited){Error("Shutdown in progress");return true;}
        if(job->received!=job->size) {Error("Incomplete request");return true;}
        DebugJobRequest request{};
        if(!DebugJobDecode(job->request,job->size,&request)) {Error("Invalid structured request");return true;}
        (void)QueueJob(*job, request.taskLimit);
        return true;
    }
    if(!strcmp(args[0],"status") && count==2) {Status(*job);return true;}
    // This operates on the existing job rather than allocating another slot.
    // Keep the Process reference and verify its incarnation and job lineage so
    // PID reuse cannot signal an unrelated process. A repeated request must
    // not deliver SIGTERM twice. Completion still requires the normal drain.
    if(!strcmp(args[0],"terminate") && count==2) {
        if(job->terminateRequested || job->state==State::Complete || job->state==State::Failed) {Status(*job);return true;}
        if(job->state!=State::Running || !job->pid || !job->incarnation) {Error("Job leader not running");return true;}
        Process* target=SchedulerFindProcessReference(job->pid);
        if(!target) {Error("Job leader unavailable");return true;}
        const bool matches=target->incarnation==job->incarnation && target->debugJobId==job->tag &&
            target->state!=ProcessState::Terminated;
        const int result=matches?ProcessSendSignal(target,15):-1;
        ProcessUnref(target);
        if(result) {Error("Job leader unavailable or signal failed");return true;}
        job->terminateRequested=true;Status(*job);return true;
    }
    if(!strcmp(args[0],"read") && count==5) {
        uint64_t offset,limit;
        if((strcmp(args[2],"out") && strcmp(args[2],"err")) || !Decimal(args[3],&offset) ||
           !Decimal(args[4],&limit) || !limit || limit>1024) {Error("Invalid stream cursor");return true;}
        auto& output=job->output[!strcmp(args[2],"err")?1:0];
        if(offset>output.total) {Error("Cursor is ahead of output");return true;}
        uint64_t first=output.total>Retain?output.total-Retain:0;
        uint64_t start=offset<first?first:offset;
        uint64_t length=output.total-start;if(length>limit) length=limit;
        const uint64_t next=start+length;
        const bool eof=output.eof && next==output.total;
        // Only advance contiguous coverage. Bytes already overwritten in the
        // bounded ring are acknowledged as dropped by this reply.
        if((offset<=output.fetched || offset<=first) && next>=output.fetched) {
            output.fetched=next;
            output.fetchedEof=eof;
        }
        Send("{\"start\":");Number(start);Field("next",next);Field("dropped",start-offset);
        Send(",\"eof\":");Send(eof?"true":"false");
        Send(",\"hex\":\"");char encoded[2049];const char* hex="0123456789abcdef";
        for(uint32_t i=0;i<length;++i) {uint8_t c=output.bytes[(start+i)%Retain];encoded[i*2]=hex[c>>4];encoded[i*2+1]=hex[c&15];}
        encoded[length*2]=0;Send(encoded);Send("\"}\n");return true;
    }
    Error("Unknown job command");return true;
}
}
