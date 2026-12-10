#include "rtx_pairing_worker_ipc.h"

#include "debug_bridge_v3.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "update/debug_pairing_state.h"
#include "update/payload.h"
#include "rtx_pairing_worker_lease.h"
#include "usb_system.h"

namespace brook {
namespace {
// The freestanding kernel has no out-of-line memcmp for __builtin_memcmp to
// fall back on; compare the 16-byte boot IDs explicitly.
bool SameBootId(const uint8_t (&a)[16],const uint8_t (&b)[16])
{
    uint8_t diff=0;
    for(unsigned i=0;i<16;++i)diff|=uint8_t(a[i]^b[i]);
    return !diff;
}

bool Nonzero(const void* data,unsigned bytes)
{
    const auto* raw=static_cast<const uint8_t*>(data);
    uint8_t bits=0;
    for(unsigned i=0;i<bytes;++i)bits|=raw[i];
    return bits!=0;
}

bool SameGrant(const BrookPairingWorkerGrant& a,const BrookPairingWorkerGrant& b)
{
    return a.prompt_generation && a.guarded_generation && a.code_generation &&
        a.prompt_generation==b.prompt_generation && a.guarded_generation==b.guarded_generation && a.code_generation==b.code_generation;
}

void Fingerprint(char (&out)[65],const uint8_t (&raw)[32])
{
    constexpr char hex[]="0123456789abcdef";
    for(unsigned i=0;i<32;++i) {
        out[2*i]=hex[raw[i]>>4];
        out[2*i+1]=hex[raw[i]&15];
    }
    out[64]=0;
}

template<unsigned N> bool PrivateField(const char (&data)[N])
{
    return data[0] && !data[N-1];
}

int HexValue(char digit)
{
    if(digit>='0' && digit<='9')return digit-'0';
    if(digit>='a' && digit<='f')return digit-'a'+10;
    return -1;
}

bool ParseFingerprint(uint8_t (&out)[32],const char (&hex)[65])
{
    for(unsigned i=0;i<32;++i) {
        const int high=HexValue(hex[2*i]),low=HexValue(hex[2*i+1]);
        if(high<0 || low<0)return false;
        out[i]=uint8_t(high<<4|low);
    }
    return !hex[64];
}

bool Equal(const void* a,const void* b,unsigned bytes)
{
    return BrookUpdateEqual(static_cast<const uint8_t*>(a),static_cast<const uint8_t*>(b),bytes);
}

// Recomputes the reviewed identity of a record: SHA-256 of the Ed25519
// device public key and of each operator key.
void RecordIdentity(const debug_pairing::StoreState& state,uint8_t (&device)[32],
                    uint8_t (&operators)[debug_pairing::StoreOperators][32])
{
    uint8_t seed[32],secret[64],publicKey[32];
    __builtin_memcpy(seed,state.deviceSeed,sizeof(seed));
    crypto_ed25519_key_pair(secret,publicKey,seed);
    crypto_wipe(secret,sizeof(secret));
    crypto_wipe(seed,sizeof(seed));
    BrookUpdateHash(publicKey,sizeof(publicKey),device);
    for(unsigned i=0;i<debug_pairing::StoreOperators;++i) {
        if(i<state.count)BrookUpdateHash(state.operatorKey[i],32,operators[i]);
        else __builtin_memset(operators[i],0,32);
    }
}

bool ValidRecovery(const BrookPairingWorkerRecovery& identity)
{
    if(!identity.generation || !identity.count || identity.count>debug_pairing::StoreOperators ||
       identity.retention>BROOK_PAIR_RETENTION_PERSISTENT ||
       (identity.retention==BROOK_PAIR_RETENTION_PERSISTENT && identity.count!=1) ||
       Nonzero(identity.reserved,sizeof(identity.reserved)) ||
       !Nonzero(identity.device,sizeof(identity.device)) || !Nonzero(identity.digest,sizeof(identity.digest)))
        return false;
    for(unsigned i=0;i<debug_pairing::StoreOperators;++i)
        if(Nonzero(identity.operators[i],32)!=(i<identity.count))return false;
    return true;
}

bool SameRecovery(const BrookPairingWorkerRecovery& a,const BrookPairingWorkerRecovery& b)
{
    return a.generation==b.generation && a.count==b.count && Equal(&a,&b,sizeof(a));
}

struct DecodedState {
    debug_pairing::StoreState state{};
    uint8_t bytes[debug_pairing::StoreStateBytes]{};
    ~DecodedState() { crypto_wipe(this,sizeof(*this)); }
};

} // namespace

bool RtxPairingWorkerIpc::Bind(const RtxPairingWorkerAttachment& attachment)
{
    if(attachment_.actions || uncertain_ || !attachment.actions || !attachment.proof.Valid() ||
       !g_rtxPairingWorkerLease.Current(attachment.identity.incarnation) ||
       !Nonzero(attachment.boot,sizeof(attachment.boot)))return false;
    if(attachment.proof.purpose==BROOK_PAIR_PURPOSE_BOOT &&
       (!DebugBridgeV3ReadPairedOwner(restoreOwner_) ||
        !Equal(restoreOwner_.boot,attachment.boot,sizeof(attachment.boot))))return false;
    attachment_=attachment;
    return true;
}

bool RtxPairingWorkerIpc::Open(uint64_t prompt,uint64_t guarded,uint64_t deadline,uint64_t monotonicDeadline)
{
    if(!attachment_.actions || attachment_.proof.purpose!=BROOK_PAIR_PURPOSE_ENROLL ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !prompt || !guarded || guarded<=guarded_ || !deadline || active_ || !Drained() || uncertain_ ||
       recovered_)return false;
    WipeView();
    prompt_=prompt;
    guarded_=guarded;
    deadline_=deadline;
    monotonicDeadline_=monotonicDeadline?monotonicDeadline:deadline;
    code_=lastTick_=0;
    active_=true;
    listenerClosed_=false;
    admitted_={};
    return true;
}

void RtxPairingWorkerIpc::WipeView()
{
    crypto_wipe(&view_,sizeof(view_));
    status_.expiryMs=0;
    codeDeadline_=0;
    if(status_.state==debug_pairing::LocalState::CodeVisible)
        status_.state=debug_pairing::LocalState::Ready;
}

void RtxPairingWorkerIpc::Fence()
{
    active_=false;
    WipeView();
}

bool RtxPairingWorkerIpc::ListenerClosed(uint64_t guarded) const
{
    return guarded && guarded == guarded_ && Drained() && !uncertain_ &&
           status_.state != debug_pairing::LocalState::Paired && listenerClosed_;
}

bool RtxPairingWorkerIpc::Clear()
{
    if(!Drained())return false;
    Fence();
    attachment_={};
    status_={};
    admitted_={};
    prompt_=deadline_=code_=0;
    listenerClosed_=false;
    crypto_wipe(enrolledDevice_,sizeof(enrolledDevice_));
    enrolledOwner_=restoreOwner_={};
    recovery_={};
    enrolledEligible_=recovered_=restoreAuthorized_=false;
    // Uncertainty holds the service for this boot. Do not start another
    // writer over a potentially committed file.
    return !uncertain_;
}

bool RtxPairingWorkerIpc::Owner(const Process* task,const RtxPairingStartupProof& proof) const
{
    if(!attachment_.actions || !proof.Valid() || !(attachment_.proof==proof) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !RtxPairingProcessMatches(attachment_.identity,task) || !UsbSystemPairingBackingAvailable())
        return false;
    uint8_t boot[16]{};
    return DebugBridgeV3ReadPairingBootId(boot) && SameBootId(boot,attachment_.boot);
}

bool RtxPairingWorkerIpc::Info(const Process* task,const RtxPairingStartupProof& proof,
                              const BrookPairingWorkerInfo& endpoint,uint64_t now,BrookPairingWorkerInfo& out) const
{
    out={};
    if(!Owner(task,proof) || uncertain_)return false;
    out.version=BROOK_PAIRING_WORKER_VERSION;
    out.machine_kind=BROOK_PAIRING_WORKER_RTX;
    out.purpose=attachment_.proof.purpose;
    out.retention=attachment_.persistent?BROOK_PAIR_RETENTION_PERSISTENT:BROOK_PAIR_RETENTION_SESSION;
    __builtin_memcpy(out.boot,attachment_.boot,sizeof(out.boot));
    __builtin_memcpy(out.address,endpoint.address,sizeof(out.address));
    __builtin_memcpy(out.bridge_port,endpoint.bridge_port,sizeof(out.bridge_port));
    if(active_ && now<deadline_) {
        out.prompt_generation=prompt_;
        out.guarded_generation=guarded_;
        out.deadline=monotonicDeadline_;
    }
    return true;
}

bool RtxPairingWorkerIpc::Report(const Process* task,const RtxPairingStartupProof& proof,
                                const BrookPairingWorkerStatus& report,uint64_t now,uint64_t monotonicNow)
{
    using debug_pairing::LocalState;
    if(!Owner(task,proof) || uncertain_ || report.version!=BROOK_PAIRING_WORKER_VERSION ||
       !report.generation || report.generation<status_.stateGeneration || report.reserved ||
       Nonzero(report.padding,sizeof(report.padding)) || report.state>uint8_t(LocalState::Paired) ||
       report.error>BROOK_PAIR_BRIDGE_ERROR || report.operator_count>debug_pairing::LocalOperatorLimit)
        return false;

    const auto state=static_cast<LocalState>(report.state);
    if(monotonicNow==~uint64_t{0})monotonicNow=now;
    uint64_t codeDeadline=0;
    if(state==LocalState::CodeVisible) {
        if(!active_ || report.error || !report.code_generation ||
           report.expires<=monotonicNow || report.expires>monotonicDeadline_ || now>=deadline_ ||
           !PrivateField(report.device_fingerprint) || !PrivateField(report.address) ||
           !PrivateField(report.words) || !PrivateField(report.qr))return false;
        if(code_ && (now<lastTick_ || now>=codeDeadline_)) {
            Fence();
            return false;
        }
        if(code_ && (code_!=report.code_generation || report.expires!=view_.expiryMs))return false;
        const auto remaining=report.expires-monotonicNow;
        codeDeadline=code_?codeDeadline_:remaining<deadline_-now?now+remaining:deadline_;
    } else if(report.expires || report.code_generation ||
              Nonzero(report.device_fingerprint,sizeof(report.device_fingerprint)) ||
              Nonzero(report.address,sizeof(report.address)) || Nonzero(report.words,sizeof(report.words)) ||
              Nonzero(report.qr,sizeof(report.qr)))return false;

    for(unsigned i=0;i<debug_pairing::LocalOperatorLimit;++i)
        if(Nonzero(report.operator_fingerprints[i],32)!=(i<report.operator_count))return false;
    if(state!=LocalState::CodeVisible && code_) {
        listenerClosed_=true;
        Fence();
    } else WipeView();
    status_.state=state;
    status_.operatorCount=report.operator_count;
    status_.stateGeneration=report.generation;
    status_.expiryMs=report.expires;
    status_.error=report.error;
    for(unsigned i=0;i<debug_pairing::LocalOperatorLimit;++i) {
        status_.operators[i]={};
        if(i<report.operator_count)Fingerprint(status_.operators[i].fingerprint,report.operator_fingerprints[i]);
    }
    if(state==LocalState::CodeVisible) {
        view_.stateGeneration=report.generation;
        view_.codeGeneration=code_=report.code_generation;
        view_.expiryMs=report.expires;
        codeDeadline_=codeDeadline;
        lastTick_=now;
        __builtin_memcpy(view_.fingerprint,report.device_fingerprint,sizeof(view_.fingerprint));
        __builtin_memcpy(view_.address,report.address,sizeof(view_.address));
        __builtin_memcpy(view_.words,report.words,sizeof(view_.words));
        __builtin_memcpy(view_.qr,report.qr,sizeof(view_.qr));
    }
    return true;
}

bool RtxPairingWorkerIpc::CodeActive(const Process* task,const RtxPairingStartupProof& proof,
                                    const BrookPairingWorkerGrant& grant,uint64_t now)
{
    if(!active_ || pending_ || uncertain_ ||
       !RtxPairingProcessMatches(attachment_.identity,task) ||
       !SameGrant(grant,{prompt_,guarded_,view_.codeGeneration}))return false;
    if(!Owner(task,proof) || now<lastTick_ || now>=deadline_ || now>=codeDeadline_) {
        Fence();
        return false;
    }
    lastTick_=now;
    return true;
}

bool RtxPairingWorkerIpc::Begin(const Process* task,const RtxPairingStartupProof& proof,
                               const BrookPairingWorkerGrant& grant,uint64_t now,Approve approve,void* context)
{
    if(!approve || !CodeActive(task,proof,grant,now) ||
       !ParseFingerprint(enrolledDevice_,view_.fingerprint))return false;
    admitted_=grant;
    pending_=true;
    Fence();
    // The local controller consumes the exact guarded candidate. It may call
    // Fence reentrantly; that never releases the admitted transaction.
    if(approve(context,grant.prompt_generation,grant.guarded_generation,now))return true;
    admitted_={};
    pending_=false;
    return false;
}

bool RtxPairingWorkerIpc::Finish(const Process* task,const RtxPairingStartupProof& proof,
                                const BrookPairingWorkerEnrollment& report)
{
    if(!pending_ || !SameGrant(report.grant,admitted_) || report.persisted>1 ||
       Nonzero(report.reserved,sizeof(report.reserved)) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !RtxPairingProcessMatches(attachment_.identity,task))return false;
    const bool durable=report.persisted && Owner(task,proof);
    uncertain_=!durable;
    pending_=false;
    draining_=durable;
    // Capture the boot-scoped owner now: a revoke from here on voids it.
    enrolledEligible_=durable && DebugBridgeV3ReadPairedOwner(enrolledOwner_) &&
        Equal(enrolledOwner_.boot,attachment_.boot,sizeof(attachment_.boot));
    if(!draining_)admitted_={};
    return durable;
}

bool RtxPairingWorkerIpc::Policy(const Process* task,const RtxPairingStartupProof& proof,
                                 const BrookPairingWorkerPolicy& policy)
{
    if(!Owner(task,proof) || Nonzero(policy.reserved,sizeof(policy.reserved)) ||
       !Equal(policy.boot,attachment_.boot,sizeof(policy.boot)))return false;
    DecodedState record;
    __builtin_memcpy(record.bytes,policy.state,sizeof(record.bytes));
    if(!debug_pairing::DecodeStoreState(record.bytes,record.state) ||
       !record.state.enabled || !record.state.count)return false;
    uint8_t device[32],operators[debug_pairing::StoreOperators][32];
    RecordIdentity(record.state,device,operators);

    if(policy.kind==BROOK_PAIR_POLICY_ENROLLED) {
        if(proof.purpose!=BROOK_PAIR_PURPOSE_ENROLL ||
           !enrolledEligible_ || !draining_ || uncertain_ || policy.recovery_generation ||
           (attachment_.persistent && record.state.count!=1) ||
           !SameGrant(policy.grant,admitted_) || !Equal(device,enrolledDevice_,sizeof(device)))
            return false;
        // One publication per durable enrollment, successful or not.
        enrolledEligible_=false;
        return DebugBridgeV3PublishPairedPolicy(record.state,enrolledOwner_,attachment_.persistent);
    }
    if(policy.kind!=BROOK_PAIR_POLICY_RESTORED || !restoreAuthorized_ || !recovered_ ||
       Nonzero(&policy.grant,sizeof(policy.grant)) || policy.recovery_generation!=recovery_.generation ||
       record.state.count!=recovery_.count || !Equal(device,recovery_.device,sizeof(device)) ||
       !Equal(operators,recovery_.operators,sizeof(operators)))return false;
    restoreAuthorized_=false;
    return DebugBridgeV3PublishPairedPolicy(record.state,restoreOwner_,proof.purpose==BROOK_PAIR_PURPOSE_BOOT);
}

bool RtxPairingWorkerIpc::Recovery(const Process* task,const RtxPairingStartupProof& proof,
                                   const BrookPairingWorkerRecovery& identity)
{
    // The runtime may open the code channel before it knows the record is
    // dormant. That is fine while no code was ever reported on this
    // attachment: close the channel and make the attachment recovery-only.
    if(!Owner(task,proof) || uncertain_ || recovered_ || pending_ || draining_ || code_ ||
       view_.codeGeneration || !ValidRecovery(identity) || proof.purpose==BROOK_PAIR_PURPOSE_DISABLE ||
       (proof.purpose==BROOK_PAIR_PURPOSE_BOOT && identity.retention!=BROOK_PAIR_RETENTION_PERSISTENT))
        return false;
    // Boot can publish only the exact persistent identity reported from the
    // checked store by the boot worker. A later revoke invalidates this owner.
    if(proof.purpose==BROOK_PAIR_PURPOSE_BOOT)restoreAuthorized_=true;
    if(active_)Fence();
    recovery_=identity;
    recovered_=true;
    return true;
}

bool RtxPairingWorkerIpc::RecoveryIdentity(BrookPairingWorkerRecovery& out) const
{
    out={};
    if(!recovered_ || !attachment_.actions ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation))return false;
    out=recovery_;
    return true;
}

bool RtxPairingWorkerIpc::AuthorizeRestore(const BrookPairingWorkerRecovery& shown)
{
    if(attachment_.proof.purpose!=BROOK_PAIR_PURPOSE_ENROLL || !recovered_ || restoreAuthorized_ ||
       !ValidRecovery(shown) || !SameRecovery(shown,recovery_) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !DebugBridgeV3ReadPairedOwner(restoreOwner_) ||
       !Equal(restoreOwner_.boot,attachment_.boot,sizeof(attachment_.boot)))return false;
    restoreAuthorized_=true;
    return true;
}

bool RtxPairingWorkerIpc::Release(const Process* task,const BrookPairingWorkerGrant& grant)
{
    if(!draining_ || !SameGrant(grant,admitted_) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !RtxPairingProcessMatches(attachment_.identity,task))return false;
    draining_=false;
    admitted_={};
    enrolledEligible_=false;
    return true;
}

void RtxPairingWorkerIpc::WorkerEnded(uint64_t incarnation)
{
    if(!incarnation || incarnation!=attachment_.identity.incarnation)return;
    uncertain_|=pending_;
    pending_=draining_=false;
    (void)Clear();
}

bool RtxPairingWorkerIpc::CodeGenerations(const RtxPairingStartupProof& proof,uint64_t guarded,uint64_t now,
                                          uint64_t& state,uint64_t& code) const
{
    state=code=0;
    if(!active_ || !guarded || guarded!=guarded_ || !view_.codeGeneration ||
       now<lastTick_ || now>=deadline_ || now>=codeDeadline_ || !(attachment_.proof==proof) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !UsbSystemPairingBackingAvailable())return false;
    uint8_t boot[16]{};
    if(!DebugBridgeV3ReadPairingBootId(boot) || !SameBootId(boot,attachment_.boot))return false;
    state=view_.stateGeneration;
    code=view_.codeGeneration;
    return true;
}

bool RtxPairingWorkerIpc::PrivateView(const RtxPairingStartupProof& proof,uint64_t guarded,uint64_t now,
                                     debug_pairing::LocalView& out) const
{
    crypto_wipe(&out,sizeof(out));
    if(!active_ || !guarded || guarded!=guarded_ || !view_.codeGeneration ||
       now<lastTick_ || now>=deadline_ || now>=codeDeadline_ || !(attachment_.proof==proof) ||
       !g_rtxPairingWorkerLease.Current(attachment_.identity.incarnation) ||
       !UsbSystemPairingBackingAvailable())return false;
    uint8_t boot[16]{};
    if(!DebugBridgeV3ReadPairingBootId(boot) || !SameBootId(boot,attachment_.boot))
        return false;
    out=view_;
    return true;
}

} // namespace brook
