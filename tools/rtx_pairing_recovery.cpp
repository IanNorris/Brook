#include "rtx_pairing_recovery.h"

#include <cerrno>
#include <openssl/crypto.h>
#include <openssl/curve25519.h>
#include <openssl/sha.h>

namespace brook::debug_pairing {
namespace {
constexpr char Magic[]="BRKRTPN1";
constexpr size_t Generation=8, Phase=16, Retention=17, Payload=24, Checksum=232;
constexpr uint64_t ConsentMs=10000;
static_assert(Payload+StoreStateBytes==Checksum && Checksum+4==RtxRecoveryBytes);

struct Image {
    RtxRecoveryImage bytes{};
    ~Image() { OPENSSL_cleanse(bytes,sizeof(bytes)); }
};
struct State {
    uint8_t bytes[StoreStateBytes]{};
    StoreState record{};
    ~State() { OPENSSL_cleanse(this,sizeof(*this)); }
};

bool ValidImage(const RtxRecoveryImage& bytes)
{
    if(!wire::EqualAscii(bytes,Magic,8) || !BrookUpdateGet64(bytes+Generation) ||
       bytes[Retention]>uint8_t(RtxPairingRetention::Persistent) ||
       wire::Nonzero(bytes+Retention+1,Payload-Retention-1) ||
       BrookUpdateGet32(bytes+Checksum)!=BrookUpdateCrc(bytes,Checksum))return false;
    const auto phase=static_cast<RtxRecoveryPhase>(bytes[Phase]);
    return phase==RtxRecoveryPhase::Pending || phase==RtxRecoveryPhase::Confirmed ||
           (phase==RtxRecoveryPhase::Revoked && !bytes[Retention]);
}

void SealImage(RtxRecoveryImage& bytes,RtxRecoveryPhase phase,uint64_t generation)
{
    __builtin_memcpy(bytes,Magic,8);
    BrookUpdatePut64(bytes+Generation,generation);
    bytes[Phase]=uint8_t(phase);
    BrookUpdatePut32(bytes+Checksum,BrookUpdateCrc(bytes,Checksum));
}

bool ValidAction(RtxRecoveryAction action)
{
    return action==RtxRecoveryAction::Confirm || action==RtxRecoveryAction::Revoke;
}

} // namespace

bool RtxPendingIdentity::Valid() const
{
    if(!generation || !count || count>StoreOperators || !wire::Nonzero(device,sizeof(device)) ||
       !wire::Nonzero(digest,sizeof(digest)))return false;
    for(unsigned i=0;i<StoreOperators;++i)
        if(wire::Nonzero(operators[i],32)!=(i<count))return false;
    return true;
}

bool RtxPendingIdentity::operator==(const RtxPendingIdentity& other) const
{
    if(generation!=other.generation || count!=other.count || retention!=other.retention ||
       !BrookUpdateEqual(device,other.device,sizeof(device)) ||
       !BrookUpdateEqual(digest,other.digest,sizeof(digest)))return false;
    for(unsigned i=0;i<StoreOperators;++i)
        if(!BrookUpdateEqual(operators[i],other.operators[i],sizeof(operators[i])))return false;
    return true;
}

bool RtxRecoveryScope::Valid() const
{
    return checkedVolume && service && wire::Nonzero(boot,sizeof(boot));
}

bool RtxRecoveryScope::operator==(const RtxRecoveryScope& other) const
{
    return checkedVolume==other.checkedVolume && service==other.service &&
           BrookUpdateEqual(boot,other.boot,sizeof(boot));
}

RtxRecoveryState InspectRtxRecovery(PolicyRead read,const RtxRecoveryImage& image,RtxPendingIdentity& identity)
{
    identity={};
    if(read==PolicyRead::Missing)return RtxRecoveryState::Missing;
    if(read!=PolicyRead::Valid || !ValidImage(image))return RtxRecoveryState::Invalid;
    if(image[Phase]==uint8_t(RtxRecoveryPhase::Revoked))
        return wire::Nonzero(image+Payload,StoreStateBytes)?RtxRecoveryState::Invalid:RtxRecoveryState::Revoked;

    State state;
    __builtin_memcpy(state.bytes,image+Payload,sizeof(state.bytes));
    if(!DecodeStoreState(state.bytes,state.record) || !state.record.enabled || !state.record.count)
        return RtxRecoveryState::Invalid;
    identity.generation=BrookUpdateGet64(image+Generation);
    identity.count=state.record.count;
    identity.retention=static_cast<RtxPairingRetention>(image[Retention]);
    if(identity.retention==RtxPairingRetention::Persistent && identity.count!=1)
        return RtxRecoveryState::Invalid;
    uint8_t secret[64]{}, publicKey[32]{};
    ED25519_keypair_from_seed(publicKey,secret,state.record.deviceSeed);
    OPENSSL_cleanse(secret,sizeof(secret));
    SHA256(publicKey,sizeof(publicKey),identity.device);
    for(unsigned i=0;i<identity.count;++i)
        SHA256(state.record.operatorKey[i],32,identity.operators[i]);
    SHA256(image,sizeof(image),identity.digest);
    return identity.retention==RtxPairingRetention::Persistent &&
        image[Phase]==uint8_t(RtxRecoveryPhase::Confirmed) ?
        RtxRecoveryState::Persistent : RtxRecoveryState::Dormant;
}

RtxRecoveryState ReadRtxRecovery(int directory,RtxPendingIdentity& identity,uid_t owner,gid_t group)
{
    Image image;
    return InspectRtxRecovery(ReadRtxRecoveryImage(directory,image.bytes,owner,group),image.bytes,identity);
}

int WriteRtxPending(int directory,const StoreState& state,uid_t owner,gid_t group,
                    RtxPairingRetention retention)
{
    if(!state.enabled || !state.count || retention>RtxPairingRetention::Persistent ||
       (retention==RtxPairingRetention::Persistent && state.count!=1))return -EINVAL;
    State pending;
    if(!EncodeStoreState(pending.bytes,state))return -EINVAL;

    Image recovery;
    const auto read=ReadRtxRecoveryImage(directory,recovery.bytes,owner,group);
    uint64_t generation=1;
    if(read!=PolicyRead::Missing) {
        RtxPendingIdentity unused{};
        // Recovery must be resolved locally before another authenticated
        // enrollment can replace it. An explicit tombstone is unpaired.
        if(InspectRtxRecovery(read,recovery.bytes,unused)!=RtxRecoveryState::Revoked)return -EEXIST;
        const uint64_t prior=BrookUpdateGet64(recovery.bytes+Generation);
        if(prior==~uint64_t{0})return -EOVERFLOW;
        generation=prior+1;
    }
    StoreState legacy{};
    const auto legacyRead=ReadPairingStore(directory,legacy,owner,group);
    OPENSSL_cleanse(&legacy,sizeof(legacy));
    if(legacyRead!=PolicyRead::Missing)return -EEXIST;
    __builtin_memcpy(recovery.bytes+Payload,pending.bytes,sizeof(pending.bytes));
    recovery.bytes[Retention]=uint8_t(retention);
    SealImage(recovery.bytes,RtxRecoveryPhase::Pending,generation);
    return WriteRtxRecoveryImage(directory,recovery.bytes,owner,group);
}

RtxRecoveryResult ConfirmRtxRecovery(int directory,const RtxPendingIdentity& expected,StoreState& record,
                                     uid_t owner,gid_t group)
{
    record={};
    Image image;
    RtxPendingIdentity current;
    if(!expected.Valid() || expected.generation==~uint64_t{0} ||
       InspectRtxRecovery(ReadRtxRecoveryImage(directory,image.bytes,owner,group),image.bytes,current)!=
           RtxRecoveryState::Dormant || !(current==expected))
        return RtxRecoveryResult::Refused;
    State state;
    __builtin_memcpy(state.bytes,image.bytes+Payload,sizeof(state.bytes));
    if(!DecodeStoreState(state.bytes,state.record))return RtxRecoveryResult::Refused;
    SealImage(image.bytes,RtxRecoveryPhase::Confirmed,expected.generation+1);
    if(WriteRtxRecoveryImage(directory,image.bytes,owner,group)!=0)return RtxRecoveryResult::Uncertain;
    record=state.record;
    return expected.retention==RtxPairingRetention::Persistent ? RtxRecoveryResult::Committed :
                                                                RtxRecoveryResult::ConfirmedDormant;
}

bool ReadRtxPersistent(int directory,const RtxPendingIdentity& expected,StoreState& record,
                       uid_t owner,gid_t group)
{
    record={};
    Image image;
    RtxPendingIdentity current;
    if(InspectRtxRecovery(ReadRtxRecoveryImage(directory,image.bytes,owner,group),image.bytes,current)!=
           RtxRecoveryState::Persistent || !(current==expected))return false;
    State state;
    __builtin_memcpy(state.bytes,image.bytes+Payload,sizeof(state.bytes));
    if(!DecodeStoreState(state.bytes,state.record))return false;
    record=state.record;
    return true;
}

int RevokeRtxRecovery(int directory,uid_t owner,gid_t group)
{
    Image image;
    const auto read=ReadRtxRecoveryImage(directory,image.bytes,owner,group);
    if(read==PolicyRead::Missing)return 0;
    uint64_t generation=1;
    if(read==PolicyRead::Valid && ValidImage(image.bytes)) {
        if(image.bytes[Phase]==uint8_t(RtxRecoveryPhase::Revoked) &&
           !wire::Nonzero(image.bytes+Payload,StoreStateBytes))return 0;
        const uint64_t prior=BrookUpdateGet64(image.bytes+Generation);
        generation=prior==~uint64_t{0}?prior:prior+1;
    }
    OPENSSL_cleanse(image.bytes,sizeof(image.bytes));
    SealImage(image.bytes,RtxRecoveryPhase::Revoked,generation);
    return WriteRtxRecoveryImage(directory,image.bytes,owner,group);
}

uint64_t RtxRecoveryConsent::Shown(RtxRecoveryAction action,const RtxRecoveryScope& scope,
                                   const RtxPendingIdentity& identity,uint64_t visibleSequence,uint64_t now)
{
    if(prompt_ || uncertain_ || !ValidAction(action) || !scope.Valid() || !identity.Valid() ||
       next_==~uint64_t{0} || now>~uint64_t{0}-ConsentMs)return 0;
    scope_=scope;
    identity_=identity;
    action_=action;
    cutoff_=visibleSequence;
    shown_=now;
    expires_=now+ConsentMs;
    prompt_=++next_;
    return prompt_;
}

RtxRecoveryResult RtxRecoveryConsent::Apply(const RtxRecoveryReceipt& receipt,const RtxPendingIdentity& identity,
                                           const RtxRecoveryBacking& backing)
{
    if(!prompt_ || uncertain_ || receipt.prompt!=prompt_ || receipt.action!=action_ ||
       !(identity==identity_) ||
       !IsLocalApproval(true,receipt.localDevice && receipt.localSeat,cutoff_,receipt.sequence))
        return RtxRecoveryResult::Refused;
    Cancel();
    if(!backing.read || !backing.replace || !backing.current || !backing.clock ||
       !(backing.current(backing.context)==scope_) || identity_.generation==~uint64_t{0})
        return RtxRecoveryResult::Refused;
    const uint64_t now=backing.clock(backing.context);
    if(now<shown_ || now>=expires_)return RtxRecoveryResult::Refused;

    Image image;
    RtxPendingIdentity current;
    const auto read=backing.read(backing.context,image.bytes);
    if(InspectRtxRecovery(read,image.bytes,current)!=RtxRecoveryState::Dormant ||
       !(current==identity_) || !(backing.current(backing.context)==scope_))
        return RtxRecoveryResult::Refused;
    const uint64_t ready=backing.clock(backing.context);
    if(ready<now || ready>=expires_)return RtxRecoveryResult::Refused;

    const bool revoke=action_==RtxRecoveryAction::Revoke;
    if(revoke) {
        image.bytes[Retention]=0;
        OPENSSL_cleanse(image.bytes+Payload,StoreStateBytes);
    }
    SealImage(image.bytes,revoke?RtxRecoveryPhase::Revoked:RtxRecoveryPhase::Confirmed,
              identity_.generation+1);
    if(backing.replace(backing.context,image.bytes)!=0 || !(backing.current(backing.context)==scope_)) {
        uncertain_=true;
        return RtxRecoveryResult::Uncertain;
    }
    return revoke?RtxRecoveryResult::Revoked:RtxRecoveryResult::ConfirmedDormant;
}
} // namespace brook::debug_pairing
