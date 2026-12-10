#include "rtx_pairing_worker_syscall.h"

#include "apic.h"
#include "debug_bridge_v3.h"
#include "monocypher.h"
#include "pipe.h"
#include "process.h"
#include "rtx_pairing_worker_lease.h"
#include "sync/kmutex.h"
#include "user_copy.h"
#include "tsc_clock.h"

namespace brook {
namespace {
KMutex workerLock{};
const RtxPairingWorkerService* installed=nullptr;

struct Guard {
    Guard() { KMutexLock(&workerLock); }
    ~Guard() { KMutexUnlock(&workerLock); }
};

bool ExactService(const RtxPairingWorkerService& service,uint64_t incarnation,uint64_t generation)
{
    return installed==&service && incarnation && generation &&
        service.worker->identity.incarnation==incarnation &&
        service.worker->proof.serviceGeneration==generation;
}

bool BindWorker(void* context,const RtxPairingWorkerAttachment& attachment)
{
    auto& service=*static_cast<RtxPairingWorkerService*>(context);
    Guard lock;
    if(installed || service.worker!=&attachment || !service.ipc || !service.read ||
       !service.endpoint || !service.approve || !attachment.proof.Valid() ||
       !(service.read(service.context)==attachment.proof) || !service.ipc->Bind(attachment))return false;
    installed=&service;
    return true;
}

void RollbackWorker(void* context,const RtxPairingWorkerAttachment& attachment)
{
    auto& service=*static_cast<RtxPairingWorkerService*>(context);
    (void)RtxPairingCollectWorkerExit(service,attachment.identity.incarnation,
                                      attachment.proof.serviceGeneration);
}

bool OwnedService(const Process* task)
{
    return installed && g_rtxPairingWorkerLease.Current(installed->worker->identity.incarnation) &&
        RtxPairingProcessMatches(installed->worker->identity,task);
}

// Caller holds workerLock. Only the kernel holds the writer end of fd 0.
bool SendAction(const BrookPairingWorkerRequest& request)
{
    if(!installed || !g_rtxPairingWorkerLease.Current(installed->worker->identity.incarnation))return false;
    PipeBuffer* actions=installed->worker->actions;
    if(!actions || !__atomic_load_n(&actions->readers,__ATOMIC_ACQUIRE) ||
       actions->write(reinterpret_cast<const char*>(&request),sizeof(request),true)!=sizeof(request))
        return false;
    PipePollNotify(actions,pipe_poll_bits::In);
    return true;
}
} // namespace

bool RtxPairingWorkerCodeIdentity(const RtxPairingWorkerService& service,uint64_t incarnation,
                                  uint64_t serviceGeneration,uint64_t guarded,uint64_t now,
                                  RtxPairingPaintIdentity& identity)
{
    identity={};
    Guard lock;
    uint64_t state=0,code=0;
    // No capture-fence check: this gates the request for the code stage.
    if(!ExactService(service,incarnation,serviceGeneration) || !g_rtxPairingWorkerLease.Current(incarnation) ||
       service.worker->proof.privacyGeneration!=guarded ||
       !service.ipc->CodeGenerations(service.read(service.context),guarded,now,state,code))return false;
    identity={guarded,state,code};
    return true;
}

bool RtxPairingWorkerListenerClosed(const RtxPairingWorkerService& service,uint64_t incarnation,
                                     uint64_t serviceGeneration,uint64_t guarded)
{
    Guard lock;
    if(!ExactService(service,incarnation,serviceGeneration) ||
       service.worker->proof.privacyGeneration!=guarded)return false;
    return service.ipc->ListenerClosed(guarded);
}

bool RtxPairingWorkerServiceDrained(const RtxPairingWorkerService& service,uint64_t incarnation,
                                    uint64_t serviceGeneration)
{
    Guard lock;
    return ExactService(service,incarnation,serviceGeneration) && service.ipc->Drained();
}

bool RtxPairingRuntimeRecoveryIdentity(BrookPairingWorkerRecovery& out)
{
    Guard lock;
    out={};
    return installed && installed->ipc->RecoveryIdentity(out);
}

bool RtxPairingConfirmRestore(const BrookPairingWorkerRecovery& shown)
{
    Guard lock;
    if(!installed || !installed->ipc->AuthorizeRestore(shown))return false;
    const BrookPairingWorkerRequest request{BROOK_PAIR_RESTORE,0,{},shown.generation};
    return SendAction(request);
}

bool RtxPairingRequestDisable()
{
    // Fail closed first: paired Command ends now, whatever the worker does.
    DebugBridgeV3RevokeLocalPairing();
    Guard lock;
    const BrookPairingWorkerRequest request{BROOK_PAIR_DISABLE,0,{},0};
    return SendAction(request);
}

RtxPairingWorkerPublication RtxPairingWorkerServicePublication(RtxPairingWorkerService& service)
{
    return {BindWorker,RollbackWorker,&service};
}

bool RtxPairingOpenWorkerService(const RtxPairingWorkerService& service,uint64_t incarnation,
                                 uint64_t serviceGeneration,uint64_t prompt,uint64_t guarded,uint64_t deadline)
{
    Guard lock;
    const auto now=ApicTickCount();
    if(!ExactService(service,incarnation,serviceGeneration) ||
       !g_rtxPairingWorkerLease.Current(incarnation) || deadline<=now ||
       !(service.read(service.context)==service.worker->proof))return false;
    // Controller tickets run on the scheduler tick. Worker reports and the
    // displayed clock run on CLOCK_MONOTONIC, with its independent epoch.
    return service.ipc->Open(prompt,guarded,deadline,ElapsedClockNs()/1000000+deadline-now);
}

bool RtxPairingFenceWorkerService(const RtxPairingWorkerService& service,uint64_t incarnation,
                                  uint64_t serviceGeneration)
{
    Guard lock;
    if(!ExactService(service,incarnation,serviceGeneration))return false;
    service.ipc->Fence();
    return true;
}

bool RtxPairingPaintWorkerView(const RtxPairingWorkerService& service,uint64_t incarnation,
                               uint64_t serviceGeneration,RtxPairingPaintIdentity identity,
                               RtxPairingRaster& raster,const ChromeStyle& style)
{
    Guard lock;
    debug_pairing::LocalView view{};
    const uint64_t now=ApicTickCount();
    const bool checked=ExactService(service,incarnation,serviceGeneration) &&
        service.worker->proof.privacyGeneration==identity.guard &&
        g_rtxPairingCaptureFence.Holds(identity.guard,true) &&
        service.ipc->PrivateView(service.read(service.context),identity.guard,now,view);
    const bool painted=checked &&
        RtxPairingPaintCheckedView(raster,g_rtxPairingCaptureFence,identity,view,style,ElapsedClockNs()/1000000);
    const uint64_t current=ApicTickCount();
    const bool currentPaint=painted && current>=now &&
        g_rtxPairingCaptureFence.Holds(identity.guard,true) &&
        service.ipc->PrivateView(service.read(service.context),identity.guard,current,view) &&
        view.stateGeneration==identity.state && view.codeGeneration==identity.code;
    crypto_wipe(&view,sizeof(view));
    if(!currentPaint)raster.ClearPrepared();
    return currentPaint;
}

bool RtxPairingRefreshWorkerCountdown(const RtxPairingWorkerService& service,uint64_t incarnation,
                                      uint64_t serviceGeneration,RtxPairingPaintIdentity identity,
                                      RtxPairingRaster& raster,const ChromeStyle& style)
{
    Guard lock;
    debug_pairing::LocalView view{};
    const uint64_t now=ApicTickCount();
    const bool painted=ExactService(service,incarnation,serviceGeneration) &&
        service.worker->proof.privacyGeneration==identity.guard &&
        g_rtxPairingCaptureFence.Holds(identity.guard,true) &&
        service.ipc->PrivateView(service.read(service.context),identity.guard,now,view) &&
        RtxPairingPaintCountdown(raster,g_rtxPairingCaptureFence,identity,view,style,ElapsedClockNs()/1000000);
    crypto_wipe(&view,sizeof(view));
    return painted;
}

bool RtxPairingCollectWorkerExit(const RtxPairingWorkerService& service,uint64_t incarnation,
                                 uint64_t serviceGeneration,bool* disableCommitted)
{
    Guard lock;
    if(!ExactService(service,incarnation,serviceGeneration) ||
       g_rtxPairingWorkerLease.Current(incarnation))return false;
    if(disableCommitted) {
        const auto status=service.ipc->PublicStatus();
        *disableCommitted=service.worker->proof.purpose==BROOK_PAIR_PURPOSE_DISABLE &&
            status.stateGeneration && status.state==debug_pairing::LocalState::Off && !status.error;
    }
    service.ipc->WorkerEnded(incarnation);
    installed=nullptr;
    return true;
}

int64_t sys_brook_rtx_pairing_worker(uint64_t op,uint64_t address,uint64_t bytes,
                                     uint64_t a,uint64_t b,uint64_t c)
{
    if(a || b || c)return -22;
    const auto* task=ProcessCurrent();
    {
        Guard lock;
        if(!OwnedService(task))return -13;
    }

    if(op==BROOK_PAIRING_WORKER_INFO && bytes==sizeof(BrookPairingWorkerInfo)) {
        BrookPairingWorkerInfo info{};
        {
            Guard lock;
            if(!OwnedService(task))return -13;
            const auto proof=installed->read(installed->context);
            if(!installed->ipc->Info(task,proof,installed->endpoint(installed->context),
                                     ApicTickCount(),info))return -13;
        }
        return CopyToUser(address,&info,sizeof(info))?0:-14;
    }
    if(op==BROOK_PAIRING_WORKER_STATUS && bytes==sizeof(BrookPairingWorkerStatus)) {
        BrookPairingWorkerStatus report{};
        const bool copied=CopyFromUser(&report,address,sizeof(report));
        bool accepted=false;
        if(copied) {
            Guard lock;
            if(OwnedService(task))
                accepted=installed->ipc->Report(task,installed->read(installed->context),report,ApicTickCount(),ElapsedClockNs()/1000000);
        }
        crypto_wipe(&report,sizeof(report));
        return accepted?0:copied?-13:-14;
    }
    if((op==BROOK_PAIRING_WORKER_CODE_ACTIVE || op==BROOK_PAIRING_WORKER_ENROLL_BEGIN) &&
       bytes==sizeof(BrookPairingWorkerGrant)) {
        BrookPairingWorkerGrant grant{};
        if(!CopyFromUser(&grant,address,sizeof(grant)))return -14;
        Guard lock;
        if(!OwnedService(task))return -13;
        const auto proof=installed->read(installed->context);
        const uint64_t now=ApicTickCount();
        const bool allowed=op==BROOK_PAIRING_WORKER_CODE_ACTIVE?
            installed->ipc->CodeActive(task,proof,grant,now):
            installed->ipc->Begin(task,proof,grant,now,installed->approve,installed->context);
        return allowed?0:-13;
    }
    if(op==BROOK_PAIRING_WORKER_ENROLL_END && bytes==sizeof(BrookPairingWorkerEnrollment)) {
        BrookPairingWorkerEnrollment report{};
        if(!CopyFromUser(&report,address,sizeof(report)))return -14;
        Guard lock;
        if(!OwnedService(task))return -13;
        return installed->ipc->Finish(task,installed->read(installed->context),report)?0:-5;
    }
    if(op==BROOK_PAIRING_WORKER_ENROLL_RELEASE && bytes==sizeof(BrookPairingWorkerGrant)) {
        BrookPairingWorkerGrant grant{};
        if(!CopyFromUser(&grant,address,sizeof(grant)))return -14;
        Guard lock;
        if(!OwnedService(task))return -13;
        return installed->ipc->Release(task,grant)?0:-13;
    }
    if(op==BROOK_PAIRING_WORKER_FENCE && !address && !bytes) {
        Guard lock;
        if(!OwnedService(task))return -13;
        BrookPairingWorkerInfo ignored{};
        if(!installed->ipc->Info(task,installed->read(installed->context),{},ApicTickCount(),ignored))
            return -13;
        installed->ipc->Fence();
        return 0;
    }
    if(op==BROOK_PAIRING_WORKER_POLICY && bytes==sizeof(BrookPairingWorkerPolicy)) {
        BrookPairingWorkerPolicy policy{};
        const bool copied=CopyFromUser(&policy,address,sizeof(policy));
        bool published=false;
        if(copied) {
            Guard lock;
            if(OwnedService(task))
                published=installed->ipc->Policy(task,installed->read(installed->context),policy);
        }
        crypto_wipe(&policy,sizeof(policy));
        return published?0:copied?-13:-14;
    }
    if(op==BROOK_PAIRING_WORKER_RECOVERY && bytes==sizeof(BrookPairingWorkerRecovery)) {
        BrookPairingWorkerRecovery identity{};
        if(!CopyFromUser(&identity,address,sizeof(identity)))return -14;
        Guard lock;
        if(!OwnedService(task))return -13;
        return installed->ipc->Recovery(task,installed->read(installed->context),identity)?0:-13;
    }
    if(op==BROOK_PAIRING_WORKER_REVOKE && !address && !bytes) {
        {
            Guard lock;
            if(!OwnedService(task))return -13;
        }
        // Revoking is always permitted to the exact worker; it never grants.
        DebugBridgeV3RevokeLocalPairing();
        return DebugBridgeV3LocalCommandsDrained()?0:-11;
    }
    return -95;
}

} // namespace brook
