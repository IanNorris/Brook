#include "rtx_pairing_controller.h"
#include "update/debug_pairing_lifecycle.h"

#include <cassert>
#include <string>

using namespace brook;
using Phase=RtxPairingController::Phase;

struct Fixture {
    static constexpr uint64_t Guard=41, Begin=10000;
    RtxPairingStartupProof proof{11,21,31,3};
    bool ready=true, storage=true, service=true, guardOkay=true, openOkay=true;
    bool hideReady=true, withdrawReady=true, retireReady=true, stopReady=true;
    bool guarded=false, worker=false, candidate=false, fenced=false;
    uint64_t deadline=0;
    std::string trace;

    static Fixture& Get(void* ptr) { return *static_cast<Fixture*>(ptr); }
    RtxPairingControllerOps Ops() {
        return {this,
            [](void* p) { auto& f=Get(p); return f.ready?f.proof:RtxPairingStartupProof{}; },
            [](void* p,const RtxPairingStartupProof& proof) -> uint64_t {
                auto& f=Get(p);
                assert(!f.guarded && proof==f.proof);
                f.trace+='G';
                if(!f.guardOkay)return 0;
                f.guarded=true;
                return Guard;
            },
            [](void* p,const RtxPairingStartupProof& proof,uint64_t guard) {
                auto& f=Get(p);
                assert(f.guarded && !f.worker && guard==Guard && proof==f.proof);
                f.trace+='S';
                f.worker=f.service && f.storage;
                return f.worker;
            },
            [](void* p,uint64_t guard,uint64_t deadline) {
                auto& f=Get(p);
                assert(f.guarded && f.worker && !f.candidate && guard==Guard);
                f.trace+='O';
                f.deadline=deadline;
                f.candidate=f.openOkay;
                return f.candidate;
            },
            [](void* p,uint64_t guard) {
                auto& f=Get(p);
                assert(f.guarded && guard==Guard && !f.fenced);
                f.fenced=true;
                f.trace+='F';
            },
            [](void* p,uint64_t guard) {
                auto& f=Get(p);
                assert(f.guarded && f.fenced && guard==Guard);
                f.trace+='H';
                return f.hideReady;
            },
            [](void* p,uint64_t guard) {
                auto& f=Get(p);
                assert(f.guarded && f.fenced && guard==Guard && f.worker);
                f.trace+='W';
                if(!f.withdrawReady)return false;
                f.candidate=false;
                return true;
            },
            [](void* p,uint64_t guard) {
                auto& f=Get(p);
                assert(f.guarded && !f.candidate && guard==Guard);
                f.trace+='R';
                if(!f.retireReady)return false;
                f.guarded=false;
                return true;
            },
            [](void* p,uint64_t guard) {
                auto& f=Get(p);
                assert(!f.guarded && !f.candidate && f.worker && guard==Guard);
                f.trace+='T';
                if(!f.stopReady)return false;
                f.worker=false;
                f.fenced=false;
                return true;
            },
        };
    }
};

static InputEvent Press(uint64_t sequence,InputOrigin origin=InputOrigin::LocalDevice)
{
    InputEvent event{};
    event.type=InputEventType::KeyPress;
    event.origin=origin;
    event.sequence=sequence;
    return event;
}

int main()
{
    Fixture f;
    RtxPairingController defaultOff(f.Ops());
    assert(!defaultOff.PromptShown(4,Fixture::Begin) && f.trace.empty());
    RtxPairingController controller(f.Ops(),true);
    f.ready=false;
    assert(!controller.PromptShown(4,Fixture::Begin));
    f.ready=true;
    assert(controller.PromptShown(4,Fixture::Begin) && controller.State()==Phase::Prompt);
    assert(!controller.Confirm(Press(4),true,Fixture::Begin));
    assert(!controller.Confirm(Press(7,InputOrigin::Synthetic),true,Fixture::Begin));
    assert(!controller.Confirm(Press(7),false,Fixture::Begin));
    auto release=Press(7);
    release.type=InputEventType::KeyRelease;
    assert(!controller.Confirm(release,true,Fixture::Begin));
    assert(f.trace.empty() && controller.Decline(Press(8),true,Fixture::Begin));
    assert(controller.State()==Phase::Idle && f.trace.empty());
    assert(controller.PromptShown(8,Fixture::Begin));
    ++f.proof.privacyGeneration;
    assert(!controller.Confirm(Press(9),true,Fixture::Begin) && f.trace.empty());
    assert(controller.State()==Phase::Idle);

    assert(controller.PromptShown(20,Fixture::Begin));
    const auto confirmed=Fixture::Begin+1;
    assert(controller.Confirm(Press(21),true,confirmed) && controller.State()==Phase::Active);
    assert(f.trace=="GSO" && f.deadline==confirmed+debug_pairing::CodeLifetimeMs);
    assert(!controller.VerifiedCandidate(Fixture::Guard+1,confirmed));
    assert(!controller.Decline(Press(23,InputOrigin::Synthetic),true,confirmed));
    assert(controller.VerifiedCandidate(Fixture::Guard,confirmed));
    assert(!controller.VerifiedCandidate(Fixture::Guard,confirmed) && f.trace=="GSOF");
    f.hideReady=false;
    controller.Service(confirmed);
    assert(f.trace=="GSOFH" && controller.State()==Phase::Hiding && f.worker);
    f.hideReady=true;
    f.withdrawReady=false;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHW" && controller.State()==Phase::Withdrawing && f.worker);
    f.withdrawReady=true;
    f.retireReady=false;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHWWR" && controller.State()==Phase::Retiring && f.worker);
    assert(!controller.PromptShown(25,confirmed));
    f.retireReady=true;
    f.stopReady=false;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHWWRRT" && controller.State()==Phase::Stopping && f.worker);
    f.stopReady=true;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHWWRRTT" && controller.State()==Phase::Idle && !f.worker);

    Fixture fail;
    RtxPairingController denied(fail.Ops(),true);
    assert(denied.PromptShown(1,200));
    fail.storage=false;
    assert(!denied.Confirm(Press(2),true,201));
    denied.Service(201);
    assert(fail.trace=="GSFHR" && denied.State()==Phase::Idle && !fail.worker);
    Fixture failedOpen;
    failedOpen.openOkay=false;
    RtxPairingController incomplete(failedOpen.Ops(),true);
    assert(incomplete.PromptShown(1,200));
    assert(!incomplete.Confirm(Press(2),true,201));
    incomplete.Service(201);
    assert(failedOpen.trace=="GSOFHWRT" && incomplete.State()==Phase::Idle);

    Fixture deniedGuard;
    deniedGuard.guardOkay=false;
    RtxPairingController noGuard(deniedGuard.Ops(),true);
    assert(noGuard.PromptShown(1,200) && !noGuard.Confirm(Press(2),true,201));
    assert(deniedGuard.trace=="G" && noGuard.State()==Phase::Idle && !deniedGuard.worker);

    Fixture localCancel;
    RtxPairingController declining(localCancel.Ops(),true);
    assert(declining.PromptShown(1,200) && declining.Confirm(Press(2),true,201));
    assert(!declining.Decline(Press(2),true,201));
    assert(declining.Decline(Press(3),true,201));
    assert(!declining.VerifiedCandidate(Fixture::Guard,201) && localCancel.trace=="GSOF");
    declining.Service(201);
    assert(localCancel.trace=="GSOFHWRT" && declining.State()==Phase::Idle);

    Fixture revokedService;
    RtxPairingController revoked(revokedService.Ops(),true);
    assert(revoked.PromptShown(1,200) && revoked.Confirm(Press(2),true,201));
    ++revokedService.proof.serviceGeneration;
    assert(!revoked.VerifiedCandidate(Fixture::Guard,202) && revokedService.trace=="GSOF");
    revoked.Service(202);
    assert(revokedService.trace=="GSOFHWRT" && revoked.State()==Phase::Idle);

    Fixture expiry;
    RtxPairingController expiring(expiry.Ops(),true);
    assert(expiring.PromptShown(12,100) && expiring.Confirm(Press(13),true,101));
    expiring.Service(expiry.deadline-1);
    assert(expiring.State()==Phase::Active);
    assert(!expiring.VerifiedCandidate(Fixture::Guard,expiry.deadline));
    expiring.Service(expiry.deadline);
    assert(expiry.trace=="GSOFHWRT" && expiring.State()==Phase::Idle);

    Fixture reversed;
    RtxPairingController rollback(reversed.Ops(),true);
    assert(rollback.PromptShown(12,200) && rollback.Confirm(Press(13),true,201));
    rollback.Service(200);
    assert(reversed.trace=="GSOFHWRT" && rollback.State()==Phase::Idle);
}
