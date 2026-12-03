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

// Automatic defaults (30 Nov): with the display presenter and GSP-RM up the driver sets mode RED
// (enable=1) on every live head and polls the latch itself, unless /etc/nv-disp-underflow-off.
// The hook is called about once a second from the RM event drainer; these decide what it does.
constexpr uint64_t kAutoRetryMs=5000;   // between SET attempts while a live head is still unset
constexpr uint64_t kAutoPollMs=5000;    // automatic latch read per live head (each is an RM round trip)
constexpr uint64_t kWatchPollMs=1;      // `watch on`: every hook call (about 1 s)
constexpr uint64_t kPollSlackMs=250;    // the hook's ~1 s tick may land early
constexpr uint64_t kLogGapMs=10000;     // at most one underflow log line per head per this
inline bool UnderflowSetDue(bool autoOn,uint32_t live,uint32_t enabled,bool tried,uint64_t now,uint64_t lastTry){
    return autoOn&&(live&~enabled)&&(!tried||now-lastTry>=kAutoRetryMs);}
inline uint64_t UnderflowPollPeriodMs(bool autoOn,bool watch){return watch?kWatchPollMs:autoOn?kAutoPollMs:0;}   // 0: no poll
inline bool UnderflowPollDue(uint64_t period,bool polled,uint64_t now,uint64_t last){
    return period&&(!polled||now-last+kPollSlackMs>=period);}
struct UnderflowLog{uint64_t lastMs=0;bool any=false;};
inline bool UnderflowLogDue(UnderflowLog& l,uint64_t now){
    if(l.any&&now-l.lastMs<kLogGapMs)return false;l.any=true;l.lastMs=now;return true;}

// Running totals per head, kept by the driver across reads (each GET clears RM's latch).
constexpr uint32_t kUnderflowHeads=2;
struct UnderflowHead{
    uint64_t reads=0,errors=0,detected=0,epfifo=0; // detected/epfifo: GETs that saw the latch set
    uint32_t lastStatus=0;bool lastOk=false;RmUnderflowProp last{};
    bool enabled=false,everSet=false;uint32_t mode=0;   // what we last SET (cleared when the head is not live)
    uint64_t lastMs=0;bool seen=false;UnderflowLog log;  // when a poll last found an underflow
    uint64_t sampleMs=0;uint32_t sampledUp=0;  // most recent successful GET and head generation
    void Fold(bool ok,uint32_t status,const RmUnderflowProp& p){
        lastOk=ok;lastStatus=status;if(!ok){++errors;return;}
        ++reads;last=p;if(p.underflow)++detected;if(p.epfifoUnderflow)++epfifo;}
    void NoteRead(bool ok,uint32_t status,const RmUnderflowProp& p,uint64_t now,uint32_t up){
        Fold(ok,status,p);if(ok){sampleMs=now;sampledUp=up;}
    }
    void InvalidateSample(){lastOk=false;}
    bool SampleFresh(uint64_t now,uint32_t up)const{
        return lastOk && sampledUp==up && now>=sampleMs && now-sampleMs<=2*kAutoPollMs;
    }
    void NoteSet(uint32_t m){enabled=everSet=true;mode=m;}
    void NoteFound(uint64_t now){seen=true;lastMs=now;}
};
struct UnderflowTotals{UnderflowHead h[kUnderflowHeads]{};uint64_t polls=0,pollSkips=0;bool watch=false;
    bool markerOff=false;                     // /etc/nv-disp-underflow-off
    bool tried=false,polled=false;uint64_t lastTryMs=0,lastPollMs=0;uint32_t setFails=0;
    bool AutoOn()const{return !markerOff;}
    uint32_t EnabledMask()const{uint32_t m=0;for(uint32_t i=0;i<kUnderflowHeads;++i)if(h[i].enabled)m|=1u<<i;return m;}
    void HeadsGone(uint32_t live){for(uint32_t i=0;i<kUnderflowHeads;++i)if(!(live>>i&1))h[i].enabled=false;}
};
// What /proc/brook_gpu and `nv-gsp perf status` print: the totals above, no RM control.
struct UnderflowSnapHead{uint64_t total=0,epfifo=0,lastMs=0;bool seen=false,enabled=false,everSet=false;uint32_t mode=0;};
struct UnderflowSnap{UnderflowSnapHead h[kUnderflowHeads];bool autoOn=false,watch=false;uint64_t nowMs=0;};
inline UnderflowSnap UnderflowTake(const UnderflowTotals& t,uint64_t nowMs){
    UnderflowSnap s;s.autoOn=t.AutoOn();s.watch=t.watch;s.nowMs=nowMs;
    for(uint32_t i=0;i<kUnderflowHeads;++i){const auto& u=t.h[i];
        s.h[i]={u.detected,u.epfifo,u.lastMs,u.seen,u.enabled,u.everSet,u.mode};}
    return s;
}
inline uint64_t UnderflowAgeS(const UnderflowSnapHead& h,uint64_t nowMs){return nowMs>=h.lastMs?(nowMs-h.lastMs)/1000:0;}
inline const char* UnderflowSnapMode(const UnderflowSnapHead& h){return h.everSet?UnderflowModeName(h.mode):"none";}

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
template<uint32_t N> inline void UnderflowHeadJson(JsonBuf<N>& j,uint32_t head,const UnderflowHead& u,
                                                    bool cached=false,uint64_t now=0,uint32_t up=0){
    const bool valid=cached?u.SampleFresh(now,up):u.lastOk;
    j.raw("{\"head\":");j.dec(head);j.kd("ok",valid?1:0);j.kh("status",u.lastStatus);
    if(cached){
        j.kd("valid",valid?1:0);
        if(u.reads)j.kd("sample_ms",u.sampleMs);else j.raw(",\"sample_ms\":null");
    }
    if(valid){j.kd("enabled",u.last.enable?1:0);j.kd("underflow",u.last.underflow?1:0);
        j.kd("epfifo_underflow",u.last.epfifoUnderflow?1:0);j.ks("mode",UnderflowModeName(u.last.mode));}
    j.kd("reads",u.reads);j.kd("total",u.detected);j.kd("epfifo_total",u.epfifo);j.kd("errors",u.errors);j.raw("}");
}
// Totals only (the `driver desktop stats` record: no RM control on that path).
template<uint32_t N> inline void UnderflowTotalsJson(JsonBuf<N>& j,const UnderflowTotals& t){
    j.raw("{\"nv_display\":\"stats_underflow\"");j.kd("watch",t.watch?1:0);j.kd("auto",t.AutoOn()?1:0);j.kd("polls",t.polls);j.kd("poll_skips",t.pollSkips);j.raw(",\"heads\":[");
    for(uint32_t h=0;h<kUnderflowHeads;++h){if(h)j.raw(",");j.raw("{\"head\":");j.dec(h);j.kd("reads",t.h[h].reads);
        j.kd("total",t.h[h].detected);j.kd("epfifo_total",t.h[h].epfifo);j.kd("errors",t.h[h].errors);j.raw("}");}
    j.raw("]}\n");
}
// The `underflow` object of `perf status`: {"auto","watch","heads":[{head,total,epfifo_total,last_age_s|null,mode,enabled}]}.
template<uint32_t N> inline void UnderflowSnapJson(JsonBuf<N>& j,const UnderflowSnap& s){
    j.raw("{\"auto\":");j.dec(s.autoOn?1:0);j.kd("watch",s.watch?1:0);j.raw(",\"heads\":[");
    for(uint32_t i=0;i<kUnderflowHeads;++i){const auto& h=s.h[i];if(i)j.raw(",");
        j.raw("{\"head\":");j.dec(i);j.kd("total",h.total);j.kd("epfifo_total",h.epfifo);
        if(h.seen)j.kd("last_age_s",UnderflowAgeS(h,s.nowMs));else j.raw(",\"last_age_s\":null");
        j.ks("mode",UnderflowSnapMode(h));j.kd("enabled",h.enabled?1:0);j.raw("}");}
    j.raw("]}");
}
// MCLK_SWITCH_FEATURE_OUTPUTS value fields (ctrl5070chnc.h: POSSIBLE and OVERRIDE_MEMPOOL are
// not head-specific; MID_WATERMARK and DWCF are per head).
template<uint32_t N> inline void ImpMclkJson(JsonBuf<N>& j,uint32_t head,bool ok,uint32_t status,uint32_t v){
    j.raw("{\"head\":");j.dec(head);j.kd("ok",ok?1:0);j.kh("status",status);
    if(ok){j.kh("value",v);j.kd("possible",v&1);j.kd("override_mempool",(v>>1)&1);j.kd("mid_watermark",(v>>2)&1);j.kd("dwcf",(v>>3)&1);}
    j.raw("}");
}

} // namespace brook::nvdisp
