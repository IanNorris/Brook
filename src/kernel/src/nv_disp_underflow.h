#pragma once
// RTX 2080 display underflow diagnostics (29 Nov: one-frame flat bands with two 4K heads,
// correlated with GSP-RM's own perf-state changes). Pure: the RM control layouts, the
// running totals and the JSON lines `nv-disp underflow` / `nv-disp imp` print; the RPCs
// themselves are in nv_gsp_live.cpp (NvGspDispControlLocked).
//
// ABI from open-gpu-kernel-modules 570.144 (checked against a local 570.144 tree, 29 Nov):
//   ctrl5070base.h  NV5070_CTRL_CMD_BASE_PARAMS { NvU32 subdeviceIndex; }
//   ctrl5070rg.h    NV5070_CTRL_CMD_UNDERFLOW_PARAMS { head, enable, underflow, epfifoUnderflow,
//                   mode }, GET/SET_RG_UNDERFLOW_PROP 0x50700203/0x50700204 { base;
//                   underflowParams; }. GET clears the latched underflow ("GET_RG function
//                   automatically clears the underflow"). mode REPEAT 0 (repeat the last
//                   pixel: a flat band), RED 1.
//   ctrl5070chnc.h  NV5070_CTRL_CMD_IMP_SET_GET_PARAMETER 0x50700118 { base, index, pstateApi,
//                   head, operation, value }; operation GET 0; index IMP_ENABLE 1 (GET only),
//                   MCLK_SWITCH_FEATURE_OUTPUTS 7 (GET only; value bits POSSIBLE 0,
//                   OVERRIDE_MEMPOOL 1, MID_WATERMARK 2, DWCF 3); pstateApi must be
//                   NV2080_CTRL_PERF_PSTATES_UNDEFINED (0) for these indices.
//   g_disp_objs_nvoc.c: all three are exported DispObject methods; clc570.h NVC570_DISPLAY.
//   nouveau r535 disp oneinit allocates the root display object as (class << 16) with no params.
#include <stdint.h>
#include <stddef.h>

namespace brook::nvdisp {

constexpr uint32_t kRmDispClass=0xc570, kRmDispObject=0xc5700000; // NVC570_DISPLAY, nouveau's handle
constexpr uint32_t kRmGetRgUnderflowProp=0x50700203, kRmSetRgUnderflowProp=0x50700204;
constexpr uint32_t kRmImpSetGetParameter=0x50700118;
constexpr uint32_t kUnderflowModeRepeat=0, kUnderflowModeRed=1;
constexpr uint32_t kImpGet=0, kImpIndexEnable=1, kImpIndexMclkSwitch=7;
// Status words the driver reports besides RM's own NV_STATUS: RM not up, a command outside the
// allow-list, a cmdq/msgq transport failure (| QStatus).
constexpr uint32_t kRmStatusNoRm=0xffffffff, kRmStatusRefused=0xfffffffe, kRmStatusTransport=0x80000000;

struct RmUnderflowProp{uint32_t subdevice,head,enable,underflow,epfifoUnderflow,mode;};
static_assert(sizeof(RmUnderflowProp)==24&&offsetof(RmUnderflowProp,head)==4&&offsetof(RmUnderflowProp,mode)==20,
              "NV5070_CTRL_CMD_GET/SET_RG_UNDERFLOW_PROP_PARAMS");
struct RmImpParam{uint32_t subdevice,index,pstateApi,head,operation,value;};
static_assert(sizeof(RmImpParam)==24&&offsetof(RmImpParam,head)==12&&offsetof(RmImpParam,value)==20,
              "NV5070_CTRL_IMP_SET_GET_PARAMETER_PARAMS");

// SET: enable reporting with `mode`; underflow = CLEAR_UNDERFLOW_NO as ctrl5070rg.h recommends.
inline RmUnderflowProp UnderflowSet(uint32_t head,uint32_t mode){return {0,head,1,0,0,mode};}
inline RmUnderflowProp UnderflowGet(uint32_t head){return {0,head,0,0,0,0};}
inline RmImpParam ImpGet(uint32_t index,uint32_t head){return {0,index,0,head,kImpGet,0};}
inline const char* UnderflowModeName(uint32_t m){return m==kUnderflowModeRepeat?"repeat":m==kUnderflowModeRed?"red":"other";}

// Running totals per head, kept by the driver across reads (each GET clears RM's latch).
constexpr uint32_t kUnderflowHeads=2;
struct UnderflowHead{
    uint64_t reads=0,errors=0,detected=0,epfifo=0; // detected/epfifo: GETs that saw the latch set
    uint32_t lastStatus=0;bool lastOk=false;RmUnderflowProp last{};
    void Fold(bool ok,uint32_t status,const RmUnderflowProp& p){
        lastOk=ok;lastStatus=status;if(!ok){++errors;return;}
        ++reads;last=p;if(p.underflow)++detected;if(p.epfifoUnderflow)++epfifo;}
};
struct UnderflowTotals{UnderflowHead h[kUnderflowHeads]{};uint64_t polls=0,pollSkips=0;bool watch=false;};

// Bounded JSON line builder (truncates, never overflows).
template<uint32_t N> struct JsonBuf{
    char t[N];uint32_t n=0;
    JsonBuf(){t[0]=0;}
    void raw(const char* x){while(*x&&n+2<N)t[n++]=*x++;t[n]=0;}
    void dec(uint64_t v){char d[21];int k=0;do{d[k++]=char('0'+v%10);v/=10;}while(v);while(k&&n+2<N)t[n++]=d[--k];t[n]=0;}
    void hex(uint64_t v){raw("\"0x");char d[17];int k=0;do{d[k++]="0123456789abcdef"[v&15];v>>=4;}while(v);while(k&&n+2<N)t[n++]=d[--k];t[n]=0;raw("\"");}
    void kd(const char* k,uint64_t v){raw(",\"");raw(k);raw("\":");dec(v);}
    void kh(const char* k,uint64_t v){raw(",\"");raw(k);raw("\":");hex(v);}
    void ks(const char* k,const char* v){raw(",\"");raw(k);raw("\":\"");raw(v);raw("\"");}
};
// One head of the `underflow` status: what the last GET returned (underflow/epfifo are "since
// the previous read") plus the driver's running totals.
template<uint32_t N> inline void UnderflowHeadJson(JsonBuf<N>& j,uint32_t head,const UnderflowHead& u){
    j.raw("{\"head\":");j.dec(head);j.kd("ok",u.lastOk?1:0);j.kh("status",u.lastStatus);
    if(u.lastOk){j.kd("enabled",u.last.enable?1:0);j.kd("underflow",u.last.underflow?1:0);
        j.kd("epfifo_underflow",u.last.epfifoUnderflow?1:0);j.ks("mode",UnderflowModeName(u.last.mode));}
    j.kd("reads",u.reads);j.kd("total",u.detected);j.kd("epfifo_total",u.epfifo);j.kd("errors",u.errors);j.raw("}");
}
// Totals only (the `driver desktop stats` record: no RM control on that path).
template<uint32_t N> inline void UnderflowTotalsJson(JsonBuf<N>& j,const UnderflowTotals& t){
    j.raw("{\"nv_display\":\"stats_underflow\"");j.kd("watch",t.watch?1:0);j.kd("polls",t.polls);j.kd("poll_skips",t.pollSkips);j.raw(",\"heads\":[");
    for(uint32_t h=0;h<kUnderflowHeads;++h){if(h)j.raw(",");j.raw("{\"head\":");j.dec(h);j.kd("reads",t.h[h].reads);
        j.kd("total",t.h[h].detected);j.kd("epfifo_total",t.h[h].epfifo);j.kd("errors",t.h[h].errors);j.raw("}");}
    j.raw("]}\n");
}
// MCLK_SWITCH_FEATURE_OUTPUTS value fields (ctrl5070chnc.h: POSSIBLE and OVERRIDE_MEMPOOL are
// not head-specific; MID_WATERMARK and DWCF are per head).
template<uint32_t N> inline void ImpMclkJson(JsonBuf<N>& j,uint32_t head,bool ok,uint32_t status,uint32_t v){
    j.raw("{\"head\":");j.dec(head);j.kd("ok",ok?1:0);j.kh("status",status);
    if(ok){j.kh("value",v);j.kd("possible",v&1);j.kd("override_mempool",(v>>1)&1);j.kd("mid_watermark",(v>>2)&1);j.kd("dwcf",(v>>3)&1);}
    j.raw("}");
}

} // namespace brook::nvdisp
