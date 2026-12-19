// Host test for nv_disp_driver.h / nv_disp_flipper.h (RTX 2080 resident display
// driver, milestone D1): both outputs brought up and torn down through the quiet
// runners, flips through the flipper (ring wrap, mailbox, watchdog), shared instmem,
// failure fallbacks and the head-0 invariant check, against the shared fake engine.
#include "../test_nv_disp_head/head_fake.h"
#include "nv_disp_driver.h"
#include "nv_dp_link_watch.h"
#include "nv_bar1_pool.h"
#include "nv_disp_hole.h"
#include "nv_glass_layout.h"
#include "nv_glass_slot_evidence.h"
#include "nv_glass_extra_fallback.h"
#include <cstring>
#include <cstdio>
#include "nv_glass_policy_transaction.h"
#include "nv_direct_admission.h"
#include "nv_ce_present_api.h"
#include "rtx_pairing_nv_lease.h"
static Rom g_rom;

struct DRig{
    Core c;HBackend b{c};Runner<HBackend>* r0;HeadRunner<HBackend>* r1;NvDisplayDriver<HBackend>* d;
    DRig(){
        g_rom=MakeRom();
        r0=new Runner<HBackend>();r0->b=&b;r0->base=GopFlipConfig(3840,2160,16384,0xcf,256ull<<20);
        r1=new HeadRunner<HBackend>();r1->b=&b;r1->vb=g_rom.V();r1->cfg.base=r0->base;
        assert(ResolveHeadConfig(r1->vb,4,r1->cfg,r1->dpout));r1->resolved=true;
        c.cfg=r1->cfg;c.vb=&r1->vb;c.dpout=r1->dpout;c.img=&r1->img;c.hp=&r1->pushes;c.Gop();
        b.s3busy=true;                                                  // the driver must coexist anyway
        d=new NvDisplayDriver<HBackend>();d->b=&b;d->r0=r0;d->r1=r1;
    }
    ~DRig(){delete d;delete r1;delete r0;}
    uint32_t Arm(uint32_t ch,uint32_t m){return c.R(RegArm(ch,m));}
    void Gop0(){ // head 0 / window 0 as the GOP left it
        assert(Arm(1,c57e::SET_CONTEXT_DMA_ISO0)==kHandleGop&&Arm(1,c57e::SET_OFFSET0)==0);
        assert((c.R(RegChnCtl(1))&0x13)==0x01&&c.R(RegPbLo(1))==1);
        assert(c.R(RegArm(kChidCore,c57d::HeadRasterSize(0)))==r0->base.gop.headRaster);}
    void Flip(uint32_t o,uint32_t n){for(uint32_t i=0;i<n;++i){
        int8_t bb=d->Back(o);
        for(int k=0;k<5000&&bb<0;++k){d->Tick();bb=d->Back(o);}
        assert(bb>=0&&d->Present(o,bb)>=0);
        for(int k=0;k<5000&&(d->f[o].state==FlipState::Armed||d->f[o].queued>=0);++k)d->Tick();
        assert(d->f[o].state==FlipState::Idle&&d->f[o].front==bb);}}
};
static uint32_t Errors(const HBackend& b){return uint32_t(b.Count("\"ok\":0"));}

static void TestOutput0(){
    DRig g;
    assert(g.d->Up0()&&g.d->Live(0)&&g.d->f[0].front==0);
    assert(g.Arm(1,c57e::SET_CONTEXT_DMA_ISO0)==kHandleIsoPitch&&g.Arm(1,c57e::SET_OFFSET0)==0); // first flip: no visible change
    assert(g.c.R(kRegInstTarget)==9&&Errors(g.b)==0&&g.r0->quietSteps>50);
    assert(g.b.Count("nv_disp_step")==0);                               // quiet: no per-step JSON
    // A destination with unconfirmed CE completion cannot be reused.
    assert(g.d->f[0].Back(1) == -1);
    g.d->f[0].nbuf = 3;
    assert(g.d->f[0].Back(1) == 2);
    g.d->f[0].nbuf = 2;
    g.Flip(0,1);assert(g.Arm(1,c57e::SET_OFFSET0)==uint32_t(g.r0->cfg.surf[1].vram>>8));
    g.Flip(0,200);                                                      // ring wraps (16 words per flip)
    assert(g.d->f[0].st.completes==201&&g.d->f[0].st.wraps>=3&&g.d->f[0].fail==FlipFail::None);
    assert(g.d->Down0()&&!g.d->Live(0));
    g.Gop0();assert(g.c.R(kRegInstTarget)==1&&g.c.R(kRegInstAddr)==0&&!g.r0->st.live);
    assert(g.Arm(1,c57e::SET_CONTEXT_DMA_NOTIFIER)==0);
    // up again (the runner re-preflights)
    assert(g.d->Up0()&&g.d->Down0());g.Gop0();
}
static void TestQuiescePresentQueue() {
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    auto& dark = g.d->f[0];
    auto& healthy = g.d->f[1];
    dark.SetThird(g.d->HeadZeroThird());
    const int8_t front = dark.front;
    const int8_t next = g.d->Back(0);
    assert(dark.PresentDrained() && next >= 0);
    assert(g.d->Present(0, next) == 0);
    assert(!dark.PresentDrained() && dark.armed == next);
    // Retire only the reserved mailbox request. The exact armed flip
    // continues through the normal LOADV gate on a real driver tick.
    const int8_t mailbox = g.d->Back(0);
    assert(mailbox >= 0 && mailbox != front && mailbox != next);
    assert(g.d->Present(0, mailbox) == 1 && dark.queued == mailbox);
    dark.DropQueuedPresent();
    assert(dark.queued < 0 && dark.front == front && dark.armed == next);
    g.Flip(1, 3);
    assert(healthy.st.completes == 3 && dark.PresentDrained() && dark.front == next);
    assert(dark.st.completes == 1 && dark.st.replaced == 1);
    g.c.R(RegGet(dark.chid)) ^= 4;
    assert(!dark.PresentDrained() && healthy.PresentDrained());
    g.c.R(RegGet(dark.chid)) = dark.put;
    g.c.R(RegChnStatus(dark.chid)) |= kWinMethodExecBusy;
    assert(!dark.PresentDrained());
}

static void TestPausedLinkKeepsSiblingLive() {
    for (uint32_t darkHead=0;darkHead<2;++darkHead) {
        DRig g;
        assert(g.d->Up0() && g.d->Up1());
        const uint32_t other=darkHead^1;
        auto& dark=g.d->f[darkHead];
        auto& healthy=g.d->f[other];
        g.c.manualLoadv=true;
        const int8_t oldFront=dark.front;
        const int8_t pending=g.d->Back(darkHead);
        assert(pending>=0 && g.d->Present(darkHead,pending)==0);
        g.d->Tick(1u<<darkHead);
        assert(dark.ReadyForLinkRestore() && !dark.PresentDrained());
        g.c.R(RegGet(dark.chid))^=4;
        assert(!dark.ReadyForLinkRestore());
        g.c.R(RegGet(dark.chid))=dark.put;
        assert(dark.ReadyForLinkRestore());

        // The dark head never generates a LOADV, even past its watchdog.
        // Only the companion advances, and no dark slot is recycled.
        for(unsigned frame=0;frame<12;++frame){
            ++g.c.loadvManual[other];
            const auto slot=healthy.Back();
            assert(slot>=0 && healthy.Present(slot)==0);
            g.d->Tick(1u<<darkHead);
            g.b.t+=50000;
            ++g.c.loadvManual[other];
            g.d->Tick(1u<<darkHead);
            assert(healthy.front==slot && g.d->Live(other));
            assert(dark.front==oldFront && dark.armed==pending && dark.ScanoutOwns(pending));
        }
        assert(dark.fail==FlipFail::None && healthy.st.completes==12);
        // After relink a real LOADV retires the arm. Only then may both
        // outputs rejoin, with the ordinary retirement rules still intact.
        ++g.c.loadvManual[darkHead];
        g.d->Tick(1u<<darkHead);
        assert(dark.PresentDrained() && dark.front==pending);
        assert(dark.ScanoutOwns(oldFront));
        ++g.c.loadvManual[darkHead];
        assert(dark.Back()>=0 && !dark.ScanoutOwns(oldFront));
        g.c.manualLoadv=false;
        g.d->Quiesce();
    }
}

// 19 Dec RTX boot after a reset: head 1 must never scan out the bring-up test
// patterns or uninitialised VRAM. The desktop's Up1(true) fills C black before the
// window UPDATE shows it, and D black before any flip; `driver up 1` keeps the patterns.
static void TestHead1BlankBeforeShow(){
    for(const bool blank:{true,false}){
        DRig g;
        assert(g.d->Up0()&&g.d->Up1(blank));
        const Surface c=g.r1->win.surf,dd=NvDisplayDriver<HBackend>::Second(c);
        const HBackend::Fill* fc=nullptr;const HBackend::Fill* fd=nullptr;
        for(const auto& f:g.b.fills){if(f.vram==c.vram)fc=&f;if(f.vram==dd.vram)fd=&f;}
        assert(fc&&fd);
        // Before the show: window 2 was not yet scanning out C.
        assert(fc->iso==0||fc->offset!=uint32_t(c.vram>>8));
        assert(g.Arm(3,c57e::SET_CONTEXT_DMA_ISO0)==kHandleIsoPitch&&g.Arm(3,c57e::SET_OFFSET0)==uint32_t(c.vram>>8));
        // D is filled while C is still the front buffer.
        assert(fd->offset==uint32_t(c.vram>>8)&&g.d->f[1].front==0);
        if(blank){
            assert(fc->colour==kHeadBlank&&fc->marker==kHeadBlank&&fc->lines==0);
            assert(fd->colour==kHeadBlank&&fd->marker==kHeadBlank&&fd->lines==0);
        }else{
            assert(fc->colour==kHeadFill&&fc->marker==kHeadMarker&&fc->lines==kHeadMarkerLines);
            assert(fd->colour==kFillD);
        }
        assert(g.d->Down1()&&g.d->Down0());
    }
}
static void TestBothOutputs(){
    for(int order=0;order<2;++order){
        DRig g;
        if(order==0){assert(g.d->Up0());assert(g.d->Up1());}else{assert(g.d->Up1());assert(g.d->Up0());}
        assert(g.d->Live(0)&&g.d->Live(1)&&!memcmp(g.r0->img.words,g.r1->img.words,sizeof(g.r0->img.words))); // one shared image
        assert(g.Arm(3,c57e::SET_CONTEXT_DMA_ISO0)==kHandleIsoPitch&&g.c.R(0x689100)==1&&g.c.R(0x689000)==0);
        g.Flip(0,5);g.Flip(1,5);
        assert(g.Arm(3,c57e::SET_OFFSET0)==uint32_t(g.d->f[1].surf[g.d->f[1].front].vram>>8));
        assert(g.d->f[1].surf[1].vram==0x6600000&&g.d->f[1].surf[0].vram==0x4400000);
        // head 1 down first keeps instmem (window 0 live); head 0 keeps flipping
        assert(g.d->Down1()&&!g.d->Live(1)&&g.c.R(kRegInstTarget)==9&&g.Arm(3,c57e::SET_CONTEXT_DMA_ISO0)==0);
        assert((g.c.R(RegChnCtl(3))&0x13)==0&&(g.c.R(0x688340)&0xff)==0);
        g.Flip(0,3);
        assert(g.d->Down0());g.Gop0();assert(g.c.R(kRegInstTarget)==1);
        assert(g.r1->st.guardHits==0&&Errors(g.b)==0);
    }
    {DRig g;assert(g.d->Up0()&&g.d->Up1());
     assert(g.d->Down0()&&g.c.R(kRegInstTarget)==9);                   // head 0 down first: core live, instmem kept
     g.Gop0();g.Flip(1,3);
     assert(g.d->Down1()&&g.c.R(kRegInstTarget)==1&&(g.c.R(RegChnCtl(0))&0x13)==0x01);}
    {DRig g;assert(g.d->Up0()&&g.d->Up1());g.d->Quiesce();             // pre-reset: both down, GOP state
     assert(!g.d->AnyLive());g.Gop0();assert(g.c.R(kRegInstTarget)==1&&(g.c.R(RegChnCtl(3))&0x13)==0);}
    {DRig g;g.d->Command("up both");assert(g.d->AnyLive()&&g.b.Count("\"nv_driver_status\"")==1);
     g.d->Command("bench 0 30");assert(g.b.Count("\"completed\":30")==1);
     g.d->Command("bench 1 30");assert(g.b.Count("\"completed\":30")==2);
     g.d->Command("probe 1 8");assert(g.b.Count("\"nv_driver_probe\":1")==8&&g.b.Count("\"nv_driver_hist\":1")>=1);
     assert(g.d->f[1].st.latHist[0]+g.d->f[1].st.latHist[1]+g.d->f[1].st.latHist[2]+g.d->f[1].st.latHist[3]+g.d->f[1].st.latHist[4]+
            g.d->f[1].st.latHist[5]+g.d->f[1].st.latHist[6]==g.d->f[1].st.completes);
     g.d->Command("flip 9 0");assert(g.b.Count("\"usage\"")==1);
     g.d->Command("down all");assert(!g.d->AnyLive());g.Gop0();
     for(auto& l:g.b.lines)assert(l.size()<318&&l.back()=='\n');              // no truncated status lines
     assert(g.b.Count("\"nv_driver_out\":1")>=1);}
}

static void TestDirectClientAndSibling(bool extra){
    using namespace brook::nvbar1;
    DRig g;
    constexpr uint64_t limit=(8ull<<30)-1;
    g.r0->base.clientIsoLimit=g.r1->cfg.base.clientIsoLimit=limit;
    if(extra)g.r0->base.isoLimit=g.r1->cfg.base.isoLimit=kGlassExtraLimit-1;
    assert(g.d->Up0() && g.d->Up1());
    assert(!memcmp(g.r0->img.words,g.r1->img.words,sizeof(g.r0->img.words)));
    auto& flipper=g.d->f[0];
    constexpr int8_t slot=NvWindowFlipper<HBackend>::kFirstClient;
    if(extra){
        g.d->f[0].SetThird(g.d->HeadZeroThird());
        g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
        for(uint32_t head=0;head<2;++head){
            auto& f=g.d->f[head];
            auto fourth=f.surf[0];
            fourth.vram=kApertureBytes+head*kScanoutSlot;
            f.SetFourth(fourth);
            assert(f.nbuf==4 && f.nbuf==slot && !f.IsClient(3) && f.IsClient(slot));
        }
    }
    const Surface first{0x40000000,3840,2160,15360,c57e::FORMAT_X8R8G8B8};
    ClientSurface tiled{};
    const uint64_t tiledBytes=15360ull*2304;
    assert(ClientScanoutSurface(first,tiledBytes,limit,true,5,tiled));
    assert(!ClientScanoutSurface(first,tiledBytes-1,limit,true,5,tiled));
    assert(!ClientScanoutSurface(first,tiledBytes,first.vram+tiledBytes-2,true,5,tiled));
    assert(!ClientScanoutSurface(first,tiledBytes,limit,true,6,tiled));
    auto misaligned=first;misaligned.vram+=256;
    assert(!ClientScanoutSurface(misaligned,tiledBytes,limit,true,5,tiled));
    assert(tiled.handle==kHandleClientBlock && tiled.storage==5);
    g.c.manualLoadv=true;
    assert(flipper.PresentClient(slot,tiled)==0 && flipper.ClientOwned(slot));
    assert(flipper.PresentClient(slot,tiled)<0);
    assert(g.Arm(1,c57e::SET_CONTEXT_DMA_ISO0)==kHandleClientBlock);
    assert(g.Arm(1,c57e::SET_STORAGE)==5 && g.Arm(1,c57e::SET_OFFSET0)==first.vram>>8);
    ++g.c.loadvManual[0];
    assert(flipper.Poll()==FlipState::Idle && flipper.front==slot);
    auto& sibling=g.d->f[1];
    const int8_t back=extra?3:sibling.Back();
    assert(back>=0 && sibling.Present(back)==0);
    ++g.c.loadvManual[1];
    assert(sibling.Poll()==FlipState::Idle && sibling.front==back);
    assert(flipper.front==slot && flipper.ClientOwned(slot));
    const int8_t compose=extra?3:flipper.Back();
    assert(compose>=0 && compose<int8_t(flipper.nbuf) && flipper.Present(compose,0,1,37)==0);
    assert(!flipper.confirmedReplacement);
    ++g.c.loadvManual[0];
    assert(flipper.Poll()==FlipState::Idle && flipper.front==compose && flipper.ClientOwned(slot));
    assert(flipper.confirmedReplacement==37);
    ++g.c.loadvManual[0];
    flipper.TickVblank();
    assert(!flipper.ClientOwned(slot));
    g.c.manualLoadv=false;
    g.d->Quiesce();
    g.Gop0();
}
static void TestDirectLiveAdmission(){
    DRig g;
    constexpr uint64_t limit=(8ull<<30)-1;
    g.r0->base.clientIsoLimit=g.r1->cfg.base.clientIsoLimit=limit;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    DirectAdmission policy;
    const uint64_t owner=13, display=21;
    assert(!policy.Enable(owner,display,3,0,0));
    policy.Observe(owner,display);
    assert(policy.Enable(owner,display,3,0,0));
    const uint64_t on=policy.generation;
    assert(policy.Enable(owner,display,3,0,0) && policy.generation==on);
    assert(!policy.Admit(owner+1,display) && !policy.Admit(owner,display+1));
    constexpr int8_t slot=NvWindowFlipper<HBackend>::kFirstClient;
    ClientSurface client{};
    const Surface src{0x40000000,3840,2160,15360,c57e::FORMAT_X8R8G8B8};
    assert(ClientScanoutSurface(src,15360ull*2304,limit,true,5,client));
    auto& a=g.d->f[0];auto& b=g.d->f[1];
    assert(a.PresentClient(slot,client)==0);
    assert(a.PresentClient(slot+1,client)==1 && a.queued==slot+1);
    assert(b.PresentClient(slot,client)==0);
    ++g.c.loadvManual[1];
    assert(b.Poll()==FlipState::Idle && b.front==slot);
    policy.NoteClient(0);policy.NoteClient(1);
    policy.Disable(100);
    const uint64_t off=policy.generation;
    policy.Disable(101);
    const auto refresh=[&](uint64_t now) {
        uint32_t held=0,replaced=0;
        for(uint32_t head=0;head<2;++head){
            const auto& f=g.d->f[head];
            if(f.ClientOwned(slot) || f.ClientOwned(slot+1))held|=1u<<head;
            if(f.confirmedReplacement==off && f.front>=0 && !f.IsClient(f.front))replaced|=1u<<head;
        }
        policy.Refresh(owner,display,3,held,0,replaced,now);
    };
    assert(off==on+1 && !policy.Admit(owner,display));
    assert(!policy.ReplacementTag(owner,display,0,on));
    assert(!policy.ReplacementTag(owner,display,0,0));
    assert(!policy.ReplacementTag(owner+1,display,0,off));
    assert(!policy.ReplacementTag(owner,display+1,0,off));
    assert(!policy.Enable(owner,display,3,3,0));
    const int8_t aBack=a.Back(), bBack=b.Back();
    assert(aBack>=0 && bBack>=0);
    assert(a.Present(aBack,0,1,policy.ReplacementTag(owner,display,0,off))==1 && a.queued==aBack);
    assert(!a.ClientOwned(slot+1));
    // A newer unmarked compose replacing a queued proof cannot certify Off.
    assert(a.Present(aBack)==1 && !a.replacementTag[aBack]);
    assert(a.Present(aBack,0,1,off)==1);
    assert(b.Present(bBack,0,1,policy.ReplacementTag(owner,display,1,off))==0);
    refresh(102);
    assert(policy.phase==DirectAdmissionPhase::Draining && !policy.confirmed);
    ++g.c.loadvManual[1];b.Poll();
    assert(b.confirmedReplacement==off && b.ClientOwned(slot));
    refresh(103);
    assert(!policy.confirmed);
    ++g.c.loadvManual[1];b.TickVblank();
    refresh(104);
    assert(policy.confirmed==2);
    ++g.c.loadvManual[0];a.Poll(); // the armed direct slot becomes front
    assert(a.front==slot && !a.confirmedReplacement);
    ++g.c.loadvManual[0];a.Poll(); // the newly armed replacement becomes front
    assert(a.confirmedReplacement==off && a.ClientOwned(slot));
    refresh(105);
    assert(policy.phase==DirectAdmissionPhase::Draining && policy.confirmed==2);
    ++g.c.loadvManual[0];a.TickVblank();
    refresh(106);
    assert(policy.phase==DirectAdmissionPhase::Off && policy.confirmed==3);
    assert(policy.Enable(owner,display,3,0,0));
    assert(policy.generation==off+1);
    policy.Disable(107); // No client was submitted in this generation.
    assert(policy.phase==DirectAdmissionPhase::Off && !policy.affected);
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

// T34: the boot trial armed direct scanout for BG3's first launch; the first
// standby after use left it Uncertain. Status must name both.
static void TestDirectProvenance() {
    DirectAdmission boot;
    boot.Observe(7,8);
    assert(boot.armedBy==DirectArm::None && boot.lastDisarm==DirectDisarm::None);
    assert(boot.Enable(7,8,3,0,0,DirectArm::Boot));
    assert(boot.armedBy==DirectArm::Boot && boot.arms==1 && !boot.allowBootOn);
    boot.NoteClient(0);
    boot.Refresh(7,8,0,0,0,0,600000);   // both heads in standby after use
    assert(boot.phase==DirectAdmissionPhase::Uncertain && boot.lastDisarm==DirectDisarm::Unusable && boot.disarms==1);
    assert(!boot.Enable(7,8,3,0,0));    // Uncertain is never revived
    boot.Refresh(7,8,3,0,0,0,600100);
    assert(boot.disarms==1);            // no double count once Uncertain

    DirectAdmission owner;
    owner.Observe(7,8);
    assert(owner.Enable(7,8,3,0,0));
    assert(owner.armedBy==DirectArm::Manual);
    owner.NoteClient(1);
    owner.Refresh(9,8,3,0,0,0,10);
    assert(owner.lastDisarm==DirectDisarm::OwnerChanged);

    DirectAdmission manual;
    manual.Observe(7,8);
    assert(manual.Enable(7,8,3,0,0));
    manual.Disable(5);                  // unused: straight to Off
    assert(manual.phase==DirectAdmissionPhase::Off && manual.lastDisarm==DirectDisarm::Manual && manual.disarms==1);
    manual.Disable(6);                  // already off: nothing to record
    assert(manual.disarms==1);
    assert(!strcmp(DirectDisarmName(DirectDisarm::Unusable),"heads unusable (standby, unplug or recovery) while used"));
    assert(!strcmp(DirectArmName(DirectArm::Boot),"boot trial"));
}

static void TestDirectStandbyBeforeFirstClient() {
    DirectAdmission initial;
    initial.Observe(7,8);
    assert(initial.Enable(7,8,3,0,0));
    const auto generation=initial.generation;
    auto policy=initial;
    // Both heads in D3, then staggered D0 and link confirmation.
    for(unsigned usable : {0u,0u,1u,3u}) {
        policy.Refresh(7,8,usable,0,0,0,600000,true);
        assert(policy.phase==DirectAdmissionPhase::On && !policy.Admit(7,8));
        assert(!policy.Enable(7,8,usable,0,0));
    }
    auto disabled=policy;
    disabled.Disable(600010);
    disabled.Refresh(7,8,3,0,0,0,601000);
    assert(disabled.phase==DirectAdmissionPhase::Off && !disabled.Admit(7,8));
    policy.Refresh(7,8,3,0,0,0,601000);
    assert(policy.Admit(7,8) && policy.generation==generation && !policy.affected);

    for(unsigned failure=0; failure<9; ++failure) {
        auto p=initial;
        if(failure==5 || failure==6 || failure==7)p.NoteClient(0);
        if(failure==6 || failure==7)p.Disable(10);
        if(failure==7) {
            p.Refresh(7,8,3,0,0,1,11);
            assert(p.Enable(7,8,3,0,0)); // a completed drain does not erase prior use
        }
        if(failure==8)p.Refresh(7,8,0,0,0,0,12,true);
        p.Refresh(failure==0?9:7,failure==1?9:8,0,failure==2?1:0,failure==3?2:0,0,13,
                  failure!=4 && failure!=8);
        assert(p.phase==DirectAdmissionPhase::Uncertain);
        p.Refresh(7,8,3,0,0,0,14);
        assert(!p.Admit(7,8) && !p.Enable(7,8,3,0,0));
    }
}

static void TestDirectLiveUncertainty() {
    for(unsigned failure=0;failure<5;++failure){
        DirectAdmission policy;
        policy.Observe(7,8);
        assert(policy.Enable(7,8,3,0,0));
        policy.NoteClient(1);
        policy.Disable(100);
        policy.Refresh(failure==0?9:7,failure==1?9:8,failure==2?1:3,2,
                       failure==3?2:0,2,failure==4?2100:101);
        assert(policy.phase==DirectAdmissionPhase::Uncertain && !policy.Admit(7,8));
        assert(!policy.ReplacementTag(7,8,1,policy.generation));
        policy.Observe(9,9);
        assert(!policy.Enable(9,9,3,0,0));
        policy.Disable(2200);
        assert(policy.phase==DirectAdmissionPhase::Uncertain);
    }
    DirectAdmission waiting;
    waiting.Disable(1);
    assert(!waiting.allowBootOn && waiting.phase==DirectAdmissionPhase::Off);
}
static void TestFailures(){
    // A wedged window 0: the flip times out, the restore cannot land, the abort runs and
    // instmem stays valid under the live reference (guard).
    {DRig g;assert(g.d->Up0());g.Flip(0,1);g.d->f[0].paced=false;
     int8_t back=-1;
     for(int i=0;i<32&&back<0;++i)back=g.d->Back(0);
     g.c.wstall.insert(1);
     assert(back>=0&&g.d->Present(0,back)==0);
     for(int k=0;k<200000&&g.d->Live(0);++k)g.d->Tick();
     assert(!g.d->Live(0)&&g.d->out[0]==OutState::Failed&&g.d->f[0].fail==FlipFail::Timeout&&g.d->failures[0]==1);
     assert(g.b.Count("\"nv_driver\":\"flip-failed\"")==1&&!g.r0->st.live&&g.c.R(kRegInstTarget)==9);
     assert(g.d->Down0()&&g.d->out[0]==OutState::Off);}             // a failed output can be cleared
    // A transient wedge: the flip fails but the restore lands: head 0 back on the GOP surface.
    {DRig g;assert(g.d->Up0());g.Flip(0,1);g.d->f[0].paced=false;
     int8_t back=-1;
     for(int i=0;i<32&&back<0;++i)back=g.d->Back(0);
     g.c.wstall.insert(1);
     assert(back>=0&&g.d->Present(0,back)==0);
     for(int k=0;k<200000&&g.d->f[0].state==FlipState::Armed;++k){g.d->f[0].TickVblank();(void)g.d->f[0].Poll();}
     g.c.wstall.erase(1);g.c.ExecuteW(1,g.d->f[0].put);g.d->Tick();
     assert(g.d->out[0]==OutState::Failed);g.Gop0();assert(g.c.R(kRegInstTarget)==1);}
    // Exception on a head-1 flip: output 1 goes down, output 0 keeps flipping.
    {DRig g;assert(g.d->Up0()&&g.d->Up1());g.d->f[1].paced=false;g.c.wexcept=true;
     assert(g.d->Present(1,g.d->Back(1))==0);g.d->Tick();
     assert(g.d->out[1]==OutState::Failed&&g.d->f[1].fail==FlipFail::Exception&&g.d->Live(0));
     g.c.wexcept=false;g.Flip(0,2);assert(g.d->Down0());g.Gop0();}
    // Head-0 invariant changed under us: everything goes down.
    {DRig g;assert(g.d->Up0()&&g.d->Up1());g.c.R(RegArm(kChidCore,c57d::HeadPixelClock(0)))^=1;g.b.t+=2000000;g.d->Tick();
     assert(!g.d->AnyLive()&&g.d->invariantFails==1);}
    // The flipper refuses writes outside its channel.
    {DRig g;assert(g.d->Up0());const size_t n=g.c.written.size();g.d->f[0].Wr(RegPut(3),4);
     assert(g.d->f[0].state==FlipState::Failed&&g.d->f[0].fail==FlipFail::Guard&&g.c.written.size()==n);
     g.d->Tick();assert(g.d->out[0]==OutState::Failed);}
    // Preflight refused (instmem owned by someone else): nothing written.
    {DRig g;g.c.R(kRegInstTarget)=9;g.c.R(kRegInstAddr)=0x1234;assert(!g.d->Up0()&&g.c.written.empty()&&g.d->out[0]==OutState::Failed);}
}

static void TestKvmReadmission(){
    constexpr uint64_t minutesAway = 86 * 60 * 1000;
    {
        DRig cold;
        DpReadmission primary;
        const size_t writes=cold.c.written.size();
        assert(primary.Sample(0,false) && !primary.Try(0,false));
        cold.b.t+=minutesAway*1000;
        assert(!cold.d->AnyLive() && cold.c.written.size()==writes);
        assert(primary.Sample(minutesAway,false) && primary.Try(minutesAway,true));
        assert(cold.d->Head0Intact() && cold.d->Up0() && cold.d->Up1());
        cold.Flip(0,1);
        cold.Flip(1,1);
    }
    DRig g;
    DpReadmission secondary;
    assert(g.d->Up0());
    for(uint64_t now=0;now<minutesAway;now+=60000){
        g.b.t+=60000000;
        assert(secondary.Sample(now,false) && !secondary.Try(now,false));
        g.Flip(0,1);
    }
    assert(!g.d->Live(1) && g.d->f[0].st.completes>=86);
    // The KVM emits no HPD event. The next periodic qualified probe enables
    // the never-bound output through its actual preflight/train/init path.
    assert(secondary.Sample(minutesAway,false) && secondary.Try(minutesAway,true));
    assert(g.d->Up1());
    g.Flip(1,1);

    assert(g.d->Down0());
    const auto raster=RegArm(kChidCore,c57d::HeadRasterSize(0));
    const uint32_t savedRaster=g.c.R(raster);
    g.c.R(raster)=0;
    DpReadmission primary;
    const uint64_t before=g.d->f[1].st.completes;
    for(uint64_t now=0;now<minutesAway;now+=60000){
        g.b.t+=60000000;
        assert(primary.Sample(now,false) && !primary.Try(now,false));
        g.Flip(1,1);
    }
    assert(!g.d->Live(0) && g.d->Live(1) && !g.d->invariantFails);
    assert(g.d->f[1].st.completes>=before+86);
    // HPD alone says nothing about the returning primary's mode. The
    // hardware invariant and primary adoption still have to qualify it.
    assert(primary.Sample(minutesAway,true) && primary.Try(minutesAway,true));
    assert(!g.d->Head0Intact());
    assert(!primary.Try(minutesAway+1,true));
    assert(!primary.Try(minutesAway+2,false) && !primary.Try(minutesAway+3,true));
    g.c.R(raster)=savedRaster;
    assert(primary.Sample(minutesAway+DpReadmission::RetryMs,false) &&
           primary.Try(minutesAway+DpReadmission::RetryMs,true));
    assert(g.d->Head0Intact() && g.d->Up0());
    static DpRecoveryTrace trace;
    trace.Enable(true);
    trace.AwaitFrame(0,g.d->f[0].flipLogN);
    g.d->onRetire=[](uint32_t head,uint64_t flip){(void)trace.FreshFrame(head,flip,true);};
    g.Flip(1,1);
    assert(!trace.heads[0].frames && !trace.heads[1].frames);
    g.Flip(0,2);
    assert(trace.heads[0].frames==1 && !trace.heads[1].frames);
    trace.AwaitFrame(1,g.d->f[1].flipLogN);
    g.Flip(1,1);
    assert(trace.heads[0].frames==1 && trace.heads[1].frames==1);
    assert(g.d->Live(0) && g.d->Live(1) && g.d->f[0].flipLogN && g.d->f[1].flipLogN);
}
// Pacing: at most one completed flip per scanned frame; completions record the scanline.
static void TestPacing(){
    DRig g;assert(g.d->Up0());
    g.Flip(0,40);
    const auto& st=g.d->f[0].st;
    assert(st.completes==40&&st.latchBlank+st.latchActive==40&&g.d->f[0].loadvLive); // LOADV paces; the scanline gate is only the fallback
    g.d->f[0].paced=false;const uint64_t fr=st.frames;g.Flip(0,40);   // unpaced: no per-frame gate
    assert(st.completes==80&&st.frames-fr<40);
    g.d->Command("interval 0 1");assert(g.d->f[0].interval==1);g.Flip(0,1);
    assert(g.c.R(RegArm(1,c57e::SET_PRESENT_CONTROL))==1);
    g.d->Command("interval 0 0");g.Flip(0,1);
    assert(g.d->Down0());
}
// D2 age repair: B is stale at bring-up (full copy); afterwards each buffer gets this
// frame's damage plus the previous frame's.
// A frozen counter cannot establish retirement, even if GET and ARM match.
static void TestLoadv(){
    {DRig g;assert(g.d->Up0());g.Flip(0,10);assert(g.d->f[0].loadvLive&&g.d->f[0].st.completes==10);assert(g.d->Down0());}
    {DRig g;g.c.loadvFrozen=true;assert(g.d->Up0());auto& f=g.d->f[0];
     assert(f.Present(f.Back())==0);g.b.t+=f.kWatchdogUs+1;
     assert(f.Poll()==FlipState::Armed&&f.latchGraces==1&&f.front==0);
     g.b.t+=2*f.frameUs+1;
     assert(f.Poll()==FlipState::Failed&&f.front==0&&f.st.completes==0);
     assert(!f.loadvLive&&f.loadvStuck==1&&f.fail==FlipFail::Timeout&&f.latchGraces==1);
     g.c.loadvFrozen=false;assert(g.d->Down0());}
}
static void TestStaticBar1Fallback() {
    using namespace brook::nvbar1;
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.d->f[0].SetThird(g.d->HeadZeroThird());
    g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
    for (uint32_t head = 0; head < 2; ++head) {
        auto& f = g.d->f[head];
        assert(StaticDisplayAlias(f.surf[0].vram, SurfBytes(f.surf[0])));
        assert(!StaticDisplayAlias(f.surf[1].vram, SurfBytes(f.surf[1])));
        assert(!StaticDisplayAlias(f.surf[2].vram, SurfBytes(f.surf[2])));
        const int8_t glass = f.Back(0);
        assert(glass == 1 && f.Present(glass) >= 0);
        for (unsigned i = 0; i < 5000 && f.front != glass; ++i) g.d->Tick();
        assert(f.front == glass);
        assert(f.Back(0) == 2);
        // Glass loses its spare destination. Its software slot stays
        // reachable once the old front retires.
        for (unsigned i = 0; i < 5000 && f.ScanoutOwns(0); ++i) {
            g.d->Tick();
            f.ReleaseRetired(g.b.rd(RegLoadvCounter(f.head)));
        }
        assert(!f.ScanoutOwns(0) && f.Present(0) >= 0);
        for (unsigned i = 0; i < 5000 && f.front != 0; ++i) g.d->Tick();
        assert(f.front == 0);
    }
    g.d->Quiesce();
}
// Model a completed composition submitted just after every 60 Hz LOADV.
static void TestStaticBar1Cadence(bool extra)
{
    using namespace brook::nvbar1;
    assert(!GlassExtraFits(kApertureBytes-2*kMiB,kGlassExtraBytes));
    assert(!GlassExtraFits(kApertureBytes,kGlassExtraBytes-1));
    assert(!GlassExtraFits(kGlassExtraLimit-kGlassExtraBytes+2*kMiB,kGlassExtraBytes));
    assert(GlassExtraFits(kApertureBytes,kGlassExtraBytes));

    DRig g;
    if(extra) {
        g.r0->base.isoLimit=kGlassExtraLimit-1;
        g.r1->cfg.base.isoLimit=kGlassExtraLimit-1;
    }
    assert(g.d->Up0()&&g.d->Up1());
    g.d->f[0].SetThird(g.d->HeadZeroThird());
    g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
    g.c.manualLoadv=true;
    for(uint32_t head=0;head<2;++head){
        auto& f=g.d->f[head];
        auto& loadv=g.c.loadvManual[head];
        loadv=head ? ~uint32_t{0}-3 : 100;
        if(extra){
            auto fourth=f.surf[0];
            fourth.vram=kApertureBytes+head*kScanoutSlot;
            assert(!StaticDisplayAlias(fourth.vram,SurfBytes(fourth)));
            f.SetFourth(fourth);
        }
        unsigned blocked=0;
        for(unsigned n=0;n<120;++n){
            ++loadv;
            assert(f.Poll()==FlipState::Idle);
            const auto slot=f.Back(0);
            if(slot<0){++blocked;continue;}
            assert(slot!=0&&!f.ScanoutOwns(slot)&&!f.HardwareArmed(slot));
            assert(f.Present(slot)==0);
        }
        assert(blocked==(extra?0:59));
        assert(f.st.presents==120-blocked);
        ++loadv;
        assert(f.Poll()==FlipState::Idle);
        assert(f.st.completes==f.st.presents);
        // The CPU fallback remains accessible even if the next CE target
        // becomes uncertain. Presenting it never modifies the quarantined slot.
        const auto ceTarget=f.Back(0);
        assert(!f.ScanoutOwns(0)&&StaticDisplayAlias(f.surf[0].vram,SurfBytes(f.surf[0])));
        assert(ceTarget!=0&&f.Present(0)==0);
    }
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestExtraFallback()
{
    using namespace brook::nvbar1;
    using Guard=brook::NvGlassExtraFallback;
    DRig g;
    g.r0->base.isoLimit=kGlassExtraLimit-1;
    g.r1->cfg.base.isoLimit=kGlassExtraLimit-1;
    assert(g.d->Up0()&&g.d->Up1());
    g.d->f[0].SetThird(g.d->HeadZeroThird());
    g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
    g.c.manualLoadv=true;
    struct Provider {
        bool active=true,ceInflight=false;
        unsigned nbuf=4;
        uint64_t vram[4]{},linkEpoch=8;
    } p[2];
    for(unsigned h=0;h<2;++h) {
        auto& f=g.d->f[h];auto fourth=f.surf[0];
        fourth.vram=kApertureBytes+h*kScanoutSlot;
        f.SetFourth(fourth);
        p[h].vram[3]=fourth.vram;
    }

    // An idle gap, stale raster, failed link, ownership change, in-flight
    // transfer or uncertain provider must never be treated as progress.
    static_assert(!Guard::Admitted(false,0) && !Guard::Admitted(true,0));
    static_assert(!Guard::Admitted(false,1) && Guard::Admitted(true,1));
    enum Fault { None, Copy, Capture, Link, Raster, Idle, Owner, Epoch, Route,
                 Rollback, Success, Detached, Layout, Clock, Uncertain, Slot, Count };
    for(unsigned fault=0;fault<Count;++fault) {
        Guard guard{};
        unsigned checked=0;
        for(unsigned n=0;n<=5;++n) {
            Guard::Sample s{};
            s.owner=1;s.display=2;s.serial=9;s.nowUs=1000+25000*n;
            for(unsigned h=0;h<2;++h) {
                auto& f=g.d->f[h];
                f.st.frames=n;
                p[h].ceInflight=fault==Copy && h==1;
                const bool capture=fault==Capture && h==0;
                f.clientUncertain=fault==Uncertain;
                const auto saved=p[h].vram[3];
                if(fault==Slot)p[h].vram[3]=0;
                s.heads[h]=Guard::Observe(f,p[h],fault!=Link,capture);
                assert(p[h].vram[3]==(fault==Slot?0:saved));
                p[h].vram[3]=saved;
                f.clientUncertain=false;
            }
            if(fault==Raster)s.heads[0].rasterWraps=0;
            if(fault==Idle && n>2)s.nowUs+=1000000;
            if(fault==Owner && n>2)s.owner=4;
            if(fault==Epoch && n>2)s.heads[0].link++;
            if(fault==Route && n>2)s.heads[1].route++;
            if(fault==Layout && n>2)s.display++;
            if(fault==Clock && n==3)s.nowUs=0;
            if(fault==Rollback && n>2)s.serial=8;
            if(fault==Success && n==3)guard.Cancel(0);
            const bool changed=guard.Refused(0,s,[&](){++checked;return fault!=Detached;});
            assert(changed==(fault==None && n==5));
        }
        assert(guard.limited==(fault==None) && checked==(fault==None || fault==Detached));
    }
    for(unsigned h=0;h<2;++h) {
        auto& f=g.d->f[h];auto& loadv=g.c.loadvManual[h];loadv=100;
        const auto fourth=f.surf[3].vram;
        assert(f.Present(1)==0 && f.Present(3)==1);
        const auto replaced=f.st.replaced;
        assert(f.Back(0,true)<0 && f.queued==3 && f.st.replaced==replaced);
        ++loadv;assert(f.Poll()==FlipState::Armed && f.armed==3 && f.front==1);
        assert(f.Back(0,true)==2 && f.armed==3);
        ++loadv;assert(f.Poll()==FlipState::Idle && f.front==3 && f.retired==1);
        assert(f.Back(0,true)==2 && f.front==3);
        assert(f.Present(2)==0);
        ++loadv;assert(f.Poll()==FlipState::Idle && f.front==2 && f.retired==3);
        assert(f.Back(0,true)==1 && f.retired==3);
        ++loadv;assert(f.Back(0,true)==1 && f.retired==-1);
        assert(f.Present(1)==0);
        assert(f.Back(0)==3 && f.Back(0,true)<0);
        assert(f.Present(3)==1);
        assert(f.Back(0,true)<0 && f.queued==3);
        ++loadv;assert(f.Poll()==FlipState::Armed && f.armed==3);
        ++loadv;assert(f.Poll()==FlipState::Idle && f.front==3);
        ++loadv;assert(f.Back(0,true)==1);
        assert(f.Present(1)==0 && f.Present(2)==1);
        assert(f.Back(0,true)<0 && f.queued==2 && f.st.replaced==replaced);
        ++loadv;assert(f.Poll()==FlipState::Armed && f.armed==2);
        assert(f.nbuf==4 && p[h].nbuf==4 && f.surf[3].vram==fourth && p[h].vram[3]==fourth);
        ++loadv;assert(f.Poll()==FlipState::Idle);
    }
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestLateWindowUpdateKeepsFront(){
    DRig g;
    assert(g.d->Up0()&&g.d->Up1());
    g.d->f[0].SetThird(g.d->HeadZeroThird());
    g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
    g.c.manualLoadv=true;
    for(uint32_t head=0;head<2;++head){
        auto& flipper=g.d->f[head];
        auto& loadv=g.c.loadvManual[head];
        loadv=head?~uint32_t{0}-3:7;
        flipper.armObservationMode=[](){return 3u;};
        g.c.wstall.insert(flipper.chid);
        const int8_t oldFront=flipper.front;
        const int8_t target=flipper.Back();
        assert(flipper.Present(target)==0);
        assert(flipper.armObservation.probeMiss==1 && !flipper.armObservation.pollMiss);
        // Windows can consume the kick after multiple LOADVs. A change in
        // the head counter alone does not mean this window update latched.
        loadv+=3;
        assert(flipper.Poll()==FlipState::Armed&&flipper.front==oldFront);
        assert(flipper.armObservation.pollMiss==1);
        g.c.wstall.erase(flipper.chid);
        g.c.ExecuteW(flipper.chid,flipper.put);
        // A delayed compositor first observes matching ARM after the main
        // watchdog expired. The old code tears the head down in this poll.
        g.b.t+=flipper.kWatchdogUs+1;
        assert(flipper.Poll()==FlipState::Armed&&flipper.front==oldFront&&flipper.latchGraces==1);
        const int8_t next=flipper.Back();
        assert(next>=0&&next!=oldFront&&next!=target);
        assert(flipper.Poll()==FlipState::Armed&&flipper.front==oldFront);
        ++loadv;
        assert(flipper.Poll()==FlipState::Idle&&flipper.front==target);
        assert(flipper.armObservation.probeMiss==1 && flipper.armObservation.pollMiss==1);
        assert(flipper.retired==oldFront && flipper.Back()!=oldFront);
        ++loadv;
        assert(flipper.Back()==oldFront);
    }
    g.c.manualLoadv=false;
    g.d->Quiesce();
}
static void TestAgeRepair(){
    AgeRepair a;a.Reset();std::vector<brook::DamageRect> got;
    auto cp=[&](const brook::DamageRect& r){got.push_back(r);};
    const brook::DamageRect full{0,0,3840,2160};
    brook::DamageRects d[6];for(int i=1;i<6;++i)d[i].Add({i*10,i*10,i*10+5,i*10+5});
    assert(a.Apply(1,d[1],3840,2160,cp)==1&&got[0]==full);got.clear();                 // B stale: full
    assert(a.Apply(0,d[2],3840,2160,cp)==2&&got[0]==d[1].rects[0]&&got[1]==d[2].rects[0]);got.clear(); // A: frames 1..2
    assert(a.Apply(2,d[3],3840,2160,cp)==1&&got[0]==full);got.clear();                 // third stale: full
    assert(a.Apply(1,d[4],3840,2160,cp)==3&&got[0]==d[2].rects[0]&&got[2]==d[4].rects[0]);got.clear(); // B: frames 2..4
    assert(a.Apply(0,d[5],3840,2160,cp)==3&&got[0]==d[3].rects[0]&&got[2]==d[5].rects[0]);got.clear(); // A: frames 3..5
    for(int k=0;k<4;++k)(void)a.Apply(1,d[1],3840,2160,cp);got.clear();
    // The third, last written 6 frames ago, gets exactly what it missed (d4, d5, d1 merged), not a full copy.
    assert(a.Apply(2,d[1],3840,2160,cp)==3&&got[0]==d[4].rects[0]&&got[1]==d[5].rects[0]&&got[2]==d[1].rects[0]);got.clear();
    a.Stale(1);assert(a.Apply(1,d[2],3840,2160,cp)==1&&got[0]==full);got.clear();      // marked stale: full
    assert(a.Apply(0,brook::DamageRects::Full(3840,2160),3840,2160,cp)==1);got.clear();
    // The same rows damaged every frame (an animation) are copied once, not once per frame.
    brook::DamageRects rows=brook::DamageRects::Rows(0,48,3840);
    for(int k=0;k<3;++k)(void)a.Apply(int8_t(k),rows,3840,2160,cp);got.clear();
    assert(a.Apply(0,rows,3840,2160,cp)==1&&got.size()==1&&got[0]==rows.rects[0]);got.clear();
    assert(a.Apply(9,d[1],3840,2160,cp)==0);
}
// Each fake head gets multiple software presents per LOADV. Snapshot the
// scanning and pending bytes so replacing software-queued work cannot modify them.
static void TestTripleMailbox(){
    DRig g;
    assert(g.d->Up0()&&g.d->Up1());
    g.d->f[0].SetThird(g.d->HeadZeroThird());
    g.d->f[1].SetThird(g.d->HeadOneThird(g.d->f[1].surf[0]));
    g.c.manualLoadv=true;
    for(uint32_t head=0;head<2;++head){
        auto& f=g.d->f[head];
        auto& loadv=g.c.loadvManual[head];
        loadv=100;
        int image[3]={10,11,12};
        const auto old=f.front;
        const auto first=f.Back();
        assert(first>=0&&f.Present(first)==0&&f.HardwareArmed(first));
        const auto spare=f.Back();
        assert(spare>=0&&spare!=first&&spare!=old);
        assert(f.Present(spare)==1);
        for(int n=0;n<25;++n){
            const auto slot=f.Back();
            assert(slot==spare && !f.ScanoutOwns(slot) && !f.HardwareArmed(slot));
            image[slot]=20+n;
            assert(f.Present(slot)==1&&f.queued==spare);
            assert(image[old]==10 && image[first]==11);
            assert(f.Present(old)<0 && f.Present(first)<0);
        }
        assert(f.st.replaced==25);
        // A hardware-owned offset can be detected even when the software
        // slots have not been updated. Restore the fake register afterwards.
        auto& offset=g.c.R(RegArm(f.chid,c57e::SET_OFFSET0));
        const uint32_t saved=offset;
        offset=uint32_t(f.surf[spare].vram>>8);
        assert(f.HardwareArmed(spare));
        offset=saved;
        ++loadv;
        assert(f.Poll()==FlipState::Armed&&f.front==first&&f.armed==spare);
        assert(f.retired==old&&f.Back()==-1);
        assert(f.Present(old)<0&&f.Present(spare)<0&&image[old]==10);
        ++loadv;
        assert(f.Poll()==FlipState::Idle&&f.front==spare&&f.retired==first);
        assert(f.Back()==old && image[spare]==44);
        ++loadv;
        assert(f.Back()!=spare && !f.ScanoutOwns(first));
    }
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestGlassToSoftwareRepairsEverySlot(){
    constexpr int width=32,height=24;
    AgeRepair age;
    age.Reset();
    age.InvalidateAll();
    int pixels[3][width*height]{};
    int expected[width*height]{};
    for(int i=0;i<width*height;++i)expected[i]=i;
    for(int8_t slot : {int8_t(1),int8_t(0),int8_t(2)}){
        const int row=slot*4;
        for(int x=0;x<width;++x)expected[row*width+x]=999;
        const auto damage=brook::DamageRects::Rows(row,row+1,width);
        assert(age.Apply(slot,damage,width,height,[&](const brook::DamageRect& r){
            assert((r==brook::DamageRect{0,0,width,height}));
            memcpy(pixels[slot],expected,sizeof(expected));
        })==1);
        assert(!memcmp(pixels[slot],expected,sizeof(expected)));
    }
}

static void TestVblankCounter(){
    DRig g;assert(g.d->Up0());
    g.c.R(0x611800)=0x4;g.d->Tick();assert(g.d->f[0].st.vblanks==1&&g.c.R(0x611800)==0);
    g.c.R(0x611800)=0x3;g.d->Tick();assert(g.d->f[0].st.vblanks==1&&g.c.R(0x611800)==0x3); // only VBLANK is acked
    assert(g.d->Down0());
}
// Poll hint while a flip is in flight: time to the next vblank start, 1..17 ms at 60 Hz.
static void TestOptInFlipPhaseSample(){
    DRig g;
    assert(g.d->Up0());
    auto& flip = g.d->f[0];
    g.Flip(0,1);
    assert(!flip.sampleVblankPhase && !flip.flipRasterUs);
    flip.sampleVblankPhase = true;
    g.Flip(0,1);
    const auto& record = flip.flipLog[(flip.flipLogN-1)%flip.kFlipLog];
    assert(flip.flipRasterUs >= record.completeUs && flip.flipRasterUs <= g.b.t);
    assert(g.d->Down0() && g.d->Up0() && !flip.flipRasterUs);
}

static void TestMsToVblank(){
    DRig g;assert(g.d->Up0());auto f=g.d->f[0];
    f.vtotal=2222;f.vblankStart=2218;f.vblankEnd=58;                    // 3840x2160@60 as read on the RTX
    assert(f.MsToVblank(2217)==1);                                     // one line before: just after it
    assert(f.MsToVblank(2218)==17);                                    // at the start: a whole frame
    const uint32_t mid=f.MsToVblank(1109);assert(mid>=8&&mid<=10);
    for(uint32_t v=0;v<f.vtotal;v+=37){const uint32_t ms=f.MsToVblank(v);assert(ms>=1&&ms<=17);}
    assert(f.MsToVblank(2222)==1&&f.MsToVblank(5,0)==1);               // out of range / no frame time
    f.vblankStart=0;assert(f.MsToVblank(2159)==1);                     // unknown start: active height
    f.vtotal=0;assert(f.MsToVblank(100)==1);
    assert(g.d->Down0());
}
// Vblank-driven wake (D3): time to the frame wrap, where the LOADV of an armed flip lands,
// from the head's own frame period (htotal*vtotal/pclk from ARM).
static void TestUsToWrap(){
    DRig g;assert(g.d->Up0());auto f=g.d->f[0];
    f.vtotal=2222;f.frameUs=16667;
    assert(f.UsToWrap(0)==16667&&f.UsToWrap(2221)==7&&f.UsToWrap(2222)==0&&f.UsToWrap(9999)==0);
    const uint32_t mid=f.UsToWrap(1111);assert(mid>=8330&&mid<=8340);
    for(uint32_t v=1;v<f.vtotal;++v)assert(f.UsToWrap(v)<f.UsToWrap(v-1));   // strictly falling to the wrap
    f.vtotal=0;assert(f.UsToWrap(5)==0);
    // Init derives the period: 4000x2222 at 533.28 MHz = 16667 us; a bogus clock keeps 60 Hz.
    auto& c=g.c;c.R(RegArm(kChidCore,c57d::HeadRasterSize(1)))=(2222u<<16)|4000u;c.R(RegArm(kChidCore,c57d::HeadPixelClock(1)))=533280000u;
    NvWindowFlipper<decltype(g.b)> h;h.Init(&g.b,2,1,0x0ff10000,0,Surface{},Surface{},0);
    assert(h.vtotal==2222&&h.frameUs>=16660&&h.frameUs<=16670);
    c.R(RegArm(kChidCore,c57d::HeadPixelClock(1)))=1000u;h.Init(&g.b,2,1,0x0ff10000,0,Surface{},Surface{},0);assert(h.frameUs==16667);
    assert(g.d->Down0());
}
// Head 1's third buffer sits after head 0's third and below instmem; none overlap.
static void TestHeadOneThird(){
    DRig g;assert(g.d->Up0()&&g.d->Up1());
    const Surface t0=g.d->HeadZeroThird(),t1=g.d->HeadOneThird(g.d->f[1].surf[0]);
    assert(t0.vram==0x8800000&&t1.vram==0xaa00000&&t1.pitch==g.d->f[1].surf[0].pitch);
    const uint64_t bytes=uint64_t(t1.pitch)*t1.height;
    const uint64_t starts[6]={g.d->f[0].surf[0].vram,g.d->f[0].surf[1].vram,g.d->f[1].surf[0].vram,g.d->f[1].surf[1].vram,t0.vram,t1.vram};
    for(int i=0;i<6;++i)for(int j=i+1;j<6;++j)assert(starts[i]+bytes<=starts[j]||starts[j]+bytes<=starts[i]);
    assert(t1.vram+bytes<=g.d->r0->cfg.instVram);
    g.d->f[1].SetThird(t1);assert(g.d->f[1].nbuf==3);
    g.d->Quiesce();
}
// Down1 with a frame queued behind an armed one (the desktop's mailbox): the queued flip
// lands while the teardown waits, so the hide must target the offset ARM shows after it
// (live aabe56ba: the hide timed out and the head-1 abort list ran).
static void TestDown1WithQueuedFrame(){
    DRig g;assert(g.d->Up0()&&g.d->Up1());auto& f=g.d->f[1];
    f.SetThird(g.d->HeadOneThird(f.surf[0]));
    const uint32_t ch=ChidWndw(2);
    g.c.wstall.insert(ch);
    int8_t b1=f.Back();assert(f.Present(b1)==0);
    int8_t b2=f.Back();assert(f.Present(b2)==1&&f.queued==b2);
    g.c.wstall.erase(ch);g.c.ExecuteW(ch,f.put);
    assert(g.d->Down1());
    assert(g.d->out[1]==OutState::Off&&g.d->failures[1]==0&&f.fail==FlipFail::None);
    assert(g.d->Down0());
}
// D3: only pixels that differ from the shadow are reported (and recorded in it).
static void TestShadowDiff(){
    const uint32_t W=64,H=32;std::vector<uint32_t> src(W*H,7),sh(W*H,7);
    brook::DamageRects out;
    assert(ShadowDiff(src.data(),W,sh.data(),W,W,H,brook::DamageRect{0,0,64,32},out)==W*H&&out.empty());   // redrawn, same pixels
    src[5*W+9]=1;src[7*W+30]=2;
    assert(ShadowDiff(src.data(),W,sh.data(),W,W,H,brook::DamageRect{0,0,64,32},out)==W*H);
    assert(out.count==1&&out.rects[0]==(brook::DamageRect{9,5,31,8})&&sh[5*W+9]==1&&sh[7*W+30]==2);
    out=brook::DamageRects{};
    assert(ShadowDiff(src.data(),W,sh.data(),W,W,H,brook::DamageRect{0,0,64,32},out)&&out.empty());     // now recorded
    src[0]=3;src[W*H-1]=4;                                                  // the very first and last pixel
    assert(ShadowDiff(src.data(),W,sh.data(),W,W,H,brook::DamageRect{-5,-5,99,99},out)==W*H);           // clipped to the head
    assert(out.count==1&&out.rects[0]==(brook::DamageRect{0,0,64,32}));
    out=brook::DamageRects{};src[3*W+2]=9;
    assert(ShadowDiff(src.data(),W,sh.data(),W,W,H,brook::DamageRect{10,0,20,32},out)==10*32&&out.empty()); // outside the rect: not looked at
    // Overflowing damage merges locally: two clusters stay apart.
    brook::DamageRects d;for(int i=0;i<20;++i)d.Add({i*2,0,i*2+1,1});d.Add({5000,0,5001,1});
    assert(d.count<=brook::DamageRects::Max);bool far=false;for(uint32_t i=0;i<d.count;++i)far|=d.rects[i].x0==5000;assert(far);
}

// Zero-copy step 2 (nv_disp_hole.h): a direct window's hole is filled from its layer on every
// flip and kept out of the shadow diff; when it moves or goes away its old rectangle is a
// foreign region (BO pixels in the buffers, a stale shadow) that must be rewritten in every
// buffer. Model of the CE presenter (shadow -> target copies, then the layer copy) over three
// buffers with AgeRepair; the buffer flipped must always equal the composed frame.
static void TestSubtractRect(){
    brook::DamageRect out[4];
    const brook::DamageRect r{0,0,10,10};
    assert(SubtractRect(r,{20,20,30,30},out)==1&&out[0]==r);                    // apart
    assert(SubtractRect(r,{0,0,10,10},out)==0);                                 // covered
    assert(SubtractRect(r,{2,3,5,7},out)==4);                                   // inside: 4 bands
    assert(out[0]==(brook::DamageRect{0,0,10,3})&&out[1]==(brook::DamageRect{0,7,10,10})&&
           out[2]==(brook::DamageRect{0,3,2,7})&&out[3]==(brook::DamageRect{5,3,10,7}));
    assert(SubtractRect(r,{5,-5,20,20},out)==1&&out[0]==(brook::DamageRect{0,0,5,10}));   // right part
    uint64_t area=0;for(uint32_t i=0;i<SubtractRect(r,{2,3,5,7},out);++i)area+=brook::DamageRects::Area(out[i]);
    assert(area==100-12);
}
struct HoleSim{
    static constexpr uint32_t W=64,H=48;
    std::vector<uint32_t> src=std::vector<uint32_t>(W*H),shadow=std::vector<uint32_t>(W*H),bo,buf[3];
    bool shadowValid=false;int8_t front=0;AgeRepair age;brook::DamageRects pending;brook::DamageRect hole{};
    uint32_t seed=1;uint64_t layerCopies=0,repairs=0,compared=0;
    uint32_t Rnd(){seed=seed*1103515245u+12345u;return (seed>>8)|0xff000000u;}
    HoleSim(){for(auto& b:buf){b.resize(W*H);for(auto& v:b)v=Rnd();}age.Reset();age.Stale(0);}
    void Fill(const brook::DamageRect& r){for(int32_t y=r.y0;y<r.y1;++y)for(int32_t x=r.x0;x<r.x1;++x)src[y*W+x]=Rnd();}
    void NewLayer(){bo.resize(W*H);for(auto& v:bo)v=Rnd()&0x00ffffffu;}       // XRGB: undefined X byte
    // One compositor frame: damage (output-local) and the requested hole.
    bool Present(const brook::DamageRects& damage,const brook::DamageRect& want,bool layerAvailable=true,uint32_t layerHeight=H){
        brook::DamageRects changed;
        if(!shadowValid){shadow=src;changed=brook::DamageRects::Full(W,H);shadowValid=true;hole=want;}
        else{
            if(!(want==hole)){if(RepairHole(src.data(),W,shadow.data(),W,W,H,hole,brook::DamageRect{},changed))++repairs;hole=want;}
            for(uint32_t i=0;i<damage.count;++i)compared+=HoleDiff(src.data(),W,shadow.data(),W,W,H,damage.rects[i],hole,changed);
        }
        pending.AddAll(changed);
        if(!hole.empty()&&(!layerAvailable||!LayerFillsHole(hole,W,layerHeight,W*4)))return false;
        const int8_t bb=int8_t((front+1)%3);
        auto& d=buf[bb];
        (void)age.Apply(bb,pending,W,H,[&](const brook::DamageRect& r){ForEachOutside(r,hole,[&](const brook::DamageRect& q){
            for(int32_t y=q.y0;y<q.y1;++y)for(int32_t x=q.x0;x<q.x1;++x)d[y*W+x]=shadow[y*W+x];});});
        if(!hole.empty()){CopyLayerRect(d.data(),W,hole,bo.data()+hole.y0*W+hole.x0,W);++layerCopies;}
        pending=brook::DamageRects{};front=bb;
        return true;
    }
    // What the head must show: the composed frame with the hole from the layer.
    bool Shows(const std::vector<uint32_t>& b) const{
        for(uint32_t y=0;y<H;++y)for(uint32_t x=0;x<W;++x){
            const bool in=!hole.empty()&&int32_t(x)>=hole.x0&&int32_t(x)<hole.x1&&int32_t(y)>=hole.y0&&int32_t(y)<hole.y1;
            const uint32_t want=in?(bo[y*W+x]|0xff000000u):src[y*W+x];
            if(b[y*W+x]!=want)return false;}
        return true;}
};
static void TestHolePresent(){
    HoleSim s;s.NewLayer();
    const brook::DamageRect none{},h1{8,8,40,32},h2{20,12,52,36},bar{0,44,64,48};
    auto dmg=[](std::initializer_list<brook::DamageRect> l){brook::DamageRects d;for(auto& r:l)d.Add(r);return d;};
    for(auto& v:s.src)v=s.Rnd();
    s.Present(brook::DamageRects::Full(64,48),none);assert(s.Shows(s.buf[s.front]));
    for(int i=0;i<3;++i){s.Fill(bar);s.Present(dmg({bar}),none);assert(s.Shows(s.buf[s.front]));}
    // Direct at h1: the back buffer holds garbage there (the compositor draws nothing) and the
    // window's damage is marked every frame; the taskbar keeps changing outside the hole.
    const std::vector<uint32_t> before=s.src;
    for(int i=0;i<6;++i){s.NewLayer();s.Fill(h1);s.Fill(bar);s.Present(dmg({h1,bar}),h1);assert(s.Shows(s.buf[s.front]));}
    assert(s.layerCopies==6);
    // A damage rect straddling the hole (garbage inside, real change outside).
    {const brook::DamageRect straddle{4,4,44,12};s.Fill(straddle);s.NewLayer();s.Present(dmg({straddle}),h1);assert(s.Shows(s.buf[s.front]));}
    // Move to h2 (overlapping h1): the scene redraws the old position (wallpaper) and the new one.
    s.Fill(h1);s.Fill(h2);s.NewLayer();s.Present(dmg({h1,h2}),h2);assert(s.Shows(s.buf[s.front])&&s.repairs==1);
    for(int i=0;i<3;++i){s.NewLayer();s.Fill(h2);s.Present(dmg({h2}),h2);assert(s.Shows(s.buf[s.front]));}
    // Leave direct, and the foreign case: the composed window content equals what the stale
    // shadow holds there (pre-direct pixels), so a plain shadow diff would find nothing to copy
    // and leave the BO's pixels in every buffer.
    for(int32_t y=h2.y0;y<h2.y1;++y)for(int32_t x=h2.x0;x<h2.x1;++x)s.src[y*64+x]=s.shadow[y*64+x];
    s.Present(dmg({h2}),none);assert(s.Shows(s.buf[s.front])&&s.repairs==2);
    // No stale pixels in any buffer once each has been flipped again (no new damage at all).
    for(int i=0;i<3;++i){s.Present(brook::DamageRects{},none);assert(s.Shows(s.buf[s.front]));}
    for(auto& b:s.buf)assert(s.Shows(b));
    // A client disappears or shrinks between selection and copy. Keep the
    // last front and age history until composition restores the old hole.
    s.NewLayer();s.Fill(h1);assert(s.Present(dmg({h1}),h1));
    const int8_t front=s.front;const auto frame=s.buf[front];
    s.Fill(bar);
    assert(!s.Present(dmg({bar}),h1,false)&&s.front==front&&s.buf[front]==frame);
    assert(!s.Present(brook::DamageRects{},h1,true,16)&&s.front==front&&s.buf[front]==frame);
    s.Fill(h1);
    for(int i=0;i<3;++i){
        assert(s.Present(brook::DamageRects{},none));
        assert(s.Shows(s.buf[s.front]));
    }
    for(const auto& b:s.buf)assert(s.Shows(b));
    // Without the repair the foreign case is wrong: replay with RepairHole skipped.
    {HoleSim t;t.NewLayer();for(auto& v:t.src)v=t.Rnd();t.Present(brook::DamageRects::Full(64,48),none);
     t.Fill(h1);t.Present(dmg({h1}),h1);
     for(int32_t y=h1.y0;y<h1.y1;++y)for(int32_t x=h1.x0;x<h1.x1;++x)t.src[y*64+x]=t.shadow[y*64+x];
     t.hole=none;   // forget the hole without repairing it
     t.Present(dmg({h1}),none);
     for(int i=0;i<2;++i)t.Present(brook::DamageRects{},none);
     bool allOk=true;for(auto& b:t.buf)allOk&=t.Shows(b);assert(!allOk);}   // the BO's frame lingers
    (void)before;
}
static void TestGlassDamageFrames(){
    using namespace brook;
    const OutputRect left{0,0,3840,2160},right{3840,0,3840,2160};
    const DamageRect full=NvGlassDamageFrames::Full(left);
    NvGlassDamageFrames age{};
    const NvGlassDamageUpdate first{10,80,1,0,{0,0,7680,2160}};
    assert(age.Changed(first,left)==full);
    assert(age.Repair(first,left,1,full)==full);
    age.Commit(first,1,full);

    const NvGlassDamageUpdate otherHead{10,80,2,1,{3840,10,3880,30}};
    assert(age.Continuous(otherHead));
    assert(age.Changed(otherHead,left).empty());
    assert((age.Changed(otherHead,right)==DamageRect{0,10,40,30}));
    age.Commit(otherHead,-1,{});
    const NvGlassDamageUpdate both{10,80,3,2,{3800,12,3856,20}};
    const DamageRect leftChange{3800,12,3840,20};
    assert(age.Changed(both,left)==leftChange);
    assert(age.Repair(both,left,2,leftChange)==full); // a slot's first use
    age.Commit(both,2,leftChange);

    const NvGlassDamageUpdate next{10,80,4,3,{100,100,122,121}};
    const DamageRect current{100,100,122,121};
    assert((age.Repair(next,left,1,current)==DamageRect{100,12,3840,121}));
    // Moving through copy/flip planning alone leaves previous ages intact.
    assert(age.serial==3 && (age.slots[1].missing==leftChange));
    age.Commit(next,1,current);
    assert(age.serial==4 && age.SameStream(next));
    assert(age.Accepted(10,80,4));
    assert(!age.Accepted(10,80,3) && !age.Accepted(10,80,5));
    assert(!age.Accepted(11,80,4) && !age.Accepted(10,81,4));

    const NvGlassDamageUpdate skipped{10,80,6,5,{10,20,11,21}};
    assert(age.Changed(skipped,left)==full);
    assert(age.Repair(skipped,left,1,current)==full);
    age.Commit(skipped,2,full);
    assert(!age.slots[1].valid && age.slots[2].valid);
    const NvGlassDamageUpdate restarted{11,80,1,0,{0,0,7680,2160}};
    assert(!age.SameStream(restarted) && age.Changed(restarted,left)==full);
    auto changedLayout=skipped;
    ++changedLayout.display;
    assert(!age.SameStream(changedLayout));
    age.Reset();
    assert(!age.SameStream(skipped) && age.Changed(skipped,left)==full);
}

// int30e-switch2: panel meters on head 0 and Mission Control on head 1. One
// desktop-wide bounding box covered both 4K heads (~33 MB CE per frame); per-head
// rectangles keep each copy to its own change and leave an idle head alone.
static void TestGlassPerHeadDamage(){
    using namespace brook;
    const OutputRect left{0,0,3840,2160},right{3840,0,3840,2160};
    const BrookGpuNvRect meters{3600,2100,200,40},mission{3900,80,600,400};
    const BrookGpuNvRect wire[2]={meters,mission};
    NvGlassDamageUpdate update{};
    update.owner=10;update.display=80;update.serial=2;update.base=1;
    assert(NvGlassDamageFromRects(wire,2,7680,2160,update) && update.extra==1);
    NvGlassDamageFrames h0{},h1{};
    const NvGlassDamageUpdate previous{10,80,1,0,{0,0,7680,2160}};
    h0.Commit(previous,1,h0.Changed(previous,left));
    h1.Commit(previous,1,h1.Changed(previous,right));
    const DamageRect c0=h0.Changed(update,left),c1=h1.Changed(update,right);
    assert((c0==DamageRect{3600,2100,3800,2140}));
    assert((c1==DamageRect{60,80,660,480}));
    // The old single box spanned both heads.
    const NvGlassDamageUpdate box{10,80,2,1,{3600,80,4500,2140}};
    const DamageRect b0=h0.Changed(box,left),b1=h1.Changed(box,right);
    const auto area=[](const DamageRect& r){return uint64_t(r.x1-r.x0)*uint64_t(r.y1-r.y0);};
    assert(5*(area(c0)+area(c1))<area(b0)+area(b1));
    // Only head 0 changes: head 1 copies nothing.
    const BrookGpuNvRect only[1]={meters};
    NvGlassDamageUpdate quiet{};
    quiet.owner=10;quiet.display=80;quiet.serial=2;quiet.base=1;
    assert(NvGlassDamageFromRects(only,1,7680,2160,quiet) && quiet.extra==0);
    assert(h1.Changed(quiet,right).empty() && !h0.Changed(quiet,left).empty());
    // A rectangle crossing the seam reaches both heads, clipped.
    const BrookGpuNvRect seam[2]={{3830,0,20,20},{100,100,10,10}};
    NvGlassDamageUpdate crossing{};
    crossing.owner=10;crossing.display=80;crossing.serial=2;crossing.base=1;
    assert(NvGlassDamageFromRects(seam,2,7680,2160,crossing));
    assert((h0.Changed(crossing,left)==DamageRect{100,0,3840,110}));
    assert((h1.Changed(crossing,right)==DamageRect{0,0,10,20}));
    // A missed frame still repairs the whole head; ages accumulate per head.
    NvGlassDamageUpdate gap=update;gap.base=0;
    assert(h0.Changed(gap,left)==NvGlassDamageFrames::Full(left));
    h0.Commit(update,2,c0);
    assert(h0.slots[1].valid && (h0.slots[1].missing==c0));
    // Wire validation.
    NvGlassDamageUpdate bad{};
    const BrookGpuNvRect empty[1]={{0,0,0,10}},outside[1]={{7600,0,100,10}};
    const BrookGpuNvRect five[5]={meters,meters,meters,meters,meters};
    assert(!NvGlassDamageFromRects(empty,1,7680,2160,bad));
    assert(!NvGlassDamageFromRects(outside,1,7680,2160,bad));
    assert(!NvGlassDamageFromRects(wire,0,7680,2160,bad));
    assert(!NvGlassDamageFromRects(five,5,7680,2160,bad));
    assert(NvGlassDamageFromRects(five,4,7680,2160,bad) && bad.extra==3);
}

// int30h model check of per-head regional rects with the extra Glass scanout
// slot: each head rotates its CE destination through slots 1..2 (or 1..3 with
// nv-glass-extra-scanout), sometimes skips a head (no damage), takes the
// renderer's full-frame fallback (a regional present covering the desktop) and
// loses a frame (serial gap). After every frame, every slot the head wrote
// must equal the desktop wherever that slot is the one being scanned out.
static void TestGlassPerHeadDamageExtraSlots(bool extra){
    using namespace brook;
    constexpr uint32_t HW=48,HH=24,W=2*HW;
    const OutputRect heads[2]={{0,0,HW,HH},{int32_t(HW),0,HW,HH}};
    static uint32_t desktop[HH][W];
    static uint32_t slot[2][NvGlassDamageFrames::Slots][HH][HW];
    NvGlassDamageFrames frames[2]{};
    memset(desktop,0,sizeof(desktop));memset(slot,0xff,sizeof(slot));
    uint32_t rng=0x2dec2026u;
    auto rnd=[&](uint32_t n){rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;return n?rng%n:0;};
    const uint32_t lastSlot=extra?3:2;
    int8_t front[2]={0,0};
    uint64_t serial=0,acked=0;
    unsigned unchanged=0,used3=0,fallbacks=0;
    for(uint32_t n=1;n<=600;++n){
        // Damage: up to two rectangles per head, or a full-frame fallback.
        BrookGpuNvRect wire[BROOK_GPU_NV_REGIONAL_MAX_RECTS]{};uint32_t count=0;
        const bool fallback=rnd(10)==0;
        if(fallback){wire[0]={0,0,W,HH};count=1;++fallbacks;}
        else for(uint32_t h=0;h<2;++h){
            if(rnd(3)==0)continue; // this head is idle
            const uint32_t x=rnd(HW-4),y=rnd(HH-4),w=1+rnd(HW-x),hgt=1+rnd(HH-y);
            wire[count++]={h*HW+x,y,w,hgt};
        }
        if(!count){wire[0]={0,0,1,1};count=1;}
        for(uint32_t i=0;i<count;++i)
            for(uint32_t y=wire[i].y;y<wire[i].y+wire[i].height;++y)
                for(uint32_t x=wire[i].x;x<wire[i].x+wire[i].width;++x)desktop[y][x]=n;
        NvGlassDamageUpdate u{};
        u.owner=7;u.display=3;u.serial=++serial;u.base=acked;
        if(rnd(50)==0)u.base=acked?acked-1:0; // a lost frame: the next one repairs fully
        assert(NvGlassDamageFromRects(wire,count,W,HH,u));
        for(uint32_t h=0;h<2;++h){
            auto& age=frames[h];
            const DamageRect change=age.Changed(u,heads[h]);
            if(change.empty()){age.Commit(u,-1,change);++unchanged;continue;}
            int8_t bb;do bb=int8_t(1+rnd(lastSlot));while(bb==front[h]);
            used3+=bb==3;
            const DamageRect copy=age.Repair(u,heads[h],uint32_t(bb),change);
            for(int32_t y=copy.y0;y<copy.y1;++y)
                for(int32_t x=copy.x0;x<copy.x1;++x)slot[h][bb][y][x]=desktop[y][heads[h].x+x];
            age.Commit(u,bb,change);
            front[h]=bb;
        }
        acked=u.serial;
        for(uint32_t h=0;h<2;++h)if(front[h])
            for(uint32_t y=0;y<HH;++y)for(uint32_t x=0;x<HW;++x)
                assert(slot[h][front[h]][y][x]==desktop[y][heads[h].x+x]);
    }
    assert(unchanged && fallbacks && (extra?used3>0:used3==0));
}

static void TestGlassRegionalAcknowledgement(){
    using namespace brook;
    const OutputRect left{0,0,3840,2160},right{3840,0,3840,2160};
    const NvGlassDamageUpdate previous{10,80,1,0,{0,0,7680,2160}};
    const NvGlassDamageUpdate update{10,80,2,1,{3830,0,3850,20}};
    NvGlassDamageFrames first{},second{};
    first.Commit(previous,1,first.Changed(previous,left));
    second.Commit(previous,1,second.Changed(previous,right));

    // Both leases are still live, but a busy second ring has only accepted
    // the previous frame. Retrying this serial doesn't age the first ring.
    first.Commit(update,2,first.Changed(update,left));
    assert(first.Accepted(10,80,2) && !second.Accepted(10,80,2));
    assert(!NvGlassRegionalFrameComplete(3,1,3));
    assert(second.Continuous(update));
    assert((second.Changed(update,right)==DamageRect{0,0,10,20}));
    second.Commit(update,2,second.Changed(update,right));
    assert(first.Accepted(10,80,2) && second.Accepted(10,80,2));
    assert(NvGlassRegionalFrameComplete(3,3,3));
    assert(!NvGlassRegionalFrameComplete(3,3,1));
    assert(NvGlassRegionalFrameComplete(1,1,1));
    assert(!NvGlassRegionalFrameComplete(0,0,0));
}

static void TestGlassLayoutAndLease(){
    using namespace brook;
    NvGlassCrop a,b;
    constexpr uint32_t pitch=7680*4;
    assert(NvGlassFrameCrop(7680,2160,pitch,{0,0,3840,2160},a));
    assert(NvGlassFrameCrop(7680,2160,pitch,{3840,0,3840,2160},b));
    assert(a.offset==0 && b.offset==3840*4 && a.end==uint64_t(pitch)*2160-3840*4);
    assert(b.end==uint64_t(pitch)*2160);
    assert(!NvGlassFrameCrop(7680,2160,pitch,{3840,0,3841,2160},b));
    assert(!NvGlassFrameCrop(7680,2160,pitch,{0,-1,3840,2160},b));
    assert(!NvGlassFrameCrop(7680,2160,pitch-4,{3840,0,3840,2160},b));
    assert(!NvGlassFrameCrop(8192,4320,8192*4,{0,0,3840,2160},b));

    NvGlassLeases leases;
    assert(!leases.Reset(10));
    assert(leases.heads[0].Acquire(1,100,500));
    assert(leases.heads[1].Acquire(1,160,500));
    assert(leases.ActiveMask(10,599)==3 && leases.ActiveMask(10,599,2)==0);
    assert(leases.ActiveMask(10,600)==2 && !leases.heads[1].CanAcquire(2,600));
    assert(leases.Expire(600));
    assert(!leases.Release(2) && leases.ActiveMask(10,650)==2);
    assert(leases.ActiveMask(11,650)==0 && leases.Reset(11));
    assert(leases.heads[0].Acquire(1,700,500));
    assert(leases.Release(1) && leases.ActiveMask(11,700)==0);

    assert(!leases.KeepOnRetry(0,1,1000));  // retry alone cannot grant a lease
    assert(leases.Presented(0,1,1000)&&leases.Presented(1,1,1000));
    assert(!leases.KeepOnRetry(0,2,1300));
    for(uint64_t now=1300;now<=2500;now+=300) {
        assert(leases.KeepOnRetry(0,1,now));
        assert(leases.ActiveMask(11,now,1)==(now<1500?3u:1u));
    }
    assert(leases.heads[0].deadline==3000&&!leases.KeepOnRetry(0,1,2800));
    assert(!leases.KeepOnRetry(0,1,3000)&&leases.Expire(3000));
    assert(leases.Presented(1,1,3050)&&leases.Reset(12));
    assert(!leases.KeepOnRetry(1,1,3060));
}
static void TestCaptureTimeoutDoesNotInterruptPresent(){
    using namespace brook;
    static unsigned captureKicks;
    static int captureWait;
    static unsigned presentKicks;
    const NvCeOps presentation{
        [](const NvCeJob&, uint64_t*, uint32_t* ticket) { *ticket = ++presentKicks; return 1; },
        [](uint32_t, uint32_t) { return 1; }
    };
    const NvCeOps capture{
        [](const NvCeJob&, uint64_t*, uint32_t* ticket) { *ticket = ++captureKicks; return 1; },
        [](uint32_t ticket, uint32_t) { assert(ticket == captureKicks); return captureWait; }
    };
    NvCeReadback readback;
    readback.SetOps(&capture);
    NvCeJob job{};
    uint64_t bytes = 0;
    uint32_t ticket = 0;
    assert(readback.Copy(job, &bytes, 20000) == 0 && captureKicks == 1 && readback.pending == 1);
    assert(readback.Copy(job, &bytes, 20000) == 0 && captureKicks == 1);
    assert(presentation.kick(job, &bytes, &ticket) == 1 && presentation.wait(ticket, 0) == 1);
    captureWait = 1;
    assert(readback.Copy(job, &bytes, 20000) == 1 && captureKicks == 2 && !readback.pending);
    captureWait = -1;
    assert(readback.Copy(job, &bytes, 20000) == -1 && captureKicks == 3 && !readback.Available());
    assert(presentation.kick(job, &bytes, &ticket) == 1 && presentation.wait(ticket, 0) == 1);
    assert(readback.Copy(job, &bytes, 20000) == 0 && captureKicks == 3 && presentKicks == 2);
    NvCeReadback detached;
    detached.SetOps(&capture);
    captureWait = 0;
    assert(detached.Copy(job, &bytes, 20000) == 0 && detached.pending);
    detached.SetOps(nullptr);
    detached.SetOps(&capture);
    assert(!detached.Available() && captureKicks == 4);
}
static void TestCachedStatus() {
    // No backend methods exist on this type, so status cannot perform MMIO, tick, or send.
    struct NoDevice {};
    NvDisplayDriver<NoDevice> d;
    d.out[0]=OutState::Live;d.f[0].st.completes=9;d.invariantFails=4;
    uint32_t rows=0;
    d.FormatStatus([&](const char* row){
        if(rows==0)assert(!strcmp(row,R"({"nv_driver_status":1,"outputs":2,"invariant_fails":4,"cached":1,"valid":1,"snapshot_ms":15,"live_heads":1})" "\n"));
        if(rows==1)assert(strstr(row,R"("completes":9)"));
        ++rows;
    },true,15);
    assert(rows==kDriverStatusRows);
    rows=0;
    d.out[0]=OutState::Off;
    d.FormatStatus([&](const char* row){
        assert(!strcmp(row,R"({"nv_driver_status":1,"cached":1,"valid":0,"snapshot_ms":16,"live_heads":0})" "\n"));
        ++rows;
    },true,16,false);
    assert(rows==1);

    assert(ParseDriverStatusRequest("driver status")==DriverStatusRequest::Cached);
    assert(ParseDriverStatusRequest("driver  status ")==DriverStatusRequest::Cached);
    assert(ParseDriverStatusRequest("driver status live")==DriverStatusRequest::Live);
    assert(ParseDriverStatusRequest("driver status fresh")==DriverStatusRequest::Invalid);
    assert(ParseDriverStatusRequest("driver status lively")==DriverStatusRequest::Invalid);
    assert(ParseDriverStatusRequest("driver desktop stats")==DriverStatusRequest::Other);
}
static void TestGlassPolicyTransaction() {
    using namespace brook::nvdisp;
    const GlassPolicyEpoch first{11,12}, otherOwner{29,12}, otherDisplay{11,13};
    GlassPolicyTransaction state;
    assert(!state.Start(first,GlassPolicyBlur,true,3,99)); // no matched renderer
    state.Register(first,0);
    assert(state.Start(first,GlassPolicyBlur,true,3,100));
    const uint64_t change=state.revision;
    assert(state.Current(first,change,GlassPolicyBlur));
    assert(!state.Current(otherOwner,change,GlassPolicyBlur));
    assert(!state.Current(otherDisplay,change,GlassPolicyBlur));
    assert(!state.Current(first,change+1,GlassPolicyBlur));
    assert(!state.ReportLatch(first,change,true));
    state.Refresh(first,3,1,101);
    assert(state.phase==GlassPolicyPhase::Pending); // old head 1 still on screen
    state.Refresh(first,3,3,102);
    assert(state.phase==GlassPolicyPhase::Observed);
    assert(!state.Start(first,GlassPolicyLatch,true,3,103)); // observed commit remains exclusive

    assert(state.BeginRestore(104)); // owner aborts or durable commit refused
    assert(state.phase==GlassPolicyPhase::Reverting && state.revision!=change && !state.values);
    const uint64_t restore=state.revision;
    assert(!state.Current(first,change,GlassPolicyBlur));
    assert(state.Current(first,restore,GlassPolicyBlur));
    state.Refresh(first,1,1,105);
    assert(state.phase==GlassPolicyPhase::Failed && !state.values); // head lost during restore
    state.Refresh(otherDisplay,3,3,106);
    assert(state.phase==GlassPolicyPhase::Failed && state.overrides==0);
    state.Register(otherOwner,0);
    assert(state.Start(otherOwner,GlassPolicyLatch,true,3,107));
    assert(!state.ReportLatch(first,state.revision,true));
    assert(!state.ReportLatch(otherOwner,state.revision-1,true));
    assert(!state.ReportLatch(otherOwner,state.revision,false));
    assert(state.ReportLatch(otherOwner,state.revision,true));
    assert(state.BeginRestore(108));
    assert(state.ReportLatch(otherOwner,state.revision,false));
    assert(state.phase==GlassPolicyPhase::Restored);
    assert(state.Start(otherOwner,GlassPolicyBlur,true,3,109));
    state.Refresh(otherOwner,3,3,109+state.kTimeoutMs);
    assert(state.phase==GlassPolicyPhase::Reverting); // late LOADV cannot prove success
    state.Refresh(otherOwner,3,0,109+2*state.kTimeoutMs);
    assert(state.phase==GlassPolicyPhase::Failed);
}

static void TestGlassPolicyDurableCutoff() {
    using namespace brook::nvdisp;
    const GlassPolicyEpoch epoch{11,12}, replacement{14,12};
    GlassPolicyTransaction state;
    state.Register(epoch,0);
    assert(state.Start(epoch,GlassPolicyBlur,true,3,100) && state.Reserve());
    auto token=state.revision;
    state.Refresh(epoch,3,1,101);
    assert(!state.Seal(token,epoch,3,1));
    state.Refresh(epoch,3,3,102);
    assert(!state.Seal(token,epoch,3,1));
    assert(!state.Seal(token,replacement,3,3));
    assert(!state.Seal(token+1,epoch,3,3));
    assert(state.Seal(token,epoch,3,3));
    assert(!state.Seal(token,epoch,3,3) && !state.BeginRestore(103));
    state.Refresh(epoch,1,1,104);
    assert(state.phase==GlassPolicyPhase::Failed && state.values==GlassPolicyBlur);
    assert(state.reserved==token && state.revision==token); // no automatic rollback after publication cutoff
    state.Register(replacement,0);
    assert(!state.Start(replacement,GlassPolicyLatch,true,3,105)); // old journal result unresolved
    assert(!state.Finish(token,true,106)); // durable kept but current display proof was lost
    assert(state.Start(replacement,GlassPolicyLatch,true,3,107) && state.Reserve());
    token=state.revision;
    assert(state.ReportLatch(replacement,token,true) && state.Seal(token,replacement,3,0));
    assert(!state.Finish(token+1,false,108));
    assert(state.Finish(token,false,108)); // definitely unpublished branch requests a fresh restore
    assert(state.phase==GlassPolicyPhase::Reverting && state.revision==token+1);
    assert(!state.ReportLatch(replacement,token,false));
    assert(state.ReportLatch(replacement,token+1,false));
    assert(state.phase==GlassPolicyPhase::Restored && !state.values);
    assert(state.Start(replacement,GlassPolicyLatch,true,3,109) && state.Reserve());
    token=state.revision;
    assert(state.ReportLatch(replacement,token,true) && state.Seal(token,replacement,3,0));
    assert(state.Finish(token,true,110) && state.settled);
    assert(state.Start(replacement,GlassPolicyBlur,true,3,111)); // settled keep releases the next request
}

static void TestGlassPolicyTwoHeadLoadv() {
    using namespace brook::nvdisp;
    DRig g;
    assert(g.d->Up0()&&g.d->Up1());
    g.c.manualLoadv=true;
    auto& left=g.d->f[0];
    auto& right=g.d->f[1];
    GlassPolicyTransaction state;
    const GlassPolicyEpoch owner{17,19};
    constexpr uint64_t material=41;
    state.Register(owner,0);
    assert(state.Start(owner,GlassPolicyBlur,true,3,100) && state.Reserve());
    const uint64_t tag=state.revision;
    const auto front=[&](uint64_t revision) {
        return (left.PolicyOnFront(revision,material)?1u:0u)|(right.PolicyOnFront(revision,material)?2u:0u);
    };
    const auto load=[&](unsigned head){
        ++g.c.loadvManual[head];
        g.d->f[head].Poll();
    };
    assert(left.Present(left.Back(),tag,material)==0);
    assert(right.Present(right.Back(),tag,material)==0);
    assert(!front(tag)); // Neither successful arm counts as presentation.
    load(0);
    assert(front(tag)==1);
    state.Refresh(owner,3,front(tag),101,material);
    assert(state.phase==GlassPolicyPhase::Pending);
    load(1);
    assert(front(tag)==3);
    state.Refresh(owner,3,front(tag),102,material);
    assert(state.phase==GlassPolicyPhase::Observed);
    assert(state.FullFrame(owner,tag,3,material,true));
    assert(!state.FullFrame({17,20},tag,3,material,true)); // Replaced display
    assert(!state.FullFrame({18,19},tag,3,material,true)); // Replaced owner
    assert(!state.FullFrame(owner,tag,1,material,true)); // Different head coverage
    assert(!state.FullFrame(owner,tag,3,material+1,true)); // New lease or capability
    assert(!state.FullFrame(owner,tag,3,material,false)); // Opposite actual shader path
    assert(!state.FullFrame(owner,tag+1,3,material,true));
    const int8_t leftInitial=left.front;
    left.ReleaseRetired(++g.c.loadvManual[0]);
    assert(left.Present(left.Back(),tag,material)==0);
    assert(front(tag)==3 && left.front==leftInitial);
    load(0);
    assert(front(tag)==3 && left.front!=leftInitial); // Matching new left, original right
    assert(!state.Seal(tag,owner,3,front(tag),material+1));
    assert(state.Seal(tag,owner,3,front(tag),material));
    assert(state.Finish(tag,true,103));

    // A partial/no-damage head changes no front. A committed ordinary
    // untagged write on the other head cannot inherit this proof.
    const int8_t leftSaved=left.front;
    brook::NvGlassDamageFrames leftDamage;
    leftDamage.Commit({17,19,1,0,{0,0,100,100}},leftSaved,{0,0,100,100});
    const brook::NvGlassDamageUpdate siblingDamage{17,19,2,1,{100,0,200,100}};
    const auto skipped=leftDamage.Changed(siblingDamage,{0,0,100,100});
    assert(skipped.empty());
    leftDamage.Commit(siblingDamage,-1,skipped);
    assert(leftDamage.serial==2 && left.front==leftSaved && front(tag)==3);
    right.ReleaseRetired(++g.c.loadvManual[1]);
    assert(right.Present(right.Back())==0);
    assert(front(tag)==1); // It may have landed before the software poll.
    load(1);
    assert(front(tag)==1 && left.front==leftSaved);
    left.ReleaseRetired(++g.c.loadvManual[0]);
    assert(left.Present(left.Back(),tag,material)==0);
    load(0);
    assert(front(tag)==1);
    left.ClearPolicy(left.front); // A software write directly into scanout.
    assert(front(tag)==0);
    left.InvalidatePolicyRoute();
    right.InvalidatePolicyRoute();
    assert(front(tag)==0);

    assert(state.Start(owner,GlassPolicyBlur,false,3,104));
    const uint64_t candidate=state.revision;
    assert(state.FullFrame(owner,candidate,3,material,false));
    left.ReleaseRetired(++g.c.loadvManual[0]);
    assert(left.Present(left.Back(),candidate,material)==0); // Still only armed
    assert(state.BeginRestore(105));
    const uint64_t restore=state.revision;
    assert(!state.FullFrame(owner,candidate,3,material,false));
    assert(!state.FullFrame(owner,restore,3,material,false)); // Opposite to restored On
    assert(state.FullFrame(owner,restore,3,material,true));
    load(0); // An already armed predecessor can still land.
    assert(front(restore)==0);
    state.Refresh(owner,3,front(restore),106,material);
    assert(state.phase==GlassPolicyPhase::Reverting);
    left.ReleaseRetired(++g.c.loadvManual[0]);
    right.ReleaseRetired(++g.c.loadvManual[1]);
    assert(left.Present(left.Back(),restore,material)==0);
    assert(right.Present(right.Back(),restore,material)==0);
    load(1);
    state.Refresh(owner,3,front(restore),107,material);
    assert(state.phase==GlassPolicyPhase::Reverting);
    load(0);
    state.Refresh(owner,3,front(restore),108,material);
    assert(state.phase==GlassPolicyPhase::Restored);
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestGlassPolicyPartialLoadv() {
    using namespace brook;
    using namespace brook::nvdisp;
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    auto& left=g.d->f[0];
    auto& right=g.d->f[1];
    NvGlassDamageFrames leftFrames,rightFrames;
    GlassPolicyTransaction state;
    const GlassPolicyEpoch owner{17,19};
    constexpr uint64_t source=71, material=41;
    constexpr uint32_t stride=800;
    constexpr OutputRect leftHead{0,0,100,100}, rightHead{100,0,100,100};
    state.Register(owner,0);
    assert(state.Start(owner,GlassPolicyBlur,true,3,100) && state.Reserve());
    const uint64_t initial=state.revision;
    assert(left.policyRoute==right.policyRoute);
    const auto route=left.policyRoute;
    const NvGlassRepairProof proof{source,initial,material,route,stride};
    const auto front=[&](uint64_t revision){
        return (left.PolicyOnFront(revision,material)?1u:0u)|(right.PolicyOnFront(revision,material)?2u:0u);
    };
    const auto load=[&](unsigned head) {
        ++g.c.loadvManual[head];
        g.d->f[head].Poll();
    };
    const NvGlassDamageUpdate full{17,19,10,0,{0,0,200,100}};
    const auto firstLeft=left.Back(),firstRight=right.Back();
    assert(left.Present(firstLeft,initial,material)==0);
    assert(right.Present(firstRight,initial,material)==0);
    leftFrames.Commit(full,firstLeft,leftFrames.Changed(full,leftHead),proof,source,stride);
    rightFrames.Commit(full,firstRight,rightFrames.Changed(full,rightHead),proof,source,stride);
    assert(!state.PartialFrame(owner,initial,3,material,true));
    load(0);
    state.Refresh(owner,3,front(initial),101,material);
    assert(state.phase==GlassPolicyPhase::Pending);
    load(1);
    state.Refresh(owner,3,front(initial),102,material);
    assert(state.PartialFrame(owner,initial,3,material,true));
    assert(!state.PartialFrame(owner,initial,3,material+1,true));
    assert(!state.PartialFrame(owner,initial,3,material,false));

    const NvGlassDamageUpdate growsLeft{17,19,11,10,{1,1,15,15}};
    assert(leftFrames.ContinuesProof(growsLeft,proof) && rightFrames.ContinuesProof(growsLeft,proof));
    assert(!leftFrames.ContinuesProof(growsLeft,{source+1,initial,material,route,stride})); // recycled fd or new BO
    assert(!leftFrames.ContinuesProof(growsLeft,{source,initial,material,route,stride+4}));
    assert(!leftFrames.ContinuesProof(growsLeft,{source,initial,material,route+1,stride}));
    const NvGlassDamageUpdate staleBase{17,19,11,9,{1,1,15,15}};
    assert(!leftFrames.ContinuesProof(staleBase,proof));
    assert(!leftFrames.ContinuesProof({17,20,11,10,{1,1,15,15}},proof));

    const auto skipped=rightFrames.Changed(growsLeft,rightHead);
    assert(skipped.empty());
    rightFrames.Commit(growsLeft,-1,skipped,proof,source,stride);
    assert(right.front==firstRight && front(initial)==3);
    assert(rightFrames.Repeats(growsLeft,source,stride) && !rightFrames.Repeats(growsLeft,source+1,stride));
    assert(!rightFrames.Repeats(staleBase,source,stride));

    left.ReleaseRetired(++g.c.loadvManual[0]);
    const auto next=left.Back();
    assert(next>=0 && next!=firstLeft);
    assert(left.Present(next,initial,material)==0);
    leftFrames.Commit(growsLeft,next,leftFrames.Changed(growsLeft,leftHead),proof,source,stride);
    assert(left.front==firstLeft && leftFrames.serial==11); // Accepted serial did not move scanout.
    load(0);
    assert(left.front==next && right.front==firstRight && front(initial)==3);
    const NvGlassDamageUpdate growsRight{17,19,12,11,{101,1,115,15}};
    assert(rightFrames.ContinuesProof(growsRight,proof)); // skipped head can now repair
    assert(state.Seal(initial,owner,3,front(initial),material));
    assert(state.Finish(initial,true,103));

    // Uncertain CE discards the accepted repair state without promoting the
    // proposed destination. An in-place write revokes the physical evidence.
    const auto previousRight=right.front;
    rightFrames.Reset();
    assert(right.front==previousRight && !rightFrames.ContinuesProof(growsRight,proof));
    right.ClearPolicy(previousRight);
    assert(front(initial)==1);
    assert(state.Start(owner,GlassPolicyBlur,false,3,104));
    const auto failed=state.revision;
    assert(!state.PartialFrame(owner,failed,3,material,false));
    assert(!state.PartialFrame(owner,initial,3,material,true));
    assert(state.BeginRestore(105));
    assert(!state.PartialFrame(owner,state.revision,3,material,true));
    assert(state.FullFrame(owner,state.revision,3,material,true));
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestPairingRetirement() {
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    auto& left=g.d->f[0];
    auto& right=g.d->f[1];
    const PairingCleanRaster leftClean{23,9,31,left.policyRoute,0};
    const PairingCleanRaster rightClean{23,9,31,right.policyRoute,1};
    const auto slot0=left.Back(), slot1=right.Back();
    assert(slot0>=0 && slot1>=0);
    assert(left.PresentPairingClean(slot0,leftClean,24)<0);
    assert(left.PresentPairingClean(slot0,rightClean,23)<0);
    assert(left.PresentPairingClean(slot0,leftClean,23)==0);
    assert(right.PresentPairingClean(slot1,rightClean,23)==0);
    assert(!left.PairingRetired(leftClean,23,true) && !right.PairingRetired(rightClean,23,true));
    ++g.c.loadvManual[0];
    assert(left.Poll()==FlipState::Idle && left.front==slot0 && left.retired>=0);
    assert(!left.PairingRetired(leftClean,23,true)); // old front has a final LOADV hold
    ++g.c.loadvManual[0];
    left.TickVblank();
    assert(left.PairingRetired(leftClean,23,true) && !right.PairingRetired(rightClean,23,true));
    assert(!left.PairingRetired(leftClean,23,false) && !left.PairingRetired(leftClean,24,true));
    ++g.c.loadvManual[1];
    assert(right.Poll()==FlipState::Idle && right.front==slot1);
    ++g.c.loadvManual[1];
    right.TickVblank();
    assert(right.PairingRetired(rightClean,23,true));
    auto staleScene=rightClean;
    --staleScene.scene;
    assert(!right.PairingRetired(staleScene,23,true));
    right.InvalidatePolicyRoute();
    assert(!right.PairingRetired(rightClean,23,true) && right.PresentPairingClean(right.Back(),rightClean,23)<0);
    assert(left.Present(left.Back())==0);
    assert(!left.PairingRetired(leftClean,23,true)); // ordinary armed replacement has no clean provenance
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestNeutralRefresh() {
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    auto& left=g.d->f[0];
    auto& right=g.d->f[1];
    const brook::RtxNeutralRoutes routes{3,{left.policyRoute,right.policyRoute}};
    brook::RtxNeutralRefresh refresh;
    const uint64_t owner=41, display=32, source=23;
    const brook::RtxNeutralAuthority authority{3,4};
    assert(!refresh.Begin(0,display,routes,authority,100));
    assert(!refresh.Begin(owner,display,{3,{1,0}},authority,100));
    const auto token=refresh.Begin(owner,display,routes,authority,100);
    assert(token && !refresh.Begin(owner,display,routes,authority,99));
    assert(!refresh.Request(owner+1,display,authority,101) && !refresh.Request(owner,display+1,authority,101));
    assert(refresh.Request(owner,display,authority,101)==token);
    assert(!refresh.Submit(owner,display,token,0,routes,authority,true,102));
    assert(!refresh.Submit(owner,display,token,source,routes,authority,false,102));
    assert(!refresh.Submit(owner,display,token+1,source,routes,authority,true,102));
    assert(!refresh.Submit(owner,display,token,source,{1,{left.policyRoute,0}},authority,true,102));
    assert(!refresh.Submit(owner,display,token,source,routes,{authority.service,authority.captureEpoch,true},true,103));
    assert(refresh.Submit(owner,display,token,source,routes,authority,true,103));
    assert(!refresh.Submit(owner,display,token,source+1,routes,authority,true,103));
    const auto leftFrame=refresh.Frame(0), rightFrame=refresh.Frame(1);
    assert(leftFrame.generation==token && leftFrame.source==source && rightFrame.source==source);
    const auto l=left.Back(), r=right.Back();
    assert(l>=0 && r>=0);
    assert(left.PresentNeutral(l,rightFrame,owner,true)<0);
    assert(left.PresentNeutral(l,leftFrame,owner+1,true)<0);
    assert(left.PresentNeutral(l,leftFrame,owner,false)<0);
    assert(left.PresentNeutral(l,leftFrame,owner,true)==0);
    assert(right.PresentNeutral(r,rightFrame,owner,true)==0);

    bool rightConnected=true;
    unsigned attachments=0;
    const auto fronts=[&](const brook::RtxNeutralFrame (&frames)[2],uint32_t heads,auto& commit) {
        return heads==3 && left.NeutralOnFront(frames[0],owner,true) &&
            right.NeutralOnFront(frames[1],owner,rightConnected) && commit();
    };
    const auto attach=[&](uint64_t,uint64_t) { ++attachments;return true; };
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{103}; },fronts,attach)); // still copying
    refresh.Complete(3,104);
    assert(refresh.HoldsOrdinary(104) && refresh.Submits()==1 && refresh.LastAccepted()==3);
    assert(left.NeutralFrontState(leftFrame,owner,true)==6); // armed, LOADV not latched yet
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{105}; },fronts,attach)); // arm alone
    ++g.c.loadvManual[0];
    assert(left.Poll()==FlipState::Idle);
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{106}; },fronts,attach)); // only one head loaded
    ++g.c.loadvManual[1];
    assert(right.Poll()==FlipState::Idle);
    auto wrongBo=leftFrame;
    ++wrongBo.source;
    assert(!left.NeutralOnFront(wrongBo,owner,true));
    assert(left.NeutralFrontState(wrongBo,owner,true)==7 && left.NeutralFrontState(leftFrame,owner,true)==0);
    assert(left.NeutralFrontState(leftFrame,owner,false)==1);
    assert(!refresh.Consume(token,owner,display+1,routes,authority,[] { return uint64_t{107}; },fronts,attach));
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{1600}; },fronts,attach));
    uint64_t slow=1599;
    assert(!refresh.Consume(token,owner,display,routes,authority,[&] { return slow++; },fronts,attach));
    rightConnected=false;
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{108}; },fronts,attach));
    rightConnected=true;
    assert(!refresh.Consume(token,owner,display,routes,{authority.service+1,authority.captureEpoch},
                            [] { return uint64_t{109}; },fronts,attach));
    assert(refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{109}; },fronts,attach));
    assert(!refresh.Consume(token,owner,display,routes,authority,[] { return uint64_t{110}; },fronts,attach));
    auto orphan=refresh.Begin(owner,display,routes,authority,111);
    assert(orphan>token && !refresh.Submit(owner,display,token,source,routes,authority,true,112));
    assert(refresh.Submit(owner,display,orphan,source,routes,authority,true,112));
    refresh.Complete(1,113);
    assert(!refresh.Consume(orphan,owner,display,routes,authority,[] { return uint64_t{114}; },fronts,attach));
    assert(attachments==1);
    // A partial (slot busy) submission returns the ticket to Requested so the
    // renderer can retry it; it never reaches AwaitLoadv by itself.
    using Wait=brook::RtxNeutralRefresh::Wait;
    assert(refresh.Rejected()==1 && refresh.LastAccepted()==1 && !refresh.HoldsOrdinary(114));
    assert(refresh.Why(orphan,owner,display,routes,authority,114)==Wait::Requested);
    assert(refresh.Request(owner,display,authority,114)==orphan && !refresh.Begin(owner,display,routes,authority,114));
    assert(refresh.Submit(owner,display,orphan,source+1,routes,authority,true,115));
    assert(refresh.Why(orphan,owner,display,routes,authority,115)==Wait::Copying);
    refresh.Complete(3,116);
    assert(refresh.Ready(orphan,owner,display,routes,authority,116) && refresh.HoldsOrdinary(116));
    assert(refresh.Why(orphan,owner,display,routes,authority,116)==Wait::Ready);
    assert(refresh.Why(orphan,owner,display,routes,authority,111+1500)==Wait::Expired);
    assert(!refresh.HoldsOrdinary(111+1500));
    // Only the ticket's own authority may abandon it; then a new one starts.
    assert(!refresh.Abandon(orphan,{authority.service+1,authority.captureEpoch}));
    assert(!refresh.Abandon(orphan+1,authority));
    assert(refresh.Abandon(orphan,authority) && !refresh.HoldsOrdinary(117) && !refresh.Abandon(orphan,authority));
    assert(refresh.Why(orphan,owner,display,routes,authority,117)==Wait::Idle);
    // The renderer's query waits for the frame lock only while a ticket is
    // requested and in time (MaybeRequested); otherwise it stays try-lock.
    assert(!refresh.MaybeRequested(117));
    const auto fresh=refresh.Begin(owner,display,routes,authority,118);
    assert(refresh.MaybeRequested(118) && refresh.MaybeRequested(118+1499) && !refresh.MaybeRequested(118+1500));
    assert(fresh==orphan+1 && !refresh.Submits() && !refresh.Rejected());
    // A refusal after the ticket's lifetime ends it.
    assert(refresh.Submit(owner,display,fresh,source,routes,authority,true,119));
    assert(!refresh.MaybeRequested(119));
    refresh.Complete(1,118+1500);
    assert(!refresh.MaybeRequested(119));
    assert(refresh.Why(fresh,owner,display,routes,authority,118+1500)==Wait::Expired && !refresh.Request(owner,display,authority,119));
    right.InvalidatePolicyRoute();
    assert(!right.NeutralOnFront(rightFrame,owner,true));
    ++g.c.loadvManual[0];
    left.TickVblank(); // release the previous front before reserving this slot
    assert(left.Present(left.Back())==0); // ordinary flip must supersede the receipt
    assert(!left.NeutralOnFront(leftFrame,owner,true));
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestKernelPairingRasterLease() {
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    auto& flip=g.d->f[1];
    brook::RtxPairingNvLease raster;
    const PairingCleanRaster opening{23,9,31,flip.policyRoute,1};
    constexpr uint64_t privatePhys=0x200000;
    assert(raster.Begin(opening,privatePhys,24,12,{2,3,5,5}) && !raster.Released());
    const auto makeScene=[&](const PairingCleanRaster& frame,int8_t slot) {
        assert(slot>=0);
        brook::NvCeJob ordinary{};
        ordinary.video_src=0x12340000;
        ordinary.video_pitch=flip.surf[slot].pitch;
        ordinary.width=flip.surf[slot].width;
        ordinary.height=flip.surf[slot].height;
        ordinary.dst_pitch=flip.surf[slot].pitch;
        ordinary.dst_vram=flip.surf[slot].vram;
        const brook::RtxPairingCeTarget target{
            frame,7,ordinary.dst_vram,uint32_t(slot),ordinary.dst_pitch,ordinary.width,ordinary.height
        };
        const auto* reserved=raster.Reserve(ordinary,target,true);
        assert(reserved && !ordinary.layer_phys && !ordinary.readback_phys &&
               !reserved->readback_phys && !reserved->src);
        assert(reserved->layer_phys==(frame==opening?privatePhys:0));
        return target;
    };
    const auto visible=makeScene(opening,flip.Back());
    assert(raster.NoteKick(1,101));
    assert(!raster.CompleteAndQueue(visible,101,0,true,23,flip) && flip.armed<0);
    assert(raster.CompleteAndQueue(visible,101,1,true,23,flip) && flip.armed==int8_t(visible.slot));
    assert(!raster.CleanSubmitted());
    auto latestInput=[] { return uint64_t{42}; };
    assert(!raster.VisiblePrompt(flip,23,true,latestInput).Frame().generation);
    ++g.c.loadvManual[1];
    assert(flip.Poll()==FlipState::Idle && flip.front==int8_t(visible.slot));
    const auto receipt=raster.VisiblePrompt(flip,23,true,latestInput);
    assert(receipt.Frame()==opening && receipt.Cutoff()==42 &&
           receipt.Bounds().x0==2 && receipt.Bounds().y0==3);
    assert(!raster.VisiblePrompt(g.d->f[0],23,true,latestInput).Frame().generation);
    assert(!raster.VisiblePrompt(flip,23,false,latestInput).Frame().generation);
    assert(!raster.VisiblePrompt(flip,24,true,latestInput).Frame().generation);
    assert(!flip.PairingRetired(opening,23,true)); // opaque mark cannot prove cleanup
    ++g.c.loadvManual[1];
    (void)flip.Back(); // explicit normal poll retires the previous slot

    assert(raster.Dismiss(opening.generation,32));
    assert(!raster.VisiblePrompt(flip,23,true,latestInput).Frame().generation);
    assert(!raster.RetireIfClean(flip,23,true) && !raster.Released());
    const auto firstClean=makeScene(raster.Frame(),flip.Back());
    assert(raster.NoteKick(1,102));
    assert(!raster.CompleteAndQueue(firstClean,102,-1,false,23,flip) && !raster.Released());
    assert(flip.armed<0 && !raster.RetireIfClean(flip,23,false));
    assert(raster.ConfirmCeReset() && !raster.Released()); // reset drains DMA, not the old front
    const auto clean=makeScene(raster.Frame(),flip.Back());
    const brook::RtxNeutralFrame cleanup{13,23,17,19,opening.route,1,opening.generation};
    assert(raster.NoteKick(1,103));
    assert(raster.CompleteAndQueue(clean,103,1,true,23,flip,&cleanup) && raster.CleanSubmitted());
    assert(flip.pairingClean[clean.slot]==raster.Frame() && !raster.CleanRetired(flip,23,true,&cleanup));
    ++g.c.loadvManual[1];
    assert(flip.Poll()==FlipState::Idle && flip.front==int8_t(clean.slot));
    assert(!raster.CleanRetired(flip,23,true,&cleanup)); // former private front still pinned
    ++g.c.loadvManual[1];
    auto stale=cleanup;
    ++stale.source;
    assert(!raster.CleanRetired(flip,23,true,&stale));
    stale=cleanup;
    ++stale.generation;
    assert(!raster.CleanRetired(flip,23,true,&stale));
    assert(!raster.CleanRetired(flip,23,false,&cleanup) && !raster.Released());
    assert(raster.CleanRetired(flip,23,true,&cleanup));
    raster.FinishCleanRetirement();
    assert(raster.Released());
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

// Renderer-loss recovery (WP2): a successor renderer adopts a dismissed lease
// and must prove clean retirement with its own copy and real LOADVs.
static void TestKernelPairingLeaseAdoption() {
    DRig g;
    assert(g.d->Up0() && g.d->Up1());
    g.c.manualLoadv=true;
    auto& flip=g.d->f[1];
    constexpr uint64_t departed=23, successor=29;
    brook::RtxPairingNvLease raster;
    const PairingCleanRaster opening{departed,9,31,flip.policyRoute,1};
    assert(raster.Begin(opening,0x200000,24,12,{2,3,5,5}));
    const auto makeScene=[&](int8_t slot) {
        assert(slot>=0);
        brook::NvCeJob ordinary{};
        ordinary.video_src=0x12340000;
        ordinary.video_pitch=flip.surf[slot].pitch;
        ordinary.width=flip.surf[slot].width;
        ordinary.height=flip.surf[slot].height;
        ordinary.dst_pitch=flip.surf[slot].pitch;
        ordinary.dst_vram=flip.surf[slot].vram;
        const brook::RtxPairingCeTarget target{
            raster.Frame(),7,ordinary.dst_vram,uint32_t(slot),ordinary.dst_pitch,ordinary.width,ordinary.height
        };
        assert(raster.Reserve(ordinary,target,true));
        return target;
    };
    const auto visible=makeScene(flip.Back());
    assert(raster.NoteKick(1,201) && raster.CompleteAndQueue(visible,201,1,true,departed,flip));
    ++g.c.loadvManual[1];
    assert(flip.Poll()==FlipState::Idle && flip.front==int8_t(visible.slot));
    assert(!raster.CanAdoptCleanup(departed,successor)); // a visible panel is never adopted
    ++g.c.loadvManual[1];
    (void)flip.Back();

    // The renderer dies after the dismissal; its clean copy was still in flight.
    assert(raster.Dismiss(opening.generation,32));
    const auto inflight=makeScene(flip.Back());
    assert(raster.NoteKick(1,202));
    assert(!raster.AdoptCleanup(departed,successor) && raster.Frame().owner==departed);
    assert(!raster.CompleteAndQueue(inflight,202,-1,false,departed,flip) && raster.ConfirmCeReset());
    assert(!raster.AdoptCleanup(successor,successor) && !raster.AdoptCleanup(successor+1,successor));
    assert(raster.AdoptCleanup(departed,successor) && raster.Frame().owner==successor);
    assert(!raster.AdoptCleanup(departed,successor+1)); // no third owner from the stale one

    const auto clean=makeScene(flip.Back());
    const brook::RtxNeutralFrame cleanup{13,successor,17,19,opening.route,1,opening.generation};
    assert(raster.NoteKick(1,203));
    assert(raster.CompleteAndQueue(clean,203,1,true,successor,flip,&cleanup) && raster.CleanSubmitted());
    assert(!raster.CleanRetired(flip,successor,true,&cleanup)); // CE alone
    ++g.c.loadvManual[1];
    assert(flip.Poll()==FlipState::Idle && flip.front==int8_t(clean.slot));
    assert(!raster.CleanRetired(flip,successor,true,&cleanup)); // private slot still pinned
    ++g.c.loadvManual[1];
    assert(!raster.CleanRetired(flip,departed,true,&cleanup));
    assert(!raster.CleanRetired(flip,successor,false,&cleanup));
    assert(raster.CleanRetired(flip,successor,true,&cleanup));
    raster.FinishCleanRetirement();
    assert(raster.Released());
    g.c.manualLoadv=false;
    g.d->Quiesce();
}

static void TestGlassSlotEvidence()
{
    // Maximum widths on the two-head backend. Slot IDs are -1 or 0..7
    // (including clients), raster fields are 16 bits, counters can wrap.
    const brook::NvGlassSlotEvidence e{UINT64_MAX,4,UINT32_MAX,UINT32_MAX,
        UINT32_MAX,UINT32_MAX,-1,-1,-1,-1,-1,true,true,
        UINT32_MAX,65535,65535,65535,UINT32_MAX,UINT32_MAX,65535,UINT32_MAX};
    char rows[3][384]{};
    unsigned n=0;
    e.Emit([&](const char* format,auto... args){
        assert(n<3);
        const int bytes=snprintf(rows[n],sizeof(rows[n]),format,args...);
        assert(bytes>0 && bytes<int(sizeof(rows[n])));
        ++n;
    },1,UINT32_MAX,UINT64_MAX);
    assert(n==3 && strlen(rows[0])>=256);
    assert(rows[1][0]=='\n'); // the legacy staging buffer can lose its final newline
    for(unsigned i=1;i<=2;++i){
        const char* line=rows[i]+(i==1);
        const size_t count=strlen(line);
        assert(count && count-1<=160 && line[count-1]=='\n');
        assert(strstr(line," h=1 g=4294967295 e=18446744073709551615 t=18446744073709551615 "));
    }
    assert(strstr(rows[1],"ND_SLOT ") && strstr(rows[1]," n=4 f=-1 a=-1 r=-1 q=-1 x=-1 "));
    assert(strstr(rows[1]," l=4294967295,4294967295,4294967295,4294967295 m=1 s=1\n"));
    assert(strstr(rows[2],"ND_PHASE ") && strstr(rows[2]," k=4294967295 a=65535 v=65535 b=65535 "));
    assert(strstr(rows[2]," u=4294967295 c=4294967295 l=65535 d=4294967295\n"));
}

int main(){
    TestGlassSlotEvidence();
    TestKvmReadmission();
    TestPairingRetirement();
    TestKernelPairingLeaseAdoption();
    TestNeutralRefresh();
    TestKernelPairingRasterLease();
    TestQuiescePresentQueue();
    TestPausedLinkKeepsSiblingLive();
    TestGlassPolicyTransaction();
    TestGlassPolicyDurableCutoff();
    TestGlassPolicyTwoHeadLoadv();
    TestGlassPolicyPartialLoadv();
    TestCachedStatus();
    TestOptInFlipPhaseSample();
    TestGlassLayoutAndLease();
    TestGlassDamageFrames();
    TestGlassPerHeadDamage();
    TestGlassPerHeadDamageExtraSlots(false);
    TestGlassPerHeadDamageExtraSlots(true);
    TestGlassRegionalAcknowledgement();
    TestLateWindowUpdateKeepsFront();
    TestExtraFallback();
    TestStaticBar1Fallback();
    TestStaticBar1Cadence(false);TestStaticBar1Cadence(true);
    TestCaptureTimeoutDoesNotInterruptPresent();
    TestSubtractRect();TestHolePresent();TestGlassToSoftwareRepairsEverySlot();
    TestShadowDiff();TestUsToWrap();TestHeadOneThird();TestDown1WithQueuedFrame();
    TestOutput0();TestHead1BlankBeforeShow();TestBothOutputs();TestDirectClientAndSibling(false);TestDirectClientAndSibling(true);
    TestDirectLiveAdmission();TestDirectProvenance();TestDirectStandbyBeforeFirstClient();TestDirectLiveUncertainty();TestFailures();TestPacing();TestLoadv();TestAgeRepair();TestTripleMailbox();TestVblankCounter();
    TestMsToVblank();
    puts("test_nv_disp_driver: ok");return 0;
}
