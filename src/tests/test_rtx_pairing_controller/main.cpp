#include "rtx_pairing_native.h"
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
    bool changeDuringGuard=false, changeDuringStart=false, changeDuringOpen=false;
    uint64_t deadline=0, prompt=0;
    RtxPairingCandidateToken candidateToken{};
    std::string trace;

    static Fixture& Get(void* ptr) { return *static_cast<Fixture*>(ptr); }
    uint64_t Show(RtxPairingController& controller,uint64_t sequence,uint64_t now) {
        const auto shown=controller.PromptShown(sequence,now);
        if(shown)prompt=shown;
        return shown;
    }
    bool Apply(RtxPairingController& controller,RtxPairingAction action,const InputEvent& input,
               bool localSeat,uint64_t now) {
        return controller.Apply({action,prompt,input,localSeat},now);
    }
    RtxPairingControllerOps Ops() {
        return {this,
            [](void* p) { auto& f=Get(p); return f.ready?f.proof:RtxPairingStartupProof{}; },
            [](void* p,const RtxPairingStartupProof& proof) -> uint64_t {
                auto& f=Get(p);
                assert(!f.guarded && proof==f.proof);
                f.trace+='G';
                if(!f.guardOkay)return 0;
                f.guarded=true;
                f.fenced=false;
                if(f.changeDuringGuard)++f.proof.privacyGeneration;
                return Guard;
            },
            [](void* p,const RtxPairingStartupProof& proof,uint64_t guard,bool) {
                auto& f=Get(p);
                assert(f.guarded && !f.worker && guard==Guard && proof==f.proof);
                f.trace+='S';
                f.worker=f.service && f.storage;
                if(f.changeDuringStart)++f.proof.serviceGeneration;
                return f.worker;
            },
            [](void* p,RtxPairingCandidateToken token,uint64_t deadline) {
                auto& f=Get(p);
                assert(f.guarded && f.worker && !f.candidate && token.prompt==(f.prompt?f.prompt:1) && token.lease==Guard);
                f.trace+='O';
                f.deadline=deadline;
                f.candidateToken=token;
                f.candidate=f.openOkay;
                if(f.changeDuringOpen)++f.proof.displayGeneration;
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

static void TestNative()
{
    Fixture f;
    RtxPairingController controller(f.Ops(),true);
    RtxPairingNativeAction modal;
    RtxPairingNvLease lease;
    const nvdisp::PairingCleanRaster expected{3,5,11,17,1};
    assert(lease.Begin(expected,0x10000,4096,64,{0,0,16,16}));
    struct Front {
        nvdisp::PairingCleanRaster exact;
        bool latched=false;
        bool PairingOnFront(const nvdisp::PairingCleanRaster& frame,uint64_t owner,
                            bool connected,bool opaque) const {
            return latched && frame==exact && owner==exact.owner && connected && opaque;
        }
    } front{expected};
    auto visible=[&](uint64_t cutoff,bool connected=true) {
        return lease.VisiblePrompt(front,3,connected,[=] { return cutoff; });
    };
    modal.Prepare(expected,{2,3,8,9},{9,3,15,9});
    const auto send=[&](InputEventType type,uint8_t scan,uint64_t sequence,
                        int32_t x=3,int32_t y=4,uint32_t head=1,
                        InputOrigin origin=InputOrigin::LocalDevice,bool connected=true) {
        InputEvent event{};
        event.type=type;
        event.scanCode=scan;
        event.origin=origin;
        event.sequence=sequence;
        auto current=visible(sequence,connected);
        return modal.Input(controller,event,true,[](void* data) {
            return *static_cast<const RtxPairingVisiblePrompt*>(data);
        },&current,head,x,y,Fixture::Begin+1);
    };
    assert(!modal.Presented(controller,visible(10),Fixture::Begin));
    assert(!send(InputEventType::MouseButtonDown,0,8) && f.trace.empty());
    front.latched=true;
    assert(!modal.Presented(controller,visible(10,false),Fixture::Begin));
    modal.Prepare(expected,{2,3,8,9},{9,3,17,9}); // overhang is outside protected geometry
    assert(!modal.Presented(controller,visible(10),Fixture::Begin));
    modal.Prepare(expected,{2,3,8,9},{9,3,15,9});
    assert(modal.Presented(controller,visible(10),Fixture::Begin));
    assert(!modal.Presented(controller,visible(11),Fixture::Begin));
    assert(!send(InputEventType::KeyPress,0x1c,10)); // Enter was in the pre-visible queue
    assert(!send(InputEventType::MouseButtonDown,0,10)); // queued at visible cutoff
    assert(!send(InputEventType::MouseButtonDown,0,11,8)); // outside controls
    assert(!send(InputEventType::MouseButtonDown,1,12)); // wrong button
    assert(!send(InputEventType::MouseButtonDown,0,13,3,4,0)); // wrong head
    assert(!send(InputEventType::MouseButtonDown,0,14,3,4,1,InputOrigin::Synthetic));
    assert(!send(InputEventType::MouseButtonDown,0,15,3,4,1,InputOrigin::LocalDevice,false));
    assert(!send(InputEventType::KeyPress,0x20,16)); // unrelated physical key
    assert(!send(InputEventType::KeyPress,0x1c,17)); // could be previsible hold/repeat
    assert(!send(InputEventType::KeyRelease,0x1c,18));
    assert(!send(InputEventType::KeyPress,0x1c,19));
    assert(!send(InputEventType::KeyPress,0x1c,20)); // held repeat
    assert(!send(InputEventType::KeyRelease,0x1c,21,3,4,1,InputOrigin::Synthetic));
    assert(f.trace.empty());
    assert(send(InputEventType::KeyRelease,0x1c,22) && f.trace=="GSO");
    controller.Abort();
    controller.Service(Fixture::Begin+2);
    assert(controller.State()==Phase::Idle);
    modal.Prepare(expected,{2,3,8,9},{9,3,15,9});
    assert(!modal.Presented(controller,visible(23),Fixture::Begin+3)); // old front after Reset
}

int main()
{
    TestNative();
    Fixture f;
    RtxPairingController defaultOff(f.Ops());
    assert(!defaultOff.PromptShown(4,Fixture::Begin) && f.trace.empty());
    RtxPairingController controller(f.Ops(),true);
    f.ready=false;
    assert(!f.Show(controller,4,Fixture::Begin));
    f.ready=true;
    assert(f.Show(controller,4,Fixture::Begin) && controller.State()==Phase::Prompt);
    assert(!f.Apply(controller,RtxPairingAction::Confirm,Press(4),true,Fixture::Begin));
    assert(!f.Apply(controller,RtxPairingAction::Confirm,Press(7,InputOrigin::Synthetic),true,Fixture::Begin));
    assert(!f.Apply(controller,RtxPairingAction::Confirm,Press(7),false,Fixture::Begin));
    auto release=Press(7);
    release.type=InputEventType::KeyRelease;
    assert(!f.Apply(controller,RtxPairingAction::Confirm,release,true,Fixture::Begin));
    assert(f.trace.empty() && f.Apply(controller,RtxPairingAction::Decline,Press(8),true,Fixture::Begin));
    assert(controller.State()==Phase::Idle && f.trace.empty());
    assert(f.Show(controller,8,Fixture::Begin));
    ++f.proof.privacyGeneration;
    assert(!f.Apply(controller,RtxPairingAction::Confirm,Press(9),true,Fixture::Begin) && f.trace.empty());
    assert(controller.State()==Phase::Idle);

    assert(f.Show(controller,20,Fixture::Begin));
    const auto confirmed=Fixture::Begin+1;
    assert(f.Apply(controller,RtxPairingAction::Confirm,Press(21),true,confirmed) && controller.State()==Phase::Active);
    assert(f.trace=="GSO" && f.deadline==confirmed+debug_pairing::CodeLifetimeMs);
    assert(!controller.VerifiedCandidate({f.prompt,Fixture::Guard+1},confirmed));
    assert(!f.Apply(controller,RtxPairingAction::Decline,Press(23,InputOrigin::Synthetic),true,confirmed));
    assert(controller.VerifiedCandidate(f.candidateToken,confirmed));
    assert(!controller.VerifiedCandidate(f.candidateToken,confirmed) && f.trace=="GSOF");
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
    assert(!f.Show(controller,25,confirmed));
    f.retireReady=true;
    f.stopReady=false;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHWWRRT" && controller.State()==Phase::Stopping && f.worker);
    f.stopReady=true;
    controller.Service(confirmed);
    assert(f.trace=="GSOFHHWWRRTT" && controller.State()==Phase::Idle && !f.worker);

    Fixture fail;
    RtxPairingController denied(fail.Ops(),true);
    assert(fail.Show(denied,1,200));
    fail.storage=false;
    assert(!fail.Apply(denied,RtxPairingAction::Confirm,Press(2),true,201));
    denied.Service(201);
    assert(fail.trace=="GSFHR" && denied.State()==Phase::Idle && !fail.worker);
    Fixture failedOpen;
    failedOpen.openOkay=false;
    RtxPairingController incomplete(failedOpen.Ops(),true);
    assert(failedOpen.Show(incomplete,1,200));
    assert(!failedOpen.Apply(incomplete,RtxPairingAction::Confirm,Press(2),true,201));
    incomplete.Service(201);
    assert(failedOpen.trace=="GSOFHWRT" && incomplete.State()==Phase::Idle);

    Fixture deniedGuard;
    deniedGuard.guardOkay=false;
    RtxPairingController noGuard(deniedGuard.Ops(),true);
    assert(deniedGuard.Show(noGuard,1,200) && !deniedGuard.Apply(noGuard,RtxPairingAction::Confirm,Press(2),true,201));
    assert(deniedGuard.trace=="G" && noGuard.State()==Phase::Idle && !deniedGuard.worker);

    Fixture localCancel;
    RtxPairingController declining(localCancel.Ops(),true);
    assert(localCancel.Show(declining,1,200) && localCancel.Apply(declining,RtxPairingAction::Confirm,Press(2),true,201));
    assert(!localCancel.Apply(declining,RtxPairingAction::Decline,Press(2),true,201));
    assert(localCancel.Apply(declining,RtxPairingAction::Decline,Press(3),true,201));
    assert(!declining.VerifiedCandidate(localCancel.candidateToken,201) && localCancel.trace=="GSOF");
    declining.Service(201);
    assert(localCancel.trace=="GSOFHWRT" && declining.State()==Phase::Idle);

    Fixture revokedService;
    RtxPairingController revoked(revokedService.Ops(),true);
    assert(revokedService.Show(revoked,1,200) && revokedService.Apply(revoked,RtxPairingAction::Confirm,Press(2),true,201));
    ++revokedService.proof.serviceGeneration;
    assert(!revoked.VerifiedCandidate(revokedService.candidateToken,202) && revokedService.trace=="GSOF");
    revoked.Service(202);
    assert(revokedService.trace=="GSOFHWRT" && revoked.State()==Phase::Idle);

    Fixture expiry;
    RtxPairingController expiring(expiry.Ops(),true);
    assert(expiry.Show(expiring,12,100) && expiry.Apply(expiring,RtxPairingAction::Confirm,Press(13),true,101));
    expiring.Service(expiry.deadline-1);
    assert(expiring.State()==Phase::Active);
    assert(!expiring.VerifiedCandidate(expiry.candidateToken,expiry.deadline));
    expiring.Service(expiry.deadline);
    assert(expiry.trace=="GSOFHWRT" && expiring.State()==Phase::Idle);

    Fixture reversed;
    RtxPairingController rollback(reversed.Ops(),true);
    assert(reversed.Show(rollback,12,200) && reversed.Apply(rollback,RtxPairingAction::Confirm,Press(13),true,201));
    rollback.Service(200);
    assert(reversed.trace=="GSOFHWRT" && rollback.State()==Phase::Idle);

    Fixture startup;
    RtxPairingController startupA(startup.Ops(),true);
    startup.changeDuringGuard=true;
    assert(startup.Show(startupA,9,200));
    assert(!startup.Apply(startupA,RtxPairingAction::Confirm,Press(10),true,201));
    assert(startup.trace=="GF" && startupA.State()==Phase::Hiding);
    startupA.Service(201);
    assert(startup.trace=="GFHR" && startupA.State()==Phase::Idle);

    startup.changeDuringGuard=false;
    startup.changeDuringStart=true;
    startup.trace.clear();
    assert(startup.Show(startupA,10,202));
    assert(!startup.Apply(startupA,RtxPairingAction::Confirm,Press(11),true,203));
    assert(startup.trace=="GSF" && startupA.State()==Phase::Hiding);
    startupA.Service(203);
    assert(startup.trace=="GSFHWRT" && startupA.State()==Phase::Idle);

    startup.changeDuringStart=false;
    startup.changeDuringOpen=true;
    startup.trace.clear();
    assert(startup.Show(startupA,11,204));
    assert(!startup.Apply(startupA,RtxPairingAction::Confirm,Press(12),true,205));
    assert(startup.trace=="GSOF" && startupA.State()==Phase::Hiding);
    assert(!startupA.VerifiedCandidate(startup.candidateToken,205));
    startupA.Service(205);
    assert(startup.trace=="GSOFHWRT" && startupA.State()==Phase::Idle);

    Fixture reuse;
    RtxPairingController reissued(reuse.Ops(),true);
    assert(!reissued.Apply({RtxPairingAction::Confirm,1,Press(6),true},100));
    assert(reuse.trace.empty());
    assert(reuse.Show(reissued,5,100));
    assert(!reuse.Apply(reissued,RtxPairingAction{},Press(6),true,101));
    assert(!reissued.Apply({RtxPairingAction::Confirm,0,Press(6),true},101));
    assert(reuse.Apply(reissued,RtxPairingAction::Confirm,Press(6),true,101));
    const auto stale=reuse.candidateToken;
    assert(reuse.Apply(reissued,RtxPairingAction::Decline,Press(7),true,102));
    reissued.Service(102);
    assert(reissued.State()==Phase::Idle);
    assert(reuse.Show(reissued,8,103) && reuse.prompt!=stale.prompt);
    assert(!reissued.Apply({RtxPairingAction::Confirm,stale.prompt,Press(9),true},104));
    assert(reuse.Apply(reissued,RtxPairingAction::Confirm,Press(9),true,104));
    assert(stale.lease==reuse.candidateToken.lease);
    assert(!reissued.VerifiedCandidate(stale,104) && reissued.State()==Phase::Active);
    assert(reissued.VerifiedCandidate(reuse.candidateToken,104) && reissued.State()==Phase::Hiding);
    reissued.Service(105);
    assert(reissued.State()==Phase::Idle);

}
