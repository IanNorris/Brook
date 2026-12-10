#pragma once

#include "rtx_pairing_process.h"
#include "../../shared/brook_debug_pairing_worker.h"

namespace brook {

struct RtxPairingStartupProof {
    uint64_t displayGeneration=0, privacyGeneration=0, serviceGeneration=0;
    uint32_t heads=0;
    BrookPairingWorkerPurpose purpose=BROOK_PAIR_PURPOSE_ENROLL;

    bool Valid() const {
        if(purpose==BROOK_PAIR_PURPOSE_ENROLL)
            return displayGeneration && privacyGeneration && serviceGeneration && heads && !(heads & ~3u);
        return (purpose==BROOK_PAIR_PURPOSE_BOOT || purpose==BROOK_PAIR_PURPOSE_DISABLE) &&
               serviceGeneration && !displayGeneration && !privacyGeneration && !heads;
    }
    bool operator==(const RtxPairingStartupProof& other) const {
        return displayGeneration==other.displayGeneration && privacyGeneration==other.privacyGeneration &&
               serviceGeneration==other.serviceGeneration && heads==other.heads && purpose==other.purpose;
    }
};

struct RtxPairingWorkerAttachment {
    PipeBuffer* actions=nullptr;
    RtxPairingProcessIdentity identity{};
    RtxPairingStartupProof proof{};
    uint8_t boot[16]{};
    bool persistent=false;
};

// This reader is supplied only by the private kernel controller and must
// report its exact current display, privacy and private-service authority.
// The controller serializes issuance/withdrawal with publication and worker
// control. No public service or user-supplied launch path calls this function.
using RtxPairingReadStartupProof = RtxPairingStartupProof(*)(void*);
struct RtxPairingWorkerPublication {
    bool (*bind)(void*,const RtxPairingWorkerAttachment&)=nullptr;
    void (*rollback)(void*,const RtxPairingWorkerAttachment&)=nullptr;
    void* context=nullptr;
};
int RtxPairingStartWorker(RtxPairingWorkerAttachment& attachment,RtxPairingReadStartupProof read,
                          void* context,RtxPairingWorkerPublication publication={},bool persistent=false);

} // namespace brook
