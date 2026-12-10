#include "rtx_pairing_start.h"
#include "update/payload.h"

#include "debug_bridge_v3.h"
#include "pipe.h"
#include "process.h"
#include "rtx_pairing_worker_lease.h"
#include "scheduler.h"
#include "usb_system.h"

namespace brook {

int RtxPairingStartWorker(RtxPairingWorkerAttachment& attachment,RtxPairingReadStartupProof read,
                          void* context,RtxPairingWorkerPublication publication,bool persistent)
{
    if(!read || attachment.actions || bool(publication.bind)!=bool(publication.rollback))return -22;
    if(g_rtxPairingWorkerLease.Owner())return -16;

    // UsbSystemPairingBackingAvailable also requires a running scheduler and
    // denies shutdown, refused or uncertain transport and final sync.
    const auto proof=read(context);
    uint8_t boot[16]{};
    if(!proof.Valid() || !UsbSystemPairingBackingAvailable() || !DebugBridgeV3ReadPairingBootId(boot))
        return -19;

    RtxPairingProcess prepared{};
    const int error=RtxPairingPrepareProcess(prepared);
    if(error)return error;

    const auto discard=[&] {
        ProcessDiscardUnpublished(prepared.task);
        PipeReleaseEnd(prepared.actions,true);
    };
    uint8_t currentBoot[16]{};
    if(!(read(context)==proof) || !UsbSystemPairingBackingAvailable() ||
       !DebugBridgeV3ReadPairingBootId(currentBoot) || !BrookUpdateEqual(boot,currentBoot,sizeof(boot)) ||
       !RtxPairingProcessMatches(prepared.identity,prepared.task)) {
        discard();
        return -116;
    }
    if(!g_rtxPairingWorkerLease.Arm(prepared.identity.incarnation)) {
        discard();
        return -16;
    }

    // The child may dispatch as soon as it is registered. Publish the private
    // action endpoint and its exact image/boot proof before opening that door.
    attachment.actions=prepared.actions;
    attachment.identity=prepared.identity;
    attachment.proof=proof;
    attachment.persistent=persistent && proof.purpose==BROOK_PAIR_PURPOSE_ENROLL;
    __builtin_memcpy(attachment.boot,boot,sizeof(boot));
    const bool bound=!publication.bind || publication.bind(publication.context,attachment);
    const bool current=bound && read(context)==proof && UsbSystemPairingBackingAvailable() &&
        DebugBridgeV3ReadPairingBootId(currentBoot) && BrookUpdateEqual(boot,currentBoot,sizeof(boot));
    if(!current || !SchedulerAddProcessWithSeccomp(prepared.task,nullptr)) {
        g_rtxPairingWorkerLease.Retire(prepared.identity.incarnation);
        if(bound && publication.rollback)publication.rollback(publication.context,attachment);
        attachment={};
        discard();
        return current?-11:-116;
    }
    return 0;
}

} // namespace brook
