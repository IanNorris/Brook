#include "../test_nv_disp_head/head_fake.h"
#include "nv_disp_cold.h"
#include "nv_disp_driver.h"

// Share the existing sink model between the two connectors. The primary
// must use AUX 3 and its own MMIO write list, including on rollback.
struct Backend : HBackend {
    using HBackend::HBackend;
    uint32_t rd(uint32_t a) {
        if (a>=0xda20 && a<0xda70) a+=0x50;
        return HBackend::rd(a);
    }
    void wr(uint32_t a,uint32_t v) {
        if (c.cfg.coldPrimary) assert(ColdHeadAllowed(a));
        if (a>=0xda20 && a<0xda70) a+=0x50;
        if (a==0x61c804 || a==0x61c834) v&=~0x80000000u;
        const bool disconnect = a==RegChnCtl(0) && !(v&kCtlConnect) && (c.R(a)&kCtlConnect);
        HBackend::wr(a,v);
        if (disconnect) c.R(RegChnStatus(0))=0x080000;
    }
};

static void TestAdmission() {
    ColdAdmission a;
    for (unsigned i=0;i<1000;++i) assert(!a.Ready(false,0));
    assert(!a.Ready(true,42) && !a.Ready(false,42));
    assert(!a.Ready(true,42) && !a.Ready(true,43));
    assert(a.Ready(true,43));
    assert(!a.Ready(true,43) && !a.Ready(false,0) && !a.Ready(true,44) && !a.Ready(true,44));
    uint8_t caps[]={0x12,0x14,0xc4,1};
    assert(ColdLinkCapable(caps));
    caps[2]=0x84;assert(!ColdLinkCapable(caps));
    caps[2]=0xc4;caps[1]=0x0a;assert(!ColdLinkCapable(caps));
    uint8_t base[128]={0,255,255,255,255,255,255,0};
    base[20]=0x80;
    auto checksum=[&](){
        base[127]=0;
        for (unsigned i=0;i<127;++i)base[127]-=base[i];
    };
    auto* d=base+54;
    d[0]=uint8_t(53325); d[1]=53325>>8;
    d[2]=uint8_t(3840);d[3]=160;d[4]=(3840>>8)<<4;
    d[5]=uint8_t(2160);d[6]=62;d[7]=(2160>>8)<<4;
    d[8]=48;d[9]=32;d[10]=3<<4|5;d[17]=0x1a;
    checksum();assert(ColdNativeMode(base));
    ++base[127];assert(!ColdNativeMode(base));
    ++d[3];checksum();assert(!ColdNativeMode(base));
    --d[3];d[17]|=0x80;checksum();assert(!ColdNativeMode(base));
}

struct Rig {
    Core hw;
    Backend io{hw};
    Runner<Backend> window;
    HeadRunner<Backend> head;
    NvDisplayDriver<Backend> driver;
    explicit Rig(Vbios bios) {
        window.b=&io;window.base=ColdWindowConfig();
        head.b=&io;head.cfg=ColdPrimaryConfig(window.base);
        head.vb=bios;head.auxCh=3;
        head.resolved=ResolveHeadConfig(bios,0,head.cfg,head.dpout);
        assert(head.resolved);
        driver.b=&io;driver.r0=&window;driver.r1=&head;
        hw.cfg=head.cfg;
        hw.R(kRegInstTarget)=1;
        hw.R(RegChnCtl(0))=0x21;
        hw.R(RegChnStatus(0))=0x70000;
        hw.R(0x611cf0)=0x1ff;
        for (auto base:{0x680000u,0x688000u}) {
            for(unsigned s=0;s<4;++s)hw.R(base+c57d::SorSetControl(s))=0x100;
            for(unsigned w=0;w<8;++w)hw.R(base+c57d::WindowSetControl(w))=0xf;
            for(unsigned h=0;h<4;++h)hw.R(base+c57d::HeadRasterSize(h))=0x50008;
        }
    }
};

static void TestDual(Vbios bios) {
    Rig r(bios);
    auto& h=r.head;
    auto& w=r.window;
    auto& hw=r.hw;
    assert(!w.Preflight()); // no firmware state to adopt
    assert(hw.written.empty());
    h.Preflight();assert(h.st.preflightOk&&hw.written.empty());
    h.Enable(true,~0u,false);
    assert(h.st.enabled && h.tr.cr && h.tr.eq && !h.st.guardHits);
    assert(hw.R(0x688320)==0x901 && hw.R(0x68a064)==0x08ae0fa0 && hw.R(0x68a00c)==533250000);
    assert(hw.R(0x689000)==0 && hw.R(0x689100)==15);
    assert((hw.R(0x612488)&31)==0x12 && hw.R(0x612508)==0);
    assert(hw.R(0xef04)==0x33a01 && hw.R(0xef10)==0x18000000);
    assert(hw.R(0x616568)==0x94 && hw.R(0x61656c)==0x865);
    assert(hw.R(0x61c98c)==0xf4001 && hw.R(0x616540)==0xf4001);
    assert(hw.supers==3 && !hw.openStage);
    assert(h.ReleaseColdCore() && !r.io.dpIdle);
    hw.cfg.coldPrimary=false;
    assert(r.driver.Up0() && r.driver.Head0Intact());
    w.base.coldWindow=false;
    assert(hw.R(0x690a40)==kHandleIsoPitch && hw.R(0x690a60)==kColdStart/256);
    assert(hw.R(0x690a24)==0x08700f00 && hw.R(0x690a30)==0x100);
    h.cfg=HeadConfig{};h.cfg.base=w.base;h.auxCh=4;
    h.resolved=ResolveHeadConfig(bios,4,h.cfg,h.dpout);
    assert(h.resolved && !r.driver.Up1()); // warm guard still requires EFI_OPERATION
    h.cfg.afterColdPrimary=true;
    assert(r.driver.Up1() && r.driver.Head0Intact());
    assert(hw.R(0x688340)==0x802 && hw.R(0x68a464)==0x08ae0fa0);
    assert(hw.R(0x689100)==1 && hw.R(0x692a40)==kHandleIsoPitch);
    assert(hw.supers==6 && !hw.openStage && !h.st.guardHits);
    const auto third=r.driver.HeadOneThird(r.driver.f[1].surf[0]);
    assert(third.vram==6*kColdStart && third.vram+SurfBytes(third)<w.base.instVram);
    for(unsigned out=0;out<2;++out) {
        assert(r.driver.Present(out,1)==0);
        for(int i=0;i<10 && !r.driver.f[out].st.completes;++i)r.driver.Tick();
        assert(r.driver.f[out].st.completes && r.driver.Live(out));
    }
    r.driver.Quiesce();
    assert(!r.driver.AnyLive() && !hw.openStage && !r.io.dpIdle);
    assert(hw.R(0x690a40)==kHandleIsoPitch && hw.R(0x690a60)==kColdStart/256);
    assert(hw.R(kRegInstTarget)==9 && hw.R(kRegInstAddr)==w.base.instVram>>16);
}

static void TestRefusal(Vbios bios) {
    for(auto reg:{0x688320u,0x688340u,0x690a40u,0x610014u,0x611db0u,0x6104e4u,0x612488u}) {
        Rig r(bios);
        r.hw.R(reg)=2;
        r.head.Preflight();
        assert(!r.head.st.preflightOk && r.hw.written.empty());
    }
    Rig r(bios);
    r.hw.sink.deadCr=true;
    r.head.Preflight();assert(r.head.st.preflightOk);
    r.head.Enable(true,~0u,false);
    assert(!r.head.st.enabled && r.head.st.aborts==1 && !r.io.dpIdle);
    assert(!r.driver.AnyLive() && !(r.hw.R(0x688320)&0xf) && !r.hw.openStage);
    for(auto reg:{0x612508u,0x61d004u,0xda70u,0xef40u,0x692000u,0x690000u})
        assert(!ColdHeadAllowed(reg));
}

int main() {
    TestAdmission();
    Rom rom=MakeRom();
    rom.w16(0x2205,0x5f55);rom.w16(0x2207,0x5bec);
    rom.w16(0x2209,0x5f3f);rom.w16(0x220f,0x606b);
    rom.w8(0x5f3f,0x1e);rom.w8(0x5f42,0x14);rom.w16(0x5f43,0x5ff4);
    TestRefusal(rom.V());
    TestDual(rom.V());
    if(const char* path=getenv("BROOK_TEST_VBIOS")) {
        FILE* f=fopen(path,"rb");assert(f);
        rom.d.resize(128*1024);
        assert(fread(rom.d.data(),1,rom.d.size(),f)==rom.d.size());fclose(f);
        assert(VbiosHash(rom.V())==0xbb33ca0a);
        TestDual(rom.V());
    }
    puts("TU104 no-GOP mode, guard, abort and dual-head flips passed");
}
