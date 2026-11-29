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
    assert(!strcmp(s.t,"{\"nv_display\":\"stats_underflow\",\"watch\":1,\"polls\":7,\"poll_skips\":2,\"heads\":["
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
int main(){
    TestLayouts();TestTotals();TestImpJson();TestTruncation();
    puts("test_nv_disp_underflow: ok");return 0;
}
