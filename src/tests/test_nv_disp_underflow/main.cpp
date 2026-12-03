// Host test for nv_disp_underflow.h: the NV5070 RG underflow / IMP control layouts
// (open-gpu-kernel-modules 570.144), the driver's running totals and the JSON lines.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nv_disp_underflow.h"
using namespace brook::nvdisp;

static void TestLayouts(){
    static_assert(kRmGetRgUnderflowProp==0x50700203&&kRmSetRgUnderflowProp==0x50700204&&kRmImpSetGetParameter==0x50700118);
    // Words in ABI order: base.subdeviceIndex, head, enable, underflow, epfifoUnderflow, mode.
    const RmUnderflowProp s=UnderflowSet(1,kUnderflowModeRed);uint32_t w[6];memcpy(w,&s,sizeof(w));
    assert(w[0]==0&&w[1]==1&&w[2]==1&&w[3]==0&&w[4]==0&&w[5]==1);
    const RmUnderflowProp g=UnderflowGet(0);memcpy(w,&g,sizeof(w));for(uint32_t x:w)assert(x==0);
    // base, index, pstateApi (UNDEFINED), head, operation (GET), value.
    const RmImpParam i=ImpGet(kImpIndexMclkSwitch,1);memcpy(w,&i,sizeof(w));
    assert(w[0]==0&&w[1]==7&&w[2]==0&&w[3]==1&&w[4]==0&&w[5]==0);
    assert(!strcmp(UnderflowModeName(0),"repeat")&&!strcmp(UnderflowModeName(1),"red")&&!strcmp(UnderflowModeName(5),"other"));
}
static void TestTotals(){
    UnderflowTotals t;
    t.h[0].Fold(true,0,RmUnderflowProp{0,0,1,1,0,0});
    t.h[0].Fold(true,0,RmUnderflowProp{0,0,1,0,0,0});
    t.h[0].Fold(true,0,RmUnderflowProp{0,0,1,1,1,0});
    t.h[0].Fold(false,0x1f,RmUnderflowProp{});
    assert(t.h[0].reads==3&&t.h[0].detected==2&&t.h[0].epfifo==1&&t.h[0].errors==1&&!t.h[0].lastOk&&t.h[0].lastStatus==0x1f);
    assert(t.h[0].last.epfifoUnderflow==1);   // a failed GET keeps the last good reading
    JsonBuf<512> j;UnderflowHeadJson(j,0,t.h[0]);
    assert(!strcmp(j.t,"{\"head\":0,\"ok\":0,\"status\":\"0x1f\",\"reads\":3,\"total\":2,\"epfifo_total\":1,\"errors\":1}"));
    t.h[1].Fold(true,0,RmUnderflowProp{0,1,1,1,0,1});
    JsonBuf<512> k;UnderflowHeadJson(k,1,t.h[1]);
    assert(!strcmp(k.t,"{\"head\":1,\"ok\":1,\"status\":\"0x0\",\"enabled\":1,\"underflow\":1,\"epfifo_underflow\":0,"
                       "\"mode\":\"red\",\"reads\":1,\"total\":1,\"epfifo_total\":0,\"errors\":0}"));
    t.watch=true;t.polls=7;t.pollSkips=2;
    JsonBuf<512> s;UnderflowTotalsJson(s,t);
    assert(!strcmp(s.t,"{\"nv_display\":\"stats_underflow\",\"watch\":1,\"auto\":1,\"polls\":7,\"poll_skips\":2,\"heads\":["
                       "{\"head\":0,\"reads\":3,\"total\":2,\"epfifo_total\":1,\"errors\":1},"
                       "{\"head\":1,\"reads\":1,\"total\":1,\"epfifo_total\":0,\"errors\":0}]}\n"));
}
static void TestImpJson(){
    JsonBuf<256> j;ImpMclkJson(j,1,true,0,0xd);
    assert(!strcmp(j.t,"{\"head\":1,\"ok\":1,\"status\":\"0x0\",\"value\":\"0xd\",\"possible\":1,\"override_mempool\":0,\"mid_watermark\":1,\"dwcf\":1}"));
    JsonBuf<256> e;ImpMclkJson(e,0,false,0x56,0);
    assert(!strcmp(e.t,"{\"head\":0,\"ok\":0,\"status\":\"0x56\"}"));
}
static void TestTruncation(){
    JsonBuf<8> j;j.raw("0123456789");j.dec(12345);j.hex(0xabc);
    assert(j.n==6&&!strcmp(j.t,"012345"));
}
static void TestAutoPolicy(){
    // SET: only with auto on, a live head not yet enabled, and 5 s since the last try.
    assert(UnderflowSetDue(true,1,0,false,100,0));            // first try at once
    assert(!UnderflowSetDue(false,1,0,false,100,0));          // marker: off
    assert(!UnderflowSetDue(true,0,0,false,100,0));           // no live head
    assert(!UnderflowSetDue(true,1,1,true,99999,0));          // every live head already set
    assert(!UnderflowSetDue(true,1,0,true,4999,0)&&UnderflowSetDue(true,1,0,true,5000,0));   // retry gap
    assert(UnderflowSetDue(true,3,1,true,5000,0));            // second head came up later
    assert(!UnderflowSetDue(true,1,3,true,99999,0));          // enabled bit of a gone head does not matter
    UnderflowTotals t;t.h[0].NoteSet(kUnderflowModeRed);t.h[1].NoteSet(kUnderflowModeRed);
    assert(t.EnabledMask()==3);t.HeadsGone(1);assert(t.EnabledMask()==1&&t.h[1].everSet);   // head 1 left: needs a new SET
    assert(UnderflowSetDue(t.AutoOn(),3,t.EnabledMask(),true,5000,0));
    t.markerOff=true;assert(!t.AutoOn()&&!UnderflowSetDue(t.AutoOn(),3,0,false,0,0));
    // Cadence: automatic 5 s, `watch on` every hook call, nothing with the marker and no watch.
    assert(UnderflowPollPeriodMs(true,false)==5000&&UnderflowPollPeriodMs(true,true)==kWatchPollMs);
    assert(UnderflowPollPeriodMs(false,true)==kWatchPollMs&&UnderflowPollPeriodMs(false,false)==0);
    assert(UnderflowPollDue(5000,false,0,0));                 // first poll at once
    assert(!UnderflowPollDue(5000,true,4000,0));              // 1 s hook ticks do not poll
    assert(UnderflowPollDue(5000,true,4750,0)&&UnderflowPollDue(5000,true,5000,0));   // early tick tolerated
    assert(UnderflowPollDue(kWatchPollMs,true,1000,0)&&!UnderflowPollDue(0,true,99999,0));
    // Log: one line per head per 10 s; the totals stay exact.
    UnderflowLog l;assert(UnderflowLogDue(l,5000));assert(!UnderflowLogDue(l,14999));
    assert(UnderflowLogDue(l,15000)&&!UnderflowLogDue(l,24999));
    UnderflowHead h;for(int i=0;i<50;++i){h.Fold(true,0,RmUnderflowProp{0,0,1,1,0,1});h.NoteFound(5000+i);UnderflowLogDue(h.log,5000+i);}
    assert(h.detected==50&&h.lastMs==5049&&h.log.lastMs==5000);
}
static void TestSnapshot(){
    UnderflowTotals t;
    t.h[0].Fold(true,0,RmUnderflowProp{0,0,1,1,0,1});t.h[0].Fold(true,0,RmUnderflowProp{0,0,1,0,1,1});
    t.h[0].NoteSet(kUnderflowModeRed);t.h[0].NoteFound(12000);
    const UnderflowSnap s=UnderflowTake(t,42500);
    JsonBuf<768> j;UnderflowSnapJson(j,s);
    assert(!strcmp(j.t,"{\"auto\":1,\"watch\":0,\"heads\":["
        "{\"head\":0,\"total\":1,\"epfifo_total\":1,\"last_age_s\":30,\"mode\":\"red\",\"enabled\":1},"
        "{\"head\":1,\"total\":0,\"epfifo_total\":0,\"last_age_s\":null,\"mode\":\"none\",\"enabled\":0}]}"));
}
static void TestCachedHead(){
    UnderflowHead h;
    JsonBuf<512> fresh;
    UnderflowHeadJson(fresh,0,h,true,0,1);
    assert(strstr(fresh.t,R"("valid":0,"sample_ms":null)"));
    assert(!strstr(fresh.t,R"("underflow":)"));

    h.NoteRead(true,0,RmUnderflowProp{0,0,1,1,0,kUnderflowModeRed},2000,1);
    assert(h.SampleFresh(2000,1)&&h.SampleFresh(12000,1));
    assert(!h.SampleFresh(12001,1)&&!h.SampleFresh(1999,1)&&!h.SampleFresh(2100,2));
    JsonBuf<512> ready;
    UnderflowHeadJson(ready,0,h,true,2500,1);
    assert(strstr(ready.t,R"("valid":1,"sample_ms":2000)"));
    assert(strstr(ready.t,R"("underflow":1)")&&strstr(ready.t,R"("reads":1)"));

    h.InvalidateSample();
    assert(!h.SampleFresh(2500,1));
    h.NoteRead(true,0,RmUnderflowProp{0,0,1,0,0,kUnderflowModeRed},2500,1);
    assert(h.SampleFresh(2500,1));
    h.NoteRead(false,kRmStatusNoRm,{},2501,1);
    JsonBuf<512> failed;
    UnderflowHeadJson(failed,0,h,true,2502,1);
    assert(strstr(failed.t,R"("valid":0,"sample_ms":2500)"));
    assert(!strstr(failed.t,R"("underflow":)")&&strstr(failed.t,R"("total":1)"));
    assert(h.detected==1&&h.reads==2&&h.errors==1);
}
int main(){
    TestCachedHead();
    TestAutoPolicy();TestSnapshot();
    TestLayouts();TestTotals();TestImpJson();TestTruncation();
    puts("test_nv_disp_underflow: ok");return 0;
}
