#pragma once
// RM-owned display, phase 0 (notes render/rm-display-design.md, work piece 8): the pure part of
// the `bridge hardware nv-disp rm ...` spike verbs. Each verb is one reversible RM step on an
// /etc/nv-disp-rm boot (firmware picture kept, no direct channels), printing one JSON object with
// the RM status of every call and a before/after register snapshot, so a blank or a fault can be
// pinned on exactly one call. The RPCs are in nv_gsp_live.cpp (NvGspDispRmCallLocked), the verbs
// in nv_disp_live.cpp; this header has no kernel dependencies (host test test_nv_disp_rm).
//
// ABI: NVIDIA open-gpu-kernel-modules 570.144. H = src/common/sdk/nvidia/inc; every size below is
// also pinned by src/nvidia/interface/gsp_abi_check.c (the GSP ABI the release keeps stable for
// nouveau), cited as A:<line>.
// Order and arguments: nouveau v6.14 nvkm/engine/disp/r535.c (R) and the newer r570 rm code
// (N = nvkm/subdev/gsp/rm/r570/disp.c); NVIDIA's own CPU-side display RM in the same tree
// (K = src/nvidia/src/kernel/gpu/disp/...). Where nouveau 535 and the 570.144 header differ, the
// header (and nouveau r570, which follows it) wins: see ChannelPushbuffer and ChannelDmaAlloc.
#include <stdint.h>
#include <stddef.h>
#include "nv_disp_plan.h"
#include "nv_disp_underflow.h"   // JsonBuf

namespace brook::nvdisp::rmd {

// ------------------------------------------------------------------ handles
// Our own client, as nouveau's display has (R oneinit 1471: nvkm_gsp_client_device_ctor).
// nouveau's handle scheme (rm/handles.h): client 0xc1d00000|id, device 0xde1d0000, subdevice
// 0x5d1d0000, display common 0x00730000; root (class << 16) (R disp_init 1428); channel
// (class << 16) | instance (N dmac_alloc). id 0xd000 is clear of the M2/M4 clients 0xc1d0b5..b8.
constexpr uint32_t kClient=0xc1d0d000, kDevice=0xde1d0000, kSubdevice=0x5d1d0000;
constexpr uint32_t kCommon=0x00730000, kRoot=0xc5700000, kCore=0xc57d0000;
// RAMHT client field for later phases (R dmac_bind 159: client & 0x3fff).
constexpr uint32_t kRamhtClient=kClient&0x3fff;

// ------------------------------------------------------------------ classes
constexpr uint32_t kClassRoot=0x0000;       // NV01_ROOT            H class/cl0000.h:42
constexpr uint32_t kClassDevice=0x0080;     // NV01_DEVICE_0        H class/cl0080.h:36
constexpr uint32_t kClassSubdevice=0x2080;  // NV20_SUBDEVICE_0     H class/cl2080.h:36
constexpr uint32_t kClassCommon=0x0073;     // NV04_DISPLAY_COMMON  H class/cl0073.h:32
constexpr uint32_t kClassDisp=0xc570;       // NVC570_DISPLAY       H class/clc570.h:32
constexpr uint32_t kClassCore=0xc57d;       // NVC57D_CORE_CHANNEL_DMA H class/clc57d.h:32

// ------------------------------------------------------------------ controls
// On RM's internal subdevice (nouveau: gsp->internal.device.subdevice):
constexpr uint32_t kCmdGetStaticInfo=0x20800a01;     // H ctrl/ctrl2080/ctrl2080internal.h:68
constexpr uint32_t kCmdWriteInstMem=0x20800a49;      // H ctrl/ctrl2080/ctrl2080internal.h:868
constexpr uint32_t kCmdChannelPushbuffer=0x20800a58; // H ctrl/ctrl2080/ctrl2080internal.h:1363
// On NV04_DISPLAY_COMMON:
constexpr uint32_t kCmdGetNumHeads=0x730102;         // H ctrl/ctrl0073/ctrl0073system.h:131
constexpr uint32_t kCmdGetSupported=0x730107;        // H ctrl/ctrl0073/ctrl0073system.h:310
constexpr uint32_t kCmdGetConnectState=0x730108;     // H ctrl/ctrl0073/ctrl0073system.h:392
constexpr uint32_t kCmdGetActive=0x73010c;           // H ctrl/ctrl0073/ctrl0073system.h:646
constexpr uint32_t kCmdGetEdidV2=0x730245;           // H ctrl/ctrl0073/ctrl0073specific.h:145
constexpr uint32_t kCmdGetAllHeadMask=0x730287;      // H ctrl/ctrl0073/ctrl0073specific.h:707
constexpr uint32_t kCmdOrGetInfo=0x73028b;           // H ctrl/ctrl0073/ctrl0073specific.h:1076
constexpr uint32_t kCmdSetManualDp=0x731365;         // H ctrl/ctrl0073/ctrl0073dp.h:1596

// Memory and aperture enums: ADDR_FBMEM 2 (src/nvidia/generated/g_mem_desc_nvoc.h:114),
// NV_MEMORY_WRITECOMBINED 2 (src/nvidia/interface/gsp_abi_check.c:1812), PBTARGETAPERTURE
// PHYS_NVM 1 (src/nvidia/generated/g_kern_disp_nvoc.h:1141-1147), PB_SIZE_4KB 0 (H nvos.h:2476).
constexpr uint32_t kAddrFbmem=2, kMemWriteCombined=2, kApertureNvm=1, kPbSize4k=0;

// ------------------------------------------------------------------ parameter structs
// Allocation parameters (H class/cl0000.h:47-52, cl0080.h:52-64, cl2080.h:43-45).
struct ClientAlloc{uint32_t hClient,processID;char processName[100];uint32_t pad;uint64_t pOsPidInfo;};
static_assert(sizeof(ClientAlloc)==0x78&&offsetof(ClientAlloc,pOsPidInfo)==0x70,"NV0000_ALLOC_PARAMETERS");
struct DeviceAlloc{uint32_t deviceId,hClientShare,hTargetClient,hTargetDevice,flags,pad0;
    uint64_t vaSpaceSize,vaStartInternal,vaLimitInternal;uint32_t vaMode,pad1;};
static_assert(sizeof(DeviceAlloc)==0x38&&offsetof(DeviceAlloc,vaMode)==0x30,"NV0080_ALLOC_PARAMETERS");
struct SubdeviceAlloc{uint32_t subDeviceId;};
static_assert(sizeof(SubdeviceAlloc)==4,"NV2080_ALLOC_PARAMETERS");

// H ctrl2080internal.h:872-877; A:1203-1207.
struct WriteInstMem{uint64_t instMemPhysAddr,instMemSize;uint32_t instMemAddrSpace,instMemCpuCacheAttr;};
static_assert(sizeof(WriteInstMem)==24&&offsetof(WriteInstMem,instMemAddrSpace)==16&&
              offsetof(WriteInstMem,instMemCpuCacheAttr)==20,"NV2080_CTRL_INTERNAL_DISPLAY_WRITE_INST_MEM_PARAMS");
// H ctrl2080internal.h:1367-1378; A:1177-1187. pbTargetAperture, channelPBSize and subDeviceId
// are not in nouveau 535's copy (R chan_push 81); the 570.144 header has them and nouveau r570
// sets aperture PHYS_NVM for VRAM and subDeviceId BIT(0) (N set_pushbuf 35-75), as does
// NVIDIA's own kernel side (K disp_channel.c:812-851, arch/v03/kern_disp_0300.c:406-430).
struct ChannelPushbuffer{uint32_t addressSpace,pad0;uint64_t physicalAddr,limit;uint32_t cacheSnoop,hclass,channelInstance;
    uint8_t valid,pad1[3];uint32_t pbTargetAperture,channelPBSize,subDeviceId,pad2;};
static_assert(sizeof(ChannelPushbuffer)==56&&offsetof(ChannelPushbuffer,physicalAddr)==8&&offsetof(ChannelPushbuffer,limit)==16&&
              offsetof(ChannelPushbuffer,cacheSnoop)==24&&offsetof(ChannelPushbuffer,hclass)==28&&
              offsetof(ChannelPushbuffer,channelInstance)==32&&offsetof(ChannelPushbuffer,valid)==36&&
              offsetof(ChannelPushbuffer,pbTargetAperture)==40&&offsetof(ChannelPushbuffer,channelPBSize)==44&&
              offsetof(ChannelPushbuffer,subDeviceId)==48,"NV2080_CTRL_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER_PARAMS");
// H nvos.h:2483-2500; A:1592-1600. subDeviceId: 570.144 field, BIT(0) as nouveau r570 (N dmac_alloc 19-31).
struct ChannelDmaAlloc{uint32_t channelInstance,hObjectBuffer,hObjectNotify,offset;uint64_t pControl;
    uint32_t flags,channelPBSize,subDeviceId,pad;};
static_assert(sizeof(ChannelDmaAlloc)==40&&offsetof(ChannelDmaAlloc,pControl)==16&&offsetof(ChannelDmaAlloc,flags)==24&&
              offsetof(ChannelDmaAlloc,channelPBSize)==28&&offsetof(ChannelDmaAlloc,subDeviceId)==32,
              "NV50VAIO_CHANNELDMA_ALLOCATION_PARAMETERS");
// H ctrl2080internal.h:72-83; A:1190-1200.
struct StaticInfo{uint32_t feHwSysCap,windowPresentMask;uint8_t bFbRemapperEnabled,pad0[3];
    uint32_t numHeads,i2cPort,internalDispActiveMask,embeddedDisplayPortMask;
    uint8_t bExternalMuxSupported,bInternalMuxSupported,pad1[2];uint32_t numDispChannels;};
static_assert(sizeof(StaticInfo)==36&&offsetof(StaticInfo,numHeads)==12&&offsetof(StaticInfo,bExternalMuxSupported)==28&&
              offsetof(StaticInfo,numDispChannels)==32,"NV2080_CTRL_INTERNAL_DISPLAY_GET_STATIC_INFO_PARAMS");
struct NumHeads{uint32_t subDeviceInstance,flags,numHeads;};          // H ctrl0073system.h:135-139; A:976-979
static_assert(sizeof(NumHeads)==12,"NV0073_CTRL_SYSTEM_GET_NUM_HEADS_PARAMS");
struct Supported{uint32_t subDeviceInstance,displayMask,displayMaskDDC;}; // H ctrl0073system.h:314-318; A:982-985
static_assert(sizeof(Supported)==12,"NV0073_CTRL_SYSTEM_GET_SUPPORTED_PARAMS");
struct ConnectState{uint32_t subDeviceInstance,flags,displayMask,retryTimeMs;}; // H ctrl0073system.h:396-401; A:969-973
static_assert(sizeof(ConnectState)==16&&offsetof(ConnectState,displayMask)==8,"NV0073_CTRL_SYSTEM_GET_CONNECT_STATE_PARAMS");
struct Active{uint32_t subDeviceInstance,head,flags,displayId;};        // H ctrl0073system.h:650-655; A:962-966
static_assert(sizeof(Active)==16&&offsetof(Active,displayId)==12,"NV0073_CTRL_SYSTEM_GET_ACTIVE_PARAMS");
struct AllHeadMask{uint32_t subDeviceInstance,headMask;};               // H ctrl0073specific.h:711-714; A:872-874
static_assert(sizeof(AllHeadMask)==8,"NV0073_CTRL_SPECIFIC_GET_ALL_HEAD_MASK_PARAMS");
// H ctrl0073specific.h:1080-1094; A:905-918.
struct OrInfo{uint32_t subDeviceInstance,displayId,index,type,protocol,ditherType,ditherAlgo,location,rootPortId,dcbIndex;
    uint64_t vbiosAddress;uint8_t bIsLitByVbios,bIsDispDynamic,pad[6];};
static_assert(sizeof(OrInfo)==56&&offsetof(OrInfo,vbiosAddress)==40&&offsetof(OrInfo,bIsLitByVbios)==48&&
              offsetof(OrInfo,bIsDispDynamic)==49,"NV0073_CTRL_SPECIFIC_OR_GET_INFO_PARAMS");
// H ctrl0073specific.h:147-157 (NV0073_CTRL_SPECIFIC_GET_EDID_MAX_EDID_BYTES 2048); A:887-892.
constexpr uint32_t kEdidMax=2048;
struct EdidV2{uint32_t subDeviceInstance,displayId,bufferSize,flags;uint8_t edidBuffer[kEdidMax];};
static_assert(sizeof(EdidV2)==2064&&offsetof(EdidV2,edidBuffer)==16,"NV0073_CTRL_SPECIFIC_GET_EDID_V2_PARAMS");
struct ManualDp{uint32_t subDeviceInstance;};                           // H ctrl0073dp.h:1600-1602; A:636-637
static_assert(sizeof(ManualDp)==4,"NV0073_CTRL_CMD_DP_SET_MANUAL_DISPLAYPORT_PARAMS");
// OR_GET_INFO type/protocol (H ctrl0073specific.h:1097-1116): SOR 2, DP_A 8, DP_B 9.
constexpr uint32_t kOrTypeSor=2, kOrProtoDpA=8, kOrProtoDpB=9;

// ------------------------------------------------------------------ layout
// The direct path's top MiB of the BAR1-visible range (nv_disp_runner.h GopFlipConfig): 64 KiB
// instance memory (hash table 0x2000 at 0, objects from 0x2000: K inst_mem/arch/v03 and
// dev_disp.h NV_UDISP_HASH/OBJ_MEM), core pushbuffer page at +0x11000. Later phases share it.
struct Layout{uint64_t inst,corePush;};
constexpr Layout LayoutFor(uint64_t bar1Size){const uint64_t i=(bar1Size-(1ull<<20))&~0xfffffull;return {i,i+0x11000};}

// nouveau r535_disp_oneinit 1442-1468: a 64 KiB VRAM block, FBMEM, write-combined (NVIDIA's
// kernel side uses the same for FB instmem: K inst_mem/disp_inst_mem.c:255, 389-397).
constexpr WriteInstMem InstMemParams(uint64_t vram){return {vram,kInstBytes,kAddrFbmem,kMemWriteCombined};}
// The core channel's pushbuffer: one 4 KiB VRAM page (kPushBytes), instance 0, valid.
inline ChannelPushbuffer CorePushbufferParams(uint64_t vram){
    ChannelPushbuffer p{};p.addressSpace=kAddrFbmem;p.physicalAddr=vram;p.limit=kPushBytes-1;p.cacheSnoop=0;
    p.hclass=kClassCore;p.channelInstance=0;p.valid=1;p.pbTargetAperture=kApertureNvm;p.channelPBSize=kPbSize4k;p.subDeviceId=1;
    return p;}
// R dmac_init 175-195 / N dmac_alloc: instance, PUT/GET start offset, nothing else.
inline ChannelDmaAlloc CoreAllocParams(uint32_t put){ChannelDmaAlloc a{};a.channelInstance=0;a.offset=put;a.subDeviceId=1;return a;}

// One core UPDATE with no state change: nouveau's corec37d_update (dispnv50/corec37d.c:52-80)
// with zero interlocks and no notifier: SET_INTERLOCK_FLAGS 0, SET_WINDOW_INTERLOCK_FLAGS 0 (one
// header, consecutive methods), UPDATE 0x1 (RELEASE_ELV TRUE, SPECIAL_HANDLING NONE, interrupts
// not inhibited: H class/clc57d.h:80-91, 153, 185). dispnv50's core init (corec57d.c:31-58)
// pushes no UPDATE; its first UPDATE is this one, from the first atomic commit (disp.c:2115).
struct CorePush{uint32_t w[5];uint32_t n=0,start=0,put=0;};
// False when the words would reach the end of the 4 KiB ring (nouveau winds with a JUMP at
// max-1 words, disp.c:197-210): this verb refuses instead; `core free` + `core alloc` restart.
inline bool PackCoreUpdate(uint32_t put,CorePush& p){
    p=CorePush{};if(put&3)return false;
    const uint32_t w[5]={PushHeader(c57d::SET_INTERLOCK_FLAGS,2),0,0,PushHeader(c57d::UPDATE,1),1};
    if(put/4+5>=kPushMaxWords)return false;
    for(uint32_t i=0;i<5;++i)p.w[i]=w[i];
    p.n=5;p.start=put;p.put=put+20;return true;}

// ------------------------------------------------------------------ state machine
enum class Verb:uint8_t{Status,Client,Instmem,Common,Root,Static,ManualDp,Discover,CoreAlloc,CoreFree,CoreUpdate,Free,Unknown};
inline const char* VerbName(Verb v){
    static const char* n[]={"status","client","instmem","common","root","static","manual-dp","discover",
                            "core alloc","core free","core update","free","?"};
    return n[uint32_t(v)<=uint32_t(Verb::Unknown)?uint32_t(v):uint32_t(Verb::Unknown)];}
inline Verb ParseVerb(const char* s){
    while(*s==' ')++s;
    for(uint32_t i=0;i<uint32_t(Verb::Unknown);++i){
        const char* a=VerbName(Verb(i));const char* b=s;while(*a&&*a==*b){++a;++b;}
        if(!*a){while(*b==' ')++b;if(!*b)return Verb(i);}
    }
    return Verb::Unknown;}

constexpr uint8_t kHaveClient=1,kHaveDevice=2,kHaveSubdevice=4,kHaveAll=7;
struct State{
    uint8_t client=0;                 // kHave* bits: our client, device, subdevice
    bool instmem=false;               // WRITE_INST_MEM accepted (no RM call undoes it)
    bool common=false,root=false;
    bool manualDp=false;              // DP_SET_MANUAL_DISPLAYPORT accepted (no undo control)
    bool corePush=false,core=false;   // CHANNEL_PUSHBUFFER accepted; core channel allocated
    uint32_t corePut=0,updates=0;     // PUT/GET start for the next alloc (nouveau keeps it across free)
    uint64_t inst=0,corePushVram=0;
    bool Any()const{return client||common||root||core||corePush||instmem;}
};
struct Gate{bool markerBoot=false,rmUp=false,directLive=false,bar1Identity=false;};
struct Check{const char* error=nullptr;const char* need=nullptr;bool ok()const{return !error&&!need;}};
// Prerequisites in nouveau's oneinit order (R 1471-1680: instmem, client/device, common, static,
// manual DP, heads, ...) then init (root, 1428) and the core channel (push, then alloc).
inline Check Prereq(Verb v,const State& s,const Gate& g){
    Check c;
    if(v==Verb::Unknown){c.error="unknown verb";return c;}
    if(v==Verb::Status)return c;
    if(g.directLive){c.error="the direct driver is live";return c;}
    if(!g.rmUp){c.error="GSP-RM is not up";return c;}
    if(v==Verb::Discover)return c;   // read-only, any boot
    if(!g.markerBoot){c.error="needs the /etc/nv-disp-rm boot";return c;}
    auto need=[&](const char* n){c.need=n;return c;};
    auto already=[&](const char* e){c.error=e;return c;};
    switch(v){
        case Verb::Client: if(s.client==kHaveAll)return already("client already allocated");return c;
        case Verb::Instmem:
            if(s.instmem)return already("instance memory already handed to RM");
            if(!g.bar1Identity){c.error="BAR1 identity map not committed: the block cannot be zeroed";return c;}
            return c;
        case Verb::Common:
            if(s.client!=kHaveAll)return need("client");if(!s.instmem)return need("instmem");
            if(s.common)return already("display common already allocated");return c;
        case Verb::Static: if(!s.common)return need("common");return c;
        case Verb::ManualDp: if(!s.common)return need("common");if(s.manualDp)return already("manual DisplayPort already set");return c;
        case Verb::Root: if(!s.common)return need("common");if(s.root)return already("display root already allocated");return c;
        case Verb::CoreAlloc:
            if(!s.root)return need("root");if(!s.manualDp)return need("manual-dp");
            if(s.core)return already("core channel already allocated");return c;
        case Verb::CoreFree: if(!s.core)return need("core alloc");return c;
        case Verb::CoreUpdate: if(!s.core)return need("core alloc");return c;
        case Verb::Free: if(!s.client&&!s.common&&!s.root&&!s.core)return already("nothing allocated (instmem and manual DP have no undo)");return c;
        default: return c;
    }
}

// `free`: reverse allocation order; each step one RM_FREE (hRoot, hObjectParent, hObjectOld).
struct FreeStep{const char* what;uint32_t parent,handle;};
inline uint32_t FreePlan(const State& s,FreeStep out[6]){
    uint32_t n=0;
    if(s.core)out[n++]={"core",kRoot,kCore};
    if(s.root)out[n++]={"root",kDevice,kRoot};
    if(s.common)out[n++]={"common",kDevice,kCommon};
    if(s.client&kHaveSubdevice)out[n++]={"subdevice",kDevice,kSubdevice};
    if(s.client&kHaveDevice)out[n++]={"device",kClient,kDevice};
    if(s.client&kHaveClient)out[n++]={"client",0,kClient};
    return n;}
inline void FreeApply(State& s,const FreeStep& f){
    if(f.handle==kCore)s.core=false;else if(f.handle==kRoot)s.root=false;else if(f.handle==kCommon)s.common=false;
    else if(f.handle==kSubdevice)s.client&=uint8_t(~kHaveSubdevice);else if(f.handle==kDevice)s.client&=uint8_t(~kHaveDevice);
    else if(f.handle==kClient){s.client=0;s.common=s.root=s.core=false;}}   // a client free takes its children

// ,"state":{...}: what these verbs hold now.
template<uint32_t N> void StateJson(JsonBuf<N>& j,const State& s){
    j.raw(",\"state\":{\"client\":");j.dec((s.client&kHaveClient)?1:0);j.kd("device",(s.client&kHaveDevice)?1:0);
    j.kd("subdevice",(s.client&kHaveSubdevice)?1:0);j.kd("instmem",s.instmem);j.kd("common",s.common);j.kd("root",s.root);
    j.kd("manual_dp",s.manualDp);j.kd("core_push",s.corePush);j.kd("core",s.core);j.kh("core_put",s.corePut);
    j.kd("updates",s.updates);j.raw("}");}

// ------------------------------------------------------------------ registers
constexpr uint32_t kHeadWindow[2]={0,2};   // head 0 -> window 0, head 1 -> window 2 (nv_disp_driver.h kDriverWindow)
constexpr uint32_t RegLoadv(uint32_t h){return 0x61611c+h*0x800;}   // nv_disp_flipper.h RegLoadvCounter
constexpr uint32_t RegRgPos(uint32_t h){return 0x616330+h*0x800;}   // nv_disp_flipper.h RegRgPos
constexpr uint32_t kRegSuperStat=0x6107a8;                          // nv_disp_head.h kRegSuperStat
struct SnapReg{const char* name;uint32_t reg;bool counter;};
// The small set every verb reports before and after (counters move by themselves and are left
// out of "changed"): instmem, core channel control/state/pushbuffer/USER PUT GET, exceptions,
// supervisor, interrupt dispatch, and what each head scans out (window ARM offset and ISO).
constexpr SnapReg kSnap[]={
    {"inst_target",kRegInstTarget,false},{"inst_addr",kRegInstAddr,false},
    {"core_chnctl",RegChnCtl(kChidCore),false},{"core_status",RegChnStatus(kChidCore),false},
    {"core_pb_hi",RegPbHi(kChidCore),false},{"core_pb_lo",RegPbLo(kChidCore),false},
    {"core_pb_valid",RegPbValid(kChidCore),false},{"core_pb_client",RegPbClient(kChidCore),false},
    {"core_put",RegPut(kChidCore),false},{"core_get",RegGet(kChidCore),false},
    {"core_exc",RegExcept(kChidCore),false},{"exc_other",kRegExcOther,false},{"exc_win",kRegExcWin,false},
    {"ctrl_disp",kRegCtrlDisp,false},{"super_stat",kRegSuperStat,false},{"intr_dispatch",kRegIntrDispatch,false},
    {"w0_chnctl",RegChnCtl(ChidWndw(0)),false},{"w0_offset",RegArm(ChidWndw(0),c57e::SET_OFFSET0),false},
    {"w0_iso",RegArm(ChidWndw(0),c57e::SET_CONTEXT_DMA_ISO0),false},
    {"w2_chnctl",RegChnCtl(ChidWndw(2)),false},{"w2_offset",RegArm(ChidWndw(2),c57e::SET_OFFSET0),false},
    {"w2_iso",RegArm(ChidWndw(2),c57e::SET_CONTEXT_DMA_ISO0),false},
    {"h0_loadv",RegLoadv(0),true},{"h1_loadv",RegLoadv(1),true},
};
constexpr uint32_t kSnapN=sizeof(kSnap)/sizeof(kSnap[0]);
struct Snap{uint32_t v[kSnapN];};
template<class Rd> Snap TakeSnap(Rd rd){Snap s{};for(uint32_t i=0;i<kSnapN;++i)s.v[i]=rd(kSnap[i].reg);return s;}
// ,"regs":{"name":["before","after"],...},"changed":["name",...]
template<uint32_t N> void SnapJson(JsonBuf<N>& j,const Snap& a,const Snap& b){
    j.raw(",\"regs\":{");
    for(uint32_t i=0;i<kSnapN;++i){if(i)j.raw(",");j.raw("\"");j.raw(kSnap[i].name);j.raw("\":[");j.hex(a.v[i]);j.raw(",");j.hex(b.v[i]);j.raw("]");}
    j.raw("},\"changed\":[");bool first=true;
    for(uint32_t i=0;i<kSnapN;++i)if(!kSnap[i].counter&&a.v[i]!=b.v[i]){if(!first)j.raw(",");first=false;j.raw("\"");j.raw(kSnap[i].name);j.raw("\"");}
    j.raw("]");}
// One-time read (status): ,"regs":{"name":"value",...}
template<uint32_t N> void SnapJson1(JsonBuf<N>& j,const Snap& a){
    j.raw(",\"regs\":{");
    for(uint32_t i=0;i<kSnapN;++i){if(i)j.raw(",");j.raw("\"");j.raw(kSnap[i].name);j.raw("\":");j.hex(a.v[i]);}
    j.raw("}");}

// 0x610010 bit 3 valid, 1:0 target (1 VRAM); 0x610014 = address >> 16 (nv_disp_plan.h).
struct InstRegs{bool valid;uint32_t target;uint64_t addr;};
constexpr InstRegs DecodeInst(uint32_t target,uint32_t addr){return {(target&8)!=0,target&3,uint64_t(addr)<<16};}
// Core CHNSTATUS STATE (20:16) names the plan knows (nv_disp_plan.h kCore*).
inline const char* CoreStateName(uint32_t chnstatus){
    switch((chnstatus>>16)&0x1f){case 0x0b:return "idle";case 0x07:return "efi_operation";case 0x08:return "unconnected";default:return "other";}}
// Per-head scanout, as `nv-disp snap` prints it for a live flipper.
template<uint32_t N,class Rd> void HeadJson(JsonBuf<N>& j,uint32_t head,Rd rd){
    const uint32_t ch=ChidWndw(kHeadWindow[head&1]);
    j.raw("{\"head\":");j.dec(head);j.kd("window",kHeadWindow[head&1]);
    j.kh("chnctl",rd(RegChnCtl(ch)));j.kh("status",rd(RegChnStatus(ch)));j.kh("get",rd(RegGet(ch)));j.kh("put",rd(RegPut(ch)));
    j.kh("exc",rd(RegExcept(ch)));j.kh("offset",rd(RegArm(ch,c57e::SET_OFFSET0)));j.kh("iso",rd(RegArm(ch,c57e::SET_CONTEXT_DMA_ISO0)));
    j.kh("loadv",rd(RegLoadv(head)));j.kh("rg",rd(RegRgPos(head))&0xffff);j.raw("}");}

// ------------------------------------------------------------------ calls
// One record per RM call: ,{"call":"RM_ALLOC","what":"NVC570","id":"0xc570","h":"0x..","st":"0x0"}
enum class Kind:uint8_t{Alloc,Control,Free};
inline const char* KindName(Kind k){return k==Kind::Alloc?"RM_ALLOC":k==Kind::Control?"RM_CONTROL":"RM_FREE";}
template<uint32_t N> void CallJson(JsonBuf<N>& j,bool first,Kind k,const char* what,uint32_t id,uint32_t handle,uint32_t status){
    if(!first)j.raw(",");j.raw("{\"call\":\"");j.raw(KindName(k));j.raw("\",\"what\":\"");j.raw(what);j.raw("\"");
    j.kh("id",id);j.kh("h",handle);j.kh("st",status);j.raw("}");}

// FNV-1a 32 (EDIDs are reported by size and hash, not bytes; nv_disp_live.cpp kVbiosHash uses the same).
inline uint32_t Fnv1a(const uint8_t* p,uint32_t n){uint32_t h=0x811c9dc5u;for(uint32_t i=0;i<n;++i){h^=p[i];h*=0x01000193u;}return h;}

// ------------------------------------------------------------------ core update watch
// Sampled for up to 500 ms after the PUT write: when GET reached PUT, every core state seen, and
// the OR of the exception / supervisor / dispatch bits (RM services the supervisor itself).
struct UpdateWatch{
    uint32_t put=0,samples=0,getAtUs=~0u,lastGet=0,states[4]{},nstates=0;
    uint32_t orCtrlDisp=0,orExcOther=0,orCoreExc=0,orSuperStat=0,orDispatch=0;
    void Feed(uint32_t us,uint32_t get,uint32_t status,uint32_t ctrlDisp,uint32_t excOther,uint32_t coreExc,uint32_t superStat,uint32_t dispatch){
        ++samples;lastGet=get;if(get==put&&getAtUs==~0u)getAtUs=us;
        const uint32_t st=(status>>16)&0x1f;bool seen=false;for(uint32_t i=0;i<nstates;++i)seen|=states[i]==st;
        if(!seen&&nstates<4)states[nstates++]=st;
        orCtrlDisp|=ctrlDisp;orExcOther|=excOther;orCoreExc|=coreExc;orSuperStat|=superStat;orDispatch|=dispatch;}
    template<uint32_t N> void Json(JsonBuf<N>& j)const{
        j.raw(",\"watch\":{");j.raw("\"samples\":");j.dec(samples);j.kh("put",put);j.kh("get",lastGet);
        j.raw(",\"get_reached_put_us\":");if(getAtUs==~0u)j.raw("null");else j.dec(getAtUs);
        j.raw(",\"core_states\":[");for(uint32_t i=0;i<nstates;++i){if(i)j.raw(",");j.hex(states[i]);}j.raw("]");
        j.kh("ctrl_disp_or",orCtrlDisp);j.kh("exc_other_or",orExcOther);j.kh("core_exc_or",orCoreExc);
        j.kh("super_stat_or",orSuperStat);j.kh("dispatch_or",orDispatch);j.raw("}");}
};

} // namespace brook::nvdisp::rmd
