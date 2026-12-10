#include "rtx_pairing_recovery.h"

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <sys/stat.h>
#include <unistd.h>

using namespace brook::debug_pairing;

namespace {
enum class Cut { None, BeforeWrite, InodeSync, Rename, DirSync, Readback, AuthorityLost };

struct Fixture {
    RtxRecoveryImage final{}, durable{};
    RtxRecoveryScope scope{{17},12,21};
    uint64_t now=101;
    Cut cut=Cut::None;
    bool syncOnInterruptedRename=false, lateRead=false;
    unsigned writes=0;
    int fd=-1;

    explicit Fixture(const RtxRecoveryImage& image,int directory=-1):fd(directory) {
        std::memcpy(final,image,sizeof(final));
        std::memcpy(durable,image,sizeof(durable));
    }

    RtxRecoveryBacking Ops()
    {
        return {this,
            [](void* self,RtxRecoveryImage& bytes) {
                auto& f=*static_cast<Fixture*>(self);
                if(f.lateRead)f.now=10100;
                if(f.fd>=0)return ReadRtxRecoveryImage(f.fd,bytes,getuid(),getgid());
                std::memcpy(bytes,f.final,sizeof(bytes));
                return PolicyRead::Valid;
            },
            [](void* self,const RtxRecoveryImage& bytes) -> int {
                auto& f=*static_cast<Fixture*>(self);
                ++f.writes;
                if(f.fd>=0)return WriteRtxRecoveryImage(f.fd,bytes,getuid(),getgid());
                if(f.cut==Cut::BeforeWrite || f.cut==Cut::InodeSync || f.cut==Cut::Rename)
                    return -EIO;
                std::memcpy(f.final,bytes,sizeof(bytes));
                if(f.cut!=Cut::DirSync || f.syncOnInterruptedRename)
                    std::memcpy(f.durable,bytes,sizeof(bytes));
                if(f.cut==Cut::AuthorityLost)++f.scope.checkedVolume;
                return f.cut==Cut::DirSync || f.cut==Cut::Readback?-EIO:0;
            },
            [](void* self) { return static_cast<Fixture*>(self)->scope; },
            [](void* self) { return static_cast<Fixture*>(self)->now; }};
    }
};

StoreState InertState()
{
    StoreState state{};
    state.enabled=true;
    state.count=1;
    state.deviceSeed[0]=13;
    state.operatorKey[0][0]=15;
    return state;
}

void FaultStages(const RtxRecoveryImage& image,const RtxPendingIdentity& pending)
{
    for(auto cut:{Cut::BeforeWrite,Cut::InodeSync,Cut::Rename,Cut::DirSync,Cut::Readback,Cut::AuthorityLost}) {
        for(bool survives:{false,true}) {
            if(survives && cut!=Cut::DirSync)continue;
            Fixture f(image);
            f.cut=cut;
            f.syncOnInterruptedRename=survives;
            RtxRecoveryConsent consent;
            const auto prompt=consent.Shown(RtxRecoveryAction::Confirm,f.scope,pending,7,100);
            assert(prompt);
            const RtxRecoveryReceipt exact{prompt,8,RtxRecoveryAction::Confirm,true,true};
            assert(consent.Apply(exact,pending,f.Ops())==RtxRecoveryResult::Uncertain);
            assert(f.writes==1 && !consent.Shown(exact.action,f.scope,pending,8,101));
            assert(consent.Apply(exact,pending,f.Ops())==RtxRecoveryResult::Refused && f.writes==1);
            RtxPendingIdentity next{};
            assert(InspectRtxRecovery(PolicyRead::Valid,f.durable,next)==RtxRecoveryState::Dormant);
            const bool durable=cut==Cut::Readback || cut==Cut::AuthorityLost || survives;
            assert(next.generation==pending.generation+(durable?1:0));
            assert(std::memcmp(next.device,pending.device,sizeof(next.device))==0);
            assert(std::memcmp(next.operators,pending.operators,sizeof(next.operators))==0);
        }
    }
}

void LocalContract(const RtxRecoveryImage& image,const RtxPendingIdentity& pending)
{
    Fixture f(image);
    RtxRecoveryConsent consent;
    const auto prompt=consent.Shown(RtxRecoveryAction::Confirm,f.scope,pending,7,100);
    assert(prompt && !consent.Shown(RtxRecoveryAction::Revoke,f.scope,pending,7,100));
    const RtxRecoveryReceipt good{prompt,8,RtxRecoveryAction::Confirm,true,true};
    auto bad=good;
    bad.prompt++;
    assert(consent.Apply(bad,pending,f.Ops())==RtxRecoveryResult::Refused);
    bad=good;
    bad.action=RtxRecoveryAction::Revoke;
    assert(consent.Apply(bad,pending,f.Ops())==RtxRecoveryResult::Refused);
    bad=good;
    bad.localDevice=false;
    assert(consent.Apply(bad,pending,f.Ops())==RtxRecoveryResult::Refused);
    bad=good;
    bad.localSeat=false;
    assert(consent.Apply(bad,pending,f.Ops())==RtxRecoveryResult::Refused);
    bad=good;
    bad.sequence--;
    assert(consent.Apply(bad,pending,f.Ops())==RtxRecoveryResult::Refused);
    auto changed=pending;
    changed.operators[0][31]^=1;
    assert(consent.Apply(good,changed,f.Ops())==RtxRecoveryResult::Refused);
    changed=pending;
    changed.device[31]^=1;
    assert(consent.Apply(good,changed,f.Ops())==RtxRecoveryResult::Refused);
    assert(!f.writes);

    for(unsigned stale=0;stale<5;++stale) {
        Fixture other(image);
        RtxRecoveryConsent native;
        const auto ticket=native.Shown(RtxRecoveryAction::Confirm,other.scope,pending,7,100);
        if(stale==0)++other.scope.boot[0];
        if(stale==1)++other.scope.checkedVolume;
        if(stale==2)++other.scope.service;
        if(stale==3)other.lateRead=true;
        if(stale==4)other.final[28]^=1;
        const RtxRecoveryReceipt event{ticket,8,RtxRecoveryAction::Confirm,true,true};
        assert(native.Apply(event,pending,other.Ops())==RtxRecoveryResult::Refused && !other.writes);
        assert(native.Apply(event,pending,other.Ops())==RtxRecoveryResult::Refused);
    }

    assert(consent.Apply(good,pending,f.Ops())==RtxRecoveryResult::ConfirmedDormant && f.writes==1);
    assert(consent.Apply(good,pending,f.Ops())==RtxRecoveryResult::Refused);
    RtxPendingIdentity confirmed{};
    assert(InspectRtxRecovery(PolicyRead::Valid,f.durable,confirmed)==RtxRecoveryState::Dormant);
    assert(confirmed.generation==pending.generation+1 && !(confirmed==pending));
    // A prior prompt cannot apply to the newly confirmed record.
    const auto revoke=consent.Shown(RtxRecoveryAction::Revoke,f.scope,confirmed,8,101);
    assert(revoke>prompt);
    assert(consent.Apply(good,confirmed,f.Ops())==RtxRecoveryResult::Refused);
    const RtxRecoveryReceipt discard{revoke,9,RtxRecoveryAction::Revoke,true,true};
    assert(consent.Apply(discard,confirmed,f.Ops())==RtxRecoveryResult::Revoked && f.writes==2);
    RtxPendingIdentity blank{};
    assert(InspectRtxRecovery(PolicyRead::Valid,f.durable,blank)==RtxRecoveryState::Revoked && !blank.Valid());
}

} // namespace

int main()
{
    char path[]="/tmp/brook-rtx-pending-XXXXXX";
    assert(mkdtemp(path));
    const int fd=open(path,O_DIRECTORY|O_RDONLY|O_CLOEXEC);
    assert(fd>=0);
    const uid_t owner=getuid();
    const gid_t group=getgid();
    const auto state=InertState();
    RtxPendingIdentity pending{};
    assert(ReadRtxRecovery(fd,pending,owner,group)==RtxRecoveryState::Missing);
    assert(WritePairingStore(fd,state,owner,group)==0);
    assert(ReadRtxRecovery(fd,pending,owner,group)==RtxRecoveryState::Missing);
    assert(WriteRtxPending(fd,state,owner,group)==-EEXIST); // no unmarked promotion or replacement
    assert(unlinkat(fd,"state",0)==0);
    assert(symlinkat("missing",fd,"rtx-state")==0);
    assert(ReadRtxRecovery(fd,pending,owner,group)==RtxRecoveryState::Invalid);
    assert(unlinkat(fd,"rtx-state",0)==0);
    assert(WriteRtxPending(fd,state,owner,group)==0);
    assert(WriteRtxPending(fd,state,owner,group)==-EEXIST);
    assert(ReadRtxRecovery(fd,pending,owner,group)==RtxRecoveryState::Dormant && pending.Valid());
    RtxRecoveryImage image{};
    assert(ReadRtxRecoveryImage(fd,image,owner,group)==PolicyRead::Valid);
    FaultStages(image,pending);
    LocalContract(image,pending);

    Fixture f(image,fd);
    RtxRecoveryConsent native;
    const auto confirm=native.Shown(RtxRecoveryAction::Confirm,f.scope,pending,8,100);
    assert(native.Apply({confirm,9,RtxRecoveryAction::Confirm,true,true},pending,f.Ops())==
           RtxRecoveryResult::ConfirmedDormant);
    RtxPendingIdentity recovered{};
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Dormant &&
           recovered.generation==pending.generation+1);
    const auto ticket=native.Shown(RtxRecoveryAction::Revoke,f.scope,recovered,9,101);
    assert(native.Apply({ticket,10,RtxRecoveryAction::Revoke,true,true},recovered,f.Ops())==
           RtxRecoveryResult::Revoked);
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Revoked);
    assert(WriteRtxPending(fd,state,owner,group)==0); // new explicitly admitted enrollment
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Dormant);
    assert(recovered.generation==pending.generation+3);

    // Worker-side resolution of kernel-delivered local decisions.
    StoreState restored{};
    auto wrong=recovered;
    wrong.device[0]^=1;
    assert(ConfirmRtxRecovery(fd,wrong,restored,owner,group)==RtxRecoveryResult::Refused && !restored.enabled);
    wrong=recovered;
    wrong.digest[0]^=1;
    assert(ConfirmRtxRecovery(fd,wrong,restored,owner,group)==RtxRecoveryResult::Refused);
    assert(ConfirmRtxRecovery(fd,recovered,restored,owner,group)==RtxRecoveryResult::ConfirmedDormant);
    assert(restored.enabled && restored.count==1 &&
           !std::memcmp(restored.deviceSeed,state.deviceSeed,sizeof(state.deviceSeed)) &&
           !std::memcmp(restored.operatorKey[0],state.operatorKey[0],32));
    RtxPendingIdentity after{};
    assert(ReadRtxRecovery(fd,after,owner,group)==RtxRecoveryState::Dormant &&
           after.generation==recovered.generation+1);
    assert(ConfirmRtxRecovery(fd,recovered,restored,owner,group)==RtxRecoveryResult::Refused); // stale
    assert(RevokeRtxRecovery(fd,owner,group)==0);
    assert(ReadRtxRecovery(fd,after,owner,group)==RtxRecoveryState::Revoked);
    assert(RevokeRtxRecovery(fd,owner,group)==0); // idempotent
    assert(ConfirmRtxRecovery(fd,recovered,restored,owner,group)==RtxRecoveryResult::Refused);
    assert(!fchmodat(fd,"rtx-state",0644,0));
    assert(ReadRtxRecovery(fd,after,owner,group)==RtxRecoveryState::Invalid);
    assert(RevokeRtxRecovery(fd,owner,group)==0); // an invalid record is tombstoned too
    assert(ReadRtxRecovery(fd,after,owner,group)==RtxRecoveryState::Revoked);
    assert(WriteRtxPending(fd,state,owner,group)==0);
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Dormant);
    assert(!linkat(fd,"rtx-state",fd,"copy",0));
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Invalid);
    assert(!unlinkat(fd,"copy",0) && !fchmodat(fd,"rtx-state",0644,0));
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Invalid);
    assert(RevokeRtxRecovery(fd,owner,group)==0);
    assert(WriteRtxPending(fd,state,owner,group,RtxPairingRetention::Session)==0);
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Dormant &&
           recovered.retention==RtxPairingRetention::Session);
    assert(!ReadRtxPersistent(fd,recovered,restored,owner,group));
    assert(ReadRtxRecoveryImage(fd,image,owner,group)==PolicyRead::Valid);
    image[17]=uint8_t(RtxPairingRetention::Persistent);
    assert(InspectRtxRecovery(PolicyRead::Valid,image,after)==RtxRecoveryState::Invalid);

    assert(RevokeRtxRecovery(fd,owner,group)==0);
    assert(WriteRtxPending(fd,state,owner,group,RtxPairingRetention::Persistent)==0);
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Dormant);
    assert(!ReadRtxPersistent(fd,recovered,restored,owner,group));
    assert(ConfirmRtxRecovery(fd,recovered,restored,owner,group)==RtxRecoveryResult::Committed);
    assert(ReadRtxRecovery(fd,recovered,owner,group)==RtxRecoveryState::Persistent);
    wrong=recovered;
    wrong.operators[0][0]^=1;
    assert(!ReadRtxPersistent(fd,wrong,restored,owner,group));
    wrong=recovered;
    wrong.device[0]^=1;
    assert(!ReadRtxPersistent(fd,wrong,restored,owner,group));
    assert(ReadRtxPersistent(fd,recovered,restored,owner,group));
    assert(std::memcmp(restored.deviceSeed,state.deviceSeed,sizeof(state.deviceSeed))==0 &&
           std::memcmp(restored.operatorKey,state.operatorKey,sizeof(state.operatorKey))==0);
    assert(RevokeRtxRecovery(fd,owner,group)==0);
    assert(ReadRtxRecovery(fd,after,owner,group)==RtxRecoveryState::Revoked);
    assert(!ReadRtxPersistent(fd,recovered,restored,owner,group));
    assert(!unlinkat(fd,"rtx-state",0) && !close(fd) && !rmdir(path));
}
