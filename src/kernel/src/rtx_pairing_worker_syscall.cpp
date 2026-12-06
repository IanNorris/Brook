#include "rtx_pairing_worker_syscall.h"

#include "apic.h"
#include "monocypher.h"
#include "process.h"
#include "rtx_pairing_worker_lease.h"
#include "sync/kmutex.h"
#include "user_copy.h"

namespace brook {
namespace {
KMutex workerLock{};
const RtxPairingWorkerService* installed=nullptr;

struct Guard {
    Guard() { KMutexLock(&workerLock); }
    ~Guard() { KMutexUnlock(&workerLock); }
};

bool OwnedService(const Process* task)
{
    return installed && g_rtxPairingWorkerLease.Current(installed->worker->identity.incarnation) &&
        RtxPairingProcessMatches(installed->worker->identity,task);
}
} // namespace

bool RtxPairingInstallWorkerService(const RtxPairingWorkerService* service)
{
    Guard lock;
    if(installed && !installed->ipc->Drained())return false;
    if(service && (installed || !service->ipc || !service->worker ||
                   !service->read || !service->endpoint || !service->approve))return false;
    installed=service;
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
                accepted=installed->ipc->Report(task,installed->read(installed->context),report,ApicTickCount());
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
    // Ordinary bridge policy publication remains held, including warm restore.
    return -95;
}

} // namespace brook
