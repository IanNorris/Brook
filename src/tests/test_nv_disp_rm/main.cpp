// Host test for nv_disp_rm.h: the RM-owned display phase-0 spike verbs' pure part. Parameter
// packing against the 570.144 layouts (sizes are also static_asserted in the header), the
// shared VRAM layout, the core UPDATE words, the prerequisite state machine, the free order and
// the JSON fields.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nv_disp_rm.h"
#include "nv_disp_runner.h"
using namespace brook::nvdisp;
using namespace brook::nvdisp::rmd;

template<class T> static uint32_t W(const T& t,uint32_t off){uint32_t v;memcpy(&v,reinterpret_cast<const uint8_t*>(&t)+off,4);return v;}
template<class T> static uint64_t Q(const T& t,uint32_t off){uint64_t v;memcpy(&v,reinterpret_cast<const uint8_t*>(&t)+off,8);return v;}

static void TestIds(){
    // Control ids are (interface << 8) | message id (finn) in the 570.144 headers.
    static_assert(kCmdGetStaticInfo==0x20800a01&&kCmdWriteInstMem==0x20800a49&&kCmdChannelPushbuffer==0x20800a58);
    static_assert(kCmdGetNumHeads==0x730102&&kCmdGetSupported==0x730107&&kCmdGetConnectState==0x730108&&kCmdGetActive==0x73010c);
    static_assert(kCmdGetEdidV2==0x730245&&kCmdGetAllHeadMask==0x730287&&kCmdOrGetInfo==0x73028b&&kCmdSetManualDp==0x731365);
    static_assert(kClassCommon==0x73&&kClassDisp==0xc570&&kClassCore==0xc57d&&kClassDevice==0x80&&kClassSubdevice==0x2080);
    // The existing DP path's ids agree (nv_dp_rm.h).
    static_assert(kCmdGetActive==0x73010c&&kCmdOrGetInfo==0x73028b);
    // nouveau handles: root (class << 16), channel (class << 16) | instance, RAMHT client & 0x3fff.
    assert(kRoot==(kClassDisp<<16)&&kCore==(kClassCore<<16)&&kCommon==0x00730000);
    assert(kRamhtClient==0x1000&&(kClient&0xffff0000)==0xc1d00000);
}

static void TestLayout(){
    // Same block as the direct path (nv_disp_runner.h GopFlipConfig) for the RTX's 256 MiB BAR1.
    const Config c=GopFlipConfig(3840,2160,15360,0xcf,256ull<<20);
    const Layout l=LayoutFor(256ull<<20);
    assert(l.inst==c.instVram&&l.corePush==c.corePushVram&&l.inst==0xff00000&&l.corePush==0xff11000);
    assert((l.inst&0xffff)==0);   // 64 KiB aligned, as nouveau's 0x10000-aligned gpuobj
}

static void TestParams(){
    const WriteInstMem w=InstMemParams(0xff00000);
    assert(Q(w,0)==0xff00000&&Q(w,8)==0x10000&&W(w,16)==2&&W(w,20)==2);   // FBMEM, write-combined
    const ChannelPushbuffer p=CorePushbufferParams(0xff11000);
    assert(W(p,0)==2&&Q(p,8)==0xff11000&&Q(p,16)==0xfff&&W(p,24)==0&&W(p,28)==0xc57d&&W(p,32)==0);
    assert(reinterpret_cast<const uint8_t*>(&p)[36]==1&&W(p,40)==1&&W(p,44)==0&&W(p,48)==1);   // valid, PHYS_NVM, 4 KiB, BIT(0)
    const ChannelDmaAlloc a=CoreAllocParams(0x40);
    assert(W(a,0)==0&&W(a,4)==0&&W(a,8)==0&&W(a,12)==0x40&&Q(a,16)==0&&W(a,24)==0&&W(a,28)==0&&W(a,32)==1);
    Active act{0,1,0,0};assert(W(act,4)==1);
    OrInfo o{};o.bIsLitByVbios=1;assert(reinterpret_cast<const uint8_t*>(&o)[48]==1);
}

static void TestCorePush(){
    CorePush p;
    assert(PackCoreUpdate(0,p)&&p.n==5&&p.start==0&&p.put==20);
    // SET_INTERLOCK_FLAGS/SET_WINDOW_INTERLOCK_FLAGS under one header (count 2), then UPDATE 1.
    assert(p.w[0]==((2u<<18)|0x218)&&p.w[1]==0&&p.w[2]==0&&p.w[3]==((1u<<18)|0x200)&&p.w[4]==1);
    assert(PackCoreUpdate(20,p)&&p.start==20&&p.put==40);
    assert(!PackCoreUpdate(2,p)&&p.n==0);   // PUT is a byte offset, 4-aligned
    // The last update that leaves the JUMP slot free, then refusal (no wind in a spike verb).
    const uint32_t last=(kPushMaxWords-6)*4;
    assert(PackCoreUpdate(last,p)&&p.put/4<kPushMaxWords);
    assert(!PackCoreUpdate(last+4,p));
}

static void TestParse(){
    assert(ParseVerb("status")==Verb::Status&&ParseVerb(" client ")==Verb::Client&&ParseVerb("instmem")==Verb::Instmem);
    assert(ParseVerb("common")==Verb::Common&&ParseVerb("root")==Verb::Root&&ParseVerb("static")==Verb::Static);
    assert(ParseVerb("manual-dp")==Verb::ManualDp&&ParseVerb("discover")==Verb::Discover&&ParseVerb("free")==Verb::Free);
    assert(ParseVerb("core alloc")==Verb::CoreAlloc&&ParseVerb("core free")==Verb::CoreFree&&ParseVerb("core update")==Verb::CoreUpdate);
    assert(ParseVerb("")==Verb::Unknown&&ParseVerb("core")==Verb::Unknown&&ParseVerb("core alloc now")==Verb::Unknown);
    assert(ParseVerb("statusx")==Verb::Unknown&&ParseVerb("rootx")==Verb::Unknown);
    assert(!strcmp(VerbName(Verb::ManualDp),"manual-dp")&&!strcmp(VerbName(Verb::Unknown),"?"));
}

static bool Need(const Check& c,const char* n){return !c.error&&c.need&&!strcmp(c.need,n);}
static void TestPrereq(){
    State s;Gate g;
    // status: always; everything else needs RM up and the direct driver down.
    assert(Prereq(Verb::Status,s,g).ok());
    assert(Prereq(Verb::Discover,s,g).error&&!strcmp(Prereq(Verb::Discover,s,g).error,"GSP-RM is not up"));
    g.rmUp=true;
    assert(Prereq(Verb::Discover,s,g).ok());                        // read-only: any boot
    assert(Prereq(Verb::Client,s,g).error&&!strcmp(Prereq(Verb::Client,s,g).error,"needs the /etc/nv-disp-rm boot"));
    g.directLive=true;
    assert(Prereq(Verb::Discover,s,g).error&&Prereq(Verb::Status,s,g).ok());
    g.directLive=false;g.markerBoot=true;
    // instmem needs the BAR1 identity map (the block is zeroed through it).
    assert(Prereq(Verb::Instmem,s,g).error);g.bar1Identity=true;assert(Prereq(Verb::Instmem,s,g).ok());
    // nouveau's order, each missing step reported as "need".
    assert(Need(Prereq(Verb::Common,s,g),"client"));
    assert(Need(Prereq(Verb::Static,s,g),"common")&&Need(Prereq(Verb::ManualDp,s,g),"common")&&Need(Prereq(Verb::Root,s,g),"common"));
    assert(Need(Prereq(Verb::CoreAlloc,s,g),"root")&&Need(Prereq(Verb::CoreUpdate,s,g),"core alloc")&&Need(Prereq(Verb::CoreFree,s,g),"core alloc"));
    assert(Prereq(Verb::Free,s,g).error);   // nothing allocated
    s.client=kHaveClient|kHaveDevice;assert(Need(Prereq(Verb::Common,s,g),"client")&&Prereq(Verb::Client,s,g).ok());
    s.client=kHaveAll;assert(Prereq(Verb::Client,s,g).error&&Need(Prereq(Verb::Common,s,g),"instmem"));
    s.instmem=true;assert(Prereq(Verb::Instmem,s,g).error&&Prereq(Verb::Common,s,g).ok());
    s.common=true;assert(Prereq(Verb::Common,s,g).error&&Prereq(Verb::Static,s,g).ok()&&Prereq(Verb::Root,s,g).ok());
    s.root=true;assert(Need(Prereq(Verb::CoreAlloc,s,g),"manual-dp"));
    s.manualDp=true;assert(Prereq(Verb::ManualDp,s,g).error&&Prereq(Verb::CoreAlloc,s,g).ok());
    s.core=true;assert(Prereq(Verb::CoreAlloc,s,g).error&&Prereq(Verb::CoreUpdate,s,g).ok()&&Prereq(Verb::Free,s,g).ok());
    assert(Prereq(Verb::Unknown,s,g).error);
}

static void TestFree(){
    State s;s.client=kHaveAll;s.instmem=true;s.common=s.root=s.manualDp=s.corePush=s.core=true;
    FreeStep f[6];const uint32_t n=FreePlan(s,f);
    assert(n==6);
    const uint32_t want[6][2]={{kRoot,kCore},{kDevice,kRoot},{kDevice,kCommon},{kDevice,kSubdevice},{kClient,kDevice},{0,kClient}};
    for(uint32_t i=0;i<n;++i)assert(f[i].parent==want[i][0]&&f[i].handle==want[i][1]);
    for(uint32_t i=0;i<n;++i)FreeApply(s,f[i]);
    assert(!s.client&&!s.common&&!s.root&&!s.core&&s.instmem&&s.manualDp);   // no undo for these two
    assert(FreePlan(s,f)==0);
    // A partial client (device failed) frees just the client.
    State p;p.client=kHaveClient;assert(FreePlan(p,f)==1&&f[0].handle==kClient);
    // Freeing the client takes the children with it.
    State q;q.client=kHaveAll;q.common=q.root=true;FreeApply(q,FreeStep{"client",0,kClient});assert(!q.common&&!q.root&&!q.client);
}

static uint32_t g_regs[0x10000];
static uint32_t& R(uint32_t a){return g_regs[(a>>2)&0xffff];}
static uint32_t FakeRd(uint32_t a){return R(a);}

static void TestSnap(){
    memset(g_regs,0,sizeof(g_regs));
    R(kRegInstTarget)=0x9;R(kRegInstAddr)=0x1ff0;R(RegLoadv(0))=5;
    const Snap a=TakeSnap(FakeRd);
    R(RegChnStatus(kChidCore))=0x0b0000;R(RegLoadv(0))=9;   // the counter moves on its own
    const Snap b=TakeSnap(FakeRd);
    JsonBuf<4096> j;SnapJson(j,a,b);
    assert(strstr(j.t,",\"regs\":{\"inst_target\":[\"0x9\",\"0x9\"],\"inst_addr\":[\"0x1ff0\",\"0x1ff0\"],"));
    assert(strstr(j.t,"\"h0_loadv\":[\"0x5\",\"0x9\"]"));
    assert(strstr(j.t,"},\"changed\":[\"core_status\"]"));
    JsonBuf<4096> k;SnapJson1(k,a);assert(strstr(k.t,",\"regs\":{\"inst_target\":\"0x9\",\"inst_addr\":\"0x1ff0\","));
    const InstRegs ir=DecodeInst(0x9,0x1ff0);assert(ir.valid&&ir.target==1&&ir.addr==0x1ff00000);
    assert(!DecodeInst(0x1,0).valid);
    assert(!strcmp(CoreStateName(0x0b0000),"idle")&&!strcmp(CoreStateName(0x070021),"efi_operation")&&
           !strcmp(CoreStateName(0x080000),"unconnected")&&!strcmp(CoreStateName(0x010000),"other"));
    // Head 1 scans out window 2 (channel 3): ARM offset at USER 0x692000 + 0x800 + 0x260.
    R(0x692a60)=0x123;R(RegLoadv(1))=7;R(RegRgPos(1))=0x10044;
    JsonBuf<1024> h;HeadJson(h,1,FakeRd);
    assert(strstr(h.t,"{\"head\":1,\"window\":2,")&&strstr(h.t,"\"offset\":\"0x123\"")&&strstr(h.t,"\"loadv\":\"0x7\",\"rg\":\"0x44\"}"));
}

static void TestJson(){
    JsonBuf<512> j;j.raw("{\"x\":1");
    CallJson(j,false,Kind::Control,"WRITE_INST_MEM",kCmdWriteInstMem,0x5c000003,0);
    assert(!strcmp(j.t,"{\"x\":1,{\"call\":\"RM_CONTROL\",\"what\":\"WRITE_INST_MEM\",\"id\":\"0x20800a49\",\"h\":\"0x5c000003\",\"st\":\"0x0\"}"));
    JsonBuf<512> k;k.raw("[");CallJson(k,true,Kind::Alloc,"NVC570_DISPLAY",kClassDisp,kRoot,0x1f);
    assert(!strcmp(k.t,"[{\"call\":\"RM_ALLOC\",\"what\":\"NVC570_DISPLAY\",\"id\":\"0xc570\",\"h\":\"0xc5700000\",\"st\":\"0x1f\"}"));
    State s;s.client=kHaveAll;s.instmem=true;s.corePut=0x14;s.updates=1;
    JsonBuf<512> t;t.raw("{");StateJson(t,s);
    assert(!strcmp(t.t,"{,\"state\":{\"client\":1,\"device\":1,\"subdevice\":1,\"instmem\":1,\"common\":0,\"root\":0,"
                       "\"manual_dp\":0,\"core_push\":0,\"core\":0,\"core_put\":\"0x14\",\"updates\":1}"));
    // FNV-1a 32 reference vectors.
    assert(Fnv1a(nullptr,0)==0x811c9dc5u);const uint8_t a='a';assert(Fnv1a(&a,1)==0xe40c292cu);
}

static void TestWatch(){
    UpdateWatch w;w.put=20;
    w.Feed(0,0,0x070000,0,0,0,0,0);
    w.Feed(900,20,0x0b0000,0x2,0,0,0x10,0x1000);
    w.Feed(1900,20,0x0b0000,0,1,0,0,0);
    assert(w.samples==3&&w.getAtUs==900&&w.nstates==2&&w.states[0]==7&&w.states[1]==0xb);
    assert(w.orCtrlDisp==2&&w.orExcOther==1&&w.orSuperStat==0x10&&w.orDispatch==0x1000);
    JsonBuf<512> j;w.Json(j);
    assert(!strcmp(j.t,",\"watch\":{\"samples\":3,\"put\":\"0x14\",\"get\":\"0x14\",\"get_reached_put_us\":900,\"core_states\":[\"0x7\",\"0xb\"],"
                       "\"ctrl_disp_or\":\"0x2\",\"exc_other_or\":\"0x1\",\"core_exc_or\":\"0x0\",\"super_stat_or\":\"0x10\",\"dispatch_or\":\"0x1000\"}"));
    UpdateWatch n;n.put=20;n.Feed(0,0,0,0,0,0,0,0);JsonBuf<512> m;n.Json(m);assert(strstr(m.t,"\"get_reached_put_us\":null"));
}

int main(){
    TestIds();TestLayout();TestParams();TestCorePush();TestParse();TestPrereq();TestFree();TestSnap();TestJson();TestWatch();
    printf("test_nv_disp_rm: ok\n");
    return 0;
}
