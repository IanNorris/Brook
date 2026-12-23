#include "nv_glass_vblank_phase.h"
#include "nv_glass_vblank_control.h"
#include "nv_bar1_pool.h"
// RTX 2080 display step 3: the gated live path for nv_disp_runner.h.
// `bridge hardware nv-disp plan|preflight|noop|flip|continue|abort|status`.
// Boot-time presentation and link observation are gated by their image markers.
// Bridge tests and the pre-reset quiesce hook also use this path.
//   bridge hardware nv-disp dump <head> [front|slot <n>] [rows <y0> <y1>] <path>
//       read-only: rows [y0,y1) (default all) of the head's front (default) or given slot,
//       copied through BAR1 in ~1 ms nv-aux holds, to <path> as a header line + raw XRGB8888
//       rows (nv_vram_dump.h); one JSON status (bytes, FNV-1a, timings, torn).
//   bridge hardware nv-disp rm status|client|instmem|common|root|static|manual-dp|discover|
//       core alloc|core free|core update|free
//       RM-owned display phase-0 spikes (nv_disp_rm.h); all but status/discover need the
//       /etc/nv-disp-rm boot.
// BAR0 registers and the BAR1 VRAM
// pages named by the plan are mapped uncached on demand; the run holds the
// nv-aux lock (serialised with nv-aux and dp-idle) and busy-waits on the TSC.
#include "nv_disp_live.h"
#include "display_idle.h"
#include "input.h"
#include "nv_glass_capture.h"
#include "session_lock.h"
#include "shutdown.h"
#include "bridge_reply.h"
#include "nv_disp_runner.h"
#include "nv_disp_head_runner.h"
#include "nv_disp_driver.h"
#include "nv_direct_admission.h"
#include "desktop_capture_access.h"
#include "apic.h"
#include "nv_dp_edid.h"
#include "nv_disp_cold.h"
#include "nv_dp_link_watch.h"
#include "nv_display_standby.h"
#include "nv_dp_rm.h"
#include "nv_disp_underflow.h"
#include "nv_disp_rm.h"
#include "nv_ce_present_api.h"
#include "nv_disp_hole.h"
#include "nv_glass_layout.h"
#include "nv_glass_slot_evidence.h"
#include "nv_glass_extra_fallback.h"
#include "boot_stick.h"
#include "../../shared/gpu_output_abi.h"
#include "../../shared/nv_block_linear.h"
#include "nv_drm.h"
#include "nv_layer.h"
#include "nv_vram_dump.h"
#if defined(BROOK_NV_GSP)
#include "nv_gsp_live.h"
#include "nv_gsp/nv_gsp_chip.h"
#include "nv_gsp/nv_gsp_wpr.h"
#endif
#include "pci.h"
#include "acpi.h"
#include "boot_resource_map.h"
#include "boot_features.h"
#include "memory/virtual_memory.h"
#include "memory/physical_memory.h"
#include "net.h"
#include "kprintf.h"
#include "tsc_clock.h"
#include "cursor_timing.h"
#include "platform_power.h"
#include "string.h"
#include "compositor.h"
#include "rtx_pairing_capture_fence.h"
#include "rtx_pairing_nv_lease.h"
#include "display.h"
#include "display_output.h"
#include "vfs.h"
#include "process.h"
#include "scheduler.h"
#include "window.h"
#include <serial.h>

inline void* operator new(size_t, void* storage) noexcept { return storage; }

namespace brook {
namespace {

// Small caches of single-page UC mappings (BAR0 registers, BAR1 VRAM pages).
// Pinned caches never remap a slot: the resident driver's flips run on the compositor
// thread, and a remapped slot would leave a stale TLB entry on another CPU (invlpg is
// local). Registers and the driver's VRAM region (instmem, pushbuffers, sync) use pinned
// caches; only bulk surface fills (bridge/driver thread) use the evicting one.
template<uint32_t Slots,bool Evict> struct PageCacheT{
    static constexpr uint32_t kSlots=Slots;
    VirtualAddress va[kSlots]{};uint64_t phys[kSlots]{};uint32_t next=0;
    volatile uint32_t* Map(uint64_t address){
        const uint64_t page=address&~0xfffull;
        for(uint32_t i=0;i<kSlots;++i)if(va[i]&&phys[i]==page)return reinterpret_cast<volatile uint32_t*>(va[i].raw()+(address&0xfff));
        if(!Evict&&next>=kSlots)return nullptr;          // pinned cache full: refuse rather than remap
        const uint32_t s=next++%kSlots;
        if(!va[s]){
            va[s]=VmmAllocPages(1,VMM_WRITABLE|VMM_NO_EXEC,MemTag::Device,KernelPid);
            if(!va[s])return nullptr;
            const auto leaf=VmmDetachPage(KernelPageTable,va[s]);if(leaf)PmmFreePage(VmmLeafPhysical(leaf));
        }else{(void)VmmDetachPage(KernelPageTable,va[s]);}
        __asm__ volatile("invlpg (%0)"::"r"(va[s].raw()):"memory");
        phys[s]=~0ull;
        if(!VmmMapPage(KernelPageTable,va[s],PhysicalAddress(page),VMM_WRITABLE|VMM_NO_EXEC|VMM_CACHE_DISABLE|VMM_WRITE_THRU,MemTag::Device,KernelPid))
            return nullptr;
        phys[s]=page;
        return reinterpret_cast<volatile uint32_t*>(va[s].raw()+(address&0xfff));
    }
};
using PinnedRegs=PageCacheT<192,false>;   // BAR0: registers, PRAMIN, the PROM (VBIOS read)
using PinnedVram=PageCacheT<64,false>;
using PageCache=PageCacheT<24,true>;

struct LiveBackend{
    uint64_t bar0=0,bar1=0,bar1Size=0;bool ok=false,toSerial=false;
    bool coldBoot=false;
    uint64_t blockedBar1Fills=0;
    bool StaticBar1() const {
#ifdef BROOK_NV_GSP
        return VmmNvStaticBar1Prepared(bar1);
#else
        return false;
#endif
    }
    PinnedRegs regs{};PinnedVram vramTop{};PageCache vram{};
    // The top 1 MiB of the aperture (instmem, pushbuffers, sync page) is pinned.
    volatile uint32_t* VramMap(uint64_t a){
#ifdef BROOK_NV_GSP
        if (!VmmNvBar1DisplayAlias(bar1, a, 4)) return nullptr;
#endif
        return a+(1ull<<20)>=bar1Size?vramTop.Map(bar1+a):vram.Map(bar1+a);
    }
    uint32_t rd(uint32_t a){volatile uint32_t* p=regs.Map(bar0+a);return p?*p:0xffffffffu;}
    // 27 Nov NVK head freeze: a BAR1 flush (0x070000) is preceded by a BAR1 read of the last
    // BAR1-written word, so every plan/flipper kick that flushes is ordered behind its ring writes
    // (with GSP-RM up BAR1 is virtual and a posted write can wait on a page walk).
    uint64_t lastVwr=~0ull;uint32_t flushReads=0;
    void wr(uint32_t a,uint32_t v){if(a==0x070000u&&lastVwr!=~0ull){(void)vrd(lastVwr);++flushReads;}
        volatile uint32_t* p=regs.Map(bar0+a);if(p)*p=v;}
    uint32_t vrd(uint64_t a){if(a+4>bar1Size)return 0xffffffffu;volatile uint32_t* p=VramMap(a);return p?*p:0xffffffffu;}
    void vwr(uint64_t a,uint32_t v){if(a+4>bar1Size)return;volatile uint32_t* p=VramMap(a);if(p){*p=v;lastVwr=a;}}
    void fill(uint64_t v,uint32_t bytes,uint32_t pitch,uint32_t colour,uint32_t marker,uint32_t lines){
        if(v+bytes>bar1Size||!pitch)return;
#ifdef BROOK_NV_GSP
        if (!VmmNvBar1DisplayAlias(bar1, v, bytes)) {
            if (StaticBar1() && !__atomic_fetch_add(&blockedBar1Fills, 1, __ATOMIC_RELAXED))
                KPrintf("nv-display: BAR1 pool test fill skipped for CE-only slot\n");
            return;
        }
#endif
        const uint64_t markerEnd=uint64_t(lines)*pitch;
        for(uint64_t off=0;off<bytes;off+=4096){
            volatile uint32_t* p=vram.Map(bar1+v+off);if(!p)return;
            for(uint32_t i=0;i<1024;++i)p[i]=off+i*4<markerEnd?marker:colour;
        }
    }
    void fence(){__asm__ volatile("sfence":::"memory");}
    uint64_t nowUs(){return TscClockAvailable()?TscClockReadNs()/1000:ApicTickCount()*1000;}
    void relax(){__asm__ volatile("pause");}
    void emit(const char* line){
        if(toSerial)SerialPuts(line);else DebugChannelSend(line);
        // Driver failures also go to the kernel log (hw_logs): the debug channel copy is lost
        // when nobody is attached (26 Nov head-0 freeze).
        auto pre=[line](const char* p){return strncmp(line,p,strlen(p))==0;};
        if(!toSerial&&((coldBoot&&(pre("{\"nv_head1_step\"")||pre("{\"nv_disp_step\"")||pre("{\"nv_head1\":\"failed\"")))||
                       pre("{\"nv_driver\":\"flip-failed")||pre("{\"nv_driver\":\"up")||pre("{\"nv_disp\":\"aborted\"")||
                       pre("{\"nv_driver\":\"fence")))KPuts(line);
    }
    void hookQuiesce();
    bool step3Busy();
    bool step3Succeeded();
    void dpIdleSuspend(bool s){DpIdleSuspendForDisplay(s);}
};

[[clang::require_constant_initialization]] LiveBackend g_backend{};
// The runners are ~160 KiB each with non-zero member defaults; as constant-
// initialised globals they sat in .data and pushed the Dell kernel ELF past
// the installed legacy loader's 8 MiB kernel limit. Keep their storage in
// .bss and construct them on first use (an nv-disp command, under the AUX lock).
using RunnerT=nvdisp::Runner<LiveBackend>;
using HeadT=nvdisp::HeadRunner<LiveBackend>;
// Resident driver (D1): bridge-driven for now (`nv-disp driver ...`); D2/D3 wire it to the
// compositor and the desktop-start markers. Same .bss + lazy construction as the runners.
using DriverT=nvdisp::NvDisplayDriver<LiveBackend>;
alignas(DriverT) uint8_t g_driverStorage[sizeof(DriverT)];
alignas(RunnerT) uint8_t g_runnerStorage[sizeof(RunnerT)];
alignas(HeadT) uint8_t g_headStorage[sizeof(HeadT)];
bool g_runnersBuilt=false;
// /etc/nv-disp-rm boot (phase 0 of the RM-owned display, notes render/rm-display-design.md):
// set once at desktop start, before any display register is touched; never cleared.
bool g_dispRmBoot=false;
constexpr char kGlassFeature[] = "nv-glass";
constexpr char kRmDisplayFeature[] = "nv-disp-rm";
constexpr char kUsageBoundsFeature[] = "nv-disp-usage-bounds";
bool g_rmDisplayImage = false, g_usageBoundsImage = false;
bool g_rmDisplayRequested = false, g_usageBoundsRequested = false;
bool g_glassImage = false, g_glassProvisioned = false, g_glassEnabled = false;
bool g_bootPolicyReady = false;
#if defined(BROOK_NV_GSP)
nvdisp::DpRecoveryTrace g_dpTrace;
bool g_dpTraceBoot = false;
bool g_coldStartImage = false;
void DpTraceRetired(unsigned head, uint64_t sequence);
#endif
void SnapOnFail(uint32_t o);
void EnsureRunners(){
    if(g_runnersBuilt)return;
    new(g_runnerStorage) RunnerT{};
    new(g_headStorage) HeadT{};
    new(g_driverStorage) DriverT{};
    reinterpret_cast<DriverT*>(g_driverStorage)->onFailDiag=SnapOnFail;
    for (auto& f : reinterpret_cast<DriverT*>(g_driverStorage)->f)
        f.armObservationMode = CursorTimingMode;
#if defined(BROOK_NV_GSP)
    if (g_dpTrace.enabled) reinterpret_cast<DriverT*>(g_driverStorage)->onRetire=DpTraceRetired;
#endif
    g_runnersBuilt=true;
}
#define g_runner (*reinterpret_cast<RunnerT*>(g_runnerStorage))
#define g_head (*reinterpret_cast<HeadT*>(g_headStorage))
#define g_driver (*reinterpret_cast<DriverT*>(g_driverStorage))
bool g_configured=false;
uint8_t g_vbios[128*1024];bool g_vbiosRead=false;
constexpr uint32_t kVbiosHash=0xbb33ca0a; // FNV-1a of the first 128 KiB of PROM (offline dump)
bool LiveBackend::step3Busy(){return g_runnersBuilt&&(g_runner.st.live||g_runner.st.paused);}
bool LiveBackend::step3Succeeded(){return g_runnersBuilt&&g_runner.st.done>0;}

void NvDispQuiesceForReset(){
    // Pre-reset: abort a live run (the runner does nothing otherwise). Try the
    // lock briefly; a command stuck mid-run must not block the reset.
    NvAuxLock* lock=NvAuxSharedLock();bool held=false;
    const uint64_t end=g_backend.nowUs()+100000;
    while(!(held=NvAuxTryAcquire(lock))&&g_backend.nowUs()<end)__asm__ volatile("pause");
    if(!g_runnersBuilt){if(held)NvAuxRelease(lock);return;}
    g_backend.toSerial=true;
    if(g_driver.b)g_driver.Quiesce();   // flipped outputs back to the GOP state first
    g_runner.Quiesce();
    g_head.Quiesce();
    g_backend.toSerial=false;
    if(held)NvAuxRelease(lock);
}
extern "C" void NvDisplayMarkWritten();
void LiveBackend::hookQuiesce(){NvDisplayMarkWritten();(void)PlatformPowerAddQuiesce(NvDispQuiesceForReset);}

bool FindGpu(PciDevice& gpu){
    for(uint32_t i=0;i<PciBootInventoryCount();++i){PciBootEntry e{};
        if(PciBootInventoryRead(i,&e)&&e.device.vendorId==0x10de&&e.device.classCode==0x03&&e.device.fn==0){gpu=e.device;return true;}}
    return false;
}
bool RangeIsMmio(uint64_t base,uint64_t bytes){
    BootResourceClassification c{};
    constexpr uint32_t allowed=(1u<<uint32_t(MemoryType::Reserved))|(1u<<uint32_t(MemoryType::Mmio));
    return bytes<=0xffffffffull&&AcpiClassifyBootRange(base,uint32_t(bytes),c)&&!(c.types&~allowed);
}
// BAR0 (regs), BAR1 (VRAM aperture, 64-bit) and the GOP window state that
// sizes the plan. BAR1's size is bounded by BAR3 above it (no BAR sizing writes).
bool Configure(){
    PciDevice gpu{};if(!FindGpu(gpu)){DebugChannelSend("{\"nv_disp\":\"error\",\"msg\":\"no NVIDIA display function\"}\n");return false;}
    const uint16_t cmd=PciConfigRead16(gpu.bus,gpu.dev,gpu.fn,4);
    const uint32_t b0=PciConfigRead32(gpu.bus,gpu.dev,gpu.fn,0x10),b1l=PciConfigRead32(gpu.bus,gpu.dev,gpu.fn,0x14),
        b1h=PciConfigRead32(gpu.bus,gpu.dev,gpu.fn,0x18),b3l=PciConfigRead32(gpu.bus,gpu.dev,gpu.fn,0x1c),b3h=PciConfigRead32(gpu.bus,gpu.dev,gpu.fn,0x20);
    const uint64_t bar0=b0&~0xfull,bar1=(uint64_t(b1h)<<32)|(b1l&~0xfull),bar3=(uint64_t(b3h)<<32)|(b3l&~0xfull);
    if(!(cmd&2)||(b0&1)||!bar0||(b1l&1)||((b1l>>1)&3)!=2||!bar1){
        DebugChannelSend("{\"nv_disp\":\"error\",\"msg\":\"BAR0/BAR1 unassigned or memory decode off\"}\n");return false;}
    uint64_t size=256ull<<20;if(bar3>bar1&&bar3-bar1<size)size=bar3-bar1;
    if(!RangeIsMmio(bar0,16ull<<20)||!RangeIsMmio(bar1,size)){
        DebugChannelSend("{\"nv_disp\":\"error\",\"msg\":\"BAR range overlaps RAM\"}\n");return false;}
    g_backend.bar0=bar0;g_backend.bar1=bar1;g_backend.bar1Size=size;g_backend.ok=true;
    // GOP window-0 state (ASSY) sizes the surfaces; the preflight then checks it all.
    const uint32_t wsize=g_backend.rd(0x690224),params=g_backend.rd(0x69022c),planar=g_backend.rd(0x690230);
    g_runner.base=nvdisp::GopFlipConfig(wsize&0xffff,wsize>>16,(planar&0x1fff)<<6,params&0xff,size);
#if defined(BROOK_NV_GSP)
    if (features::Matches(BootFeatureOverride("nv-glass-direct-scanout", features::Platform::Nvidia), "on")) {
        const auto* chip=nvgsp::ChipForBoot0(g_backend.rd(0));
        const uint64_t vram=chip ? nvgsp::FbSizeFromReg(g_backend.rd(chip->reg_fb_size)) : 0;
        if (vram>=size && vram<=(1ull<<40)) g_runner.base.clientIsoLimit=vram-1;
    }
#endif
    const auto extra = BootFeatureOverride("nv-glass-extra-scanout", features::Platform::Nvidia);
    if (g_backend.StaticBar1() && features::Matches(extra, "on") &&
        nvbar1::StaticDisplayFits(g_runner.base.surf[0].pitch, g_runner.base.surf[0].height,
                                 g_runner.base.surf[0].vram, g_runner.base.instVram, size))
        g_runner.base.isoLimit = nvbar1::kGlassExtraLimit - 1;

#ifdef BROOK_NV_GSP
    if (VmmNvBar1WriteCombining(bar1) &&
        !nvbar1::DisplayFits(g_runner.base.surf[0].pitch, g_runner.base.surf[0].height,
                             g_runner.base.surf[0].vram, g_runner.base.instVram, size)) return false;
#endif
    g_runner.b=&g_backend;g_configured=true;
    KPrintf("nv-disp: bar0 %lx bar1 %lx (%lu MiB) gop %ux%u pitch %u fmt %x\n",
        (unsigned long)bar0,(unsigned long)bar1,(unsigned long)(size>>20),wsize&0xffff,wsize>>16,(planar&0x1fff)<<6,params&0xff);
    return true;
}
// Step 4: the VBIOS image (PROM window, read-only), head-1 mode copied from
// head 0's ARM state (same monitor model on both DP outputs), table resolve.
bool ReadVbios(){
    if(!g_vbiosRead){
        if((g_backend.rd(0x300000)&0xffff)!=0xaa55){DebugChannelSend("{\"nv_head1\":\"error\",\"msg\":\"no VBIOS at PROM 0x300000\"}\n");return false;}
        for(uint32_t i=0;i<sizeof(g_vbios);i+=4){const uint32_t w=g_backend.rd(0x300000+i);memcpy(g_vbios+i,&w,4);}
        g_vbiosRead=true;
    }
    return true;
}
bool MarkerSet(const char* path);
bool ConfigureHead(){
    if(!ReadVbios())return false;
    nvdisp::HeadConfig c{};c.base=g_runner.base;
    c.afterColdPrimary=g_backend.coldBoot;
    // Usage-bounds trial (nv_disp_head.h TrialWindowUsage/MinFrameIdle), off unless the marker is set.
    c.usageBoundsTrial=g_usageBoundsRequested;
    nvdisp::HeadMode& m=c.mode;
    m.outputResource=g_backend.rd(0x68a004);m.pclkHz=g_backend.rd(0x68a00c);m.outputScaler=g_backend.rd(0x68a014);
    m.dither=g_backend.rd(0x68a018);m.maxOutputScale=g_backend.rd(0x68a02c);m.usageBounds=g_backend.rd(0x68a030);
    m.stallLock=g_backend.rd(0x68a034);m.viewport=g_backend.rd(0x68a04c);
    m.rasterSize=g_backend.rd(0x68a064);m.syncEnd=g_backend.rd(0x68a068);m.blankEnd=g_backend.rd(0x68a06c);
    m.blankStart=g_backend.rd(0x68a070);m.vertBlank2=g_backend.rd(0x68a074);
    g_head.vb=nvdisp::Vbios{g_vbios,sizeof(g_vbios)};g_head.cfg=c;g_head.auxCh=4;
    // The hard-coded DP/IED scripts were disassembled from this exact image (90.04.0b.00.86).
    g_head.resolved=nvdisp::ResolveHeadConfig(g_head.vb,4,g_head.cfg,g_head.dpout,kVbiosHash);
    g_head.b=&g_backend;
    if(c.usageBoundsTrial){uint32_t idle=0;const bool mfi=nvdisp::MinFrameIdle(m,g_backend.rd(nvdisp::RegArm(nvdisp::kChidCore,0x245c)),idle);
        KPrintf("nv-disp: usage-bounds trial: window usage 0x%x, head-1 min frame idle %s0x%x (ARM now)\n",
                nvdisp::TrialWindowUsage(c.windowUsage,m),mfi?"":"none ",idle);}
    return true;
}

// ---- D2/D3: the desktop presents into flipped VRAM buffers on both heads.
// Output 0 = head 0 / window 0 (A = GOP surface, B, third), the compositor's primary
// presenter. Output 1 = head 1 / window 2 (C, D, third), a second compositor output at
// x = head 0's width, registered as its own output backend. Each present copies the damage
// plus what the target buffer missed since it was last written (AgeRepair) from the
// compositor's back buffer through a WC alias, then flips (mailbox, never blocks).
// Any failure: the driver has already put A/"DAVE" back on screen (head 0) or taken head 1
// down, so returning <0 lets the GOP copy take over / removes output 1.
using LiveFlipper=nvdisp::NvWindowFlipper<LiveBackend>;
NvGlassExtraFallback g_extraFallback;  // AUX owned, one-way for this boot
uint64_t g_glassExtraVram=0;  // boot-lifetime, under nv-aux; never CPU mapped

struct NvPresenterState{
    bool active=false;uint32_t* px[LiveFlipper::kMaxBuffers]{};uint32_t nbuf=2,pitchPx=0,width=0,height=0;
    nvdisp::AgeRepair age{};uint32_t frames=0,busy=0,noBuffer=0;bool needFull=false;
    // frame time = interval between successive presents (compositor cadence): bins
    // <18 ms (60 Hz), <35, <51, >=51; plus average and max.
    uint64_t lastUs=0,sumUs=0;uint32_t intervals=0,maxUs=0,hist[4]{};
    uint64_t cpuNs=0;uint32_t cpuMaxUs=0;   // inside the present (lock, copy, flip)
    // RAM copy of what this head shows (ShadowDiff); invalid until the first full present.
    uint32_t* shadow=nullptr;bool shadowValid=false;
    DamageRects pending{};uint32_t deferred=0;   // changed (shadow updated) but not yet in VRAM
    uint64_t compared=0,copiedBytes=0,diffNs=0,copyNs=0;uint32_t unchanged=0,fullDiffs=0,copyMaxUs=0;
    uint64_t vram[LiveFlipper::kMaxBuffers]{};   // VRAM addresses; px[] is optional
    uint64_t bar1Offset[LiveFlipper::kMaxBuffers]{},bar1Extent[LiveFlipper::kMaxBuffers]{};

    bool Bar1Matches(uint32_t slot,uint64_t offset,uint64_t bytes) const {
        return !px[slot] || (bar1Offset[slot]==offset && bytes<=bar1Extent[slot]);
    }
    // CE present path (head 0, `nv-gsp ce-present on`): frames the copy engine wrote, frames
    // it gave back to the CPU, and the read-back check of sampled pixels.
    uint64_t ceFrames=0,ceBytes=0,ceCpuFrames=0,ceWriteOwned=0;uint32_t ceVerified=0,ceMismatch=0;
    uint64_t glassFrames=0,glassBytes=0,glassFullscreenCopies=0,glassFullscreenBlockCopies=0;
    uint64_t clientScanouts=0;
    uint64_t glassPartial=0,glassUnchanged=0;
    NvGlassDamageFrames glassDamage{};
    uint64_t glassAuxBusy=0,glassCeBusy=0,glassSlotBusy=0,glassFenceBusy=0,glassCeRefused=0;
    uint64_t lastSlotTrace=0;uint32_t slotWriteFrame[LiveFlipper::kMaxBuffers]{};
    // A kicked copy (shadow -> px[ceBb]) not yet flipped; its rectangles for a CPU fallback.
    bool ceInflight=false,shadowContig=false;int8_t ceBb=-1;uint32_t ceTicket=0,ceN=0;NvCeRect ceRects[100]{};
    uint64_t ceWaitNs=0,ceKicks=0,ceFlipsFromPoll=0;
    uint64_t glassEpoch[LiveFlipper::kMaxBuffers]{};
    NvGlassCaptureHistory<LiveFlipper::kMaxBuffers> capture;
    uint64_t captureAfterFlip=0, linkEpoch=0;
    // Zero-copy step 2 (head 0): the hole (output-local; empty = none) and whose layer fills it,
    // the layer frame (seq) the last flip copied, and, for the kicked copy, the layer it reads.
    DamageRect hole{};uint32_t holeSlot=0;uint64_t holeIdentity=0,holeSeqFlipped=0;bool holeFlipped=false;
    bool ceLayer=false;NvLayer ceLayerRef{};DamageRect ceLayerRect{};uint64_t ceLayerPhys=0;uint32_t ceLayerStride=0;
    uint64_t directFrames=0,layerCeFrames=0,layerCpuFrames=0,holeRepairs=0,layerMissing=0,layerVerified=0;
};
static_assert(NvGlassHeads==nvdisp::kDriverOutputs);
static_assert(NvGlassDamageFrames::Slots==LiveFlipper::kMaxBuffers);
NvPresenterState g_presenter[nvdisp::kDriverOutputs]{};
struct DirectScanoutHold {
    void* prime;
    NvGlassClientUpdate client;
    uint64_t captureAddress, captureEpoch, captureSession, submittedAtFlip;
    uint32_t capturePitch;
    uint8_t captureBlockHeight;
};
static_assert(LiveFlipper::kClientSlots == BROOK_GPU_NV_DIRECT_HOLDS);
DirectScanoutHold g_directScanout[NvGlassHeads][LiveFlipper::kClientSlots]{};
nvdisp::DirectAdmission g_directAdmission;

bool DirectCaptureHoldsSlot(uint32_t head, int8_t slot);

struct DirectScanoutRetired {
    void* refs[NvGlassHeads*LiveFlipper::kClientSlots]{};
    unsigned count=0;
    void CollectLocked() {
        for (uint32_t head=0;head<NvGlassHeads;++head) {
            const auto& f=g_driver.f[head];
            if (!f.clientStopped && (!g_driver.Live(head) || f.clientUncertain)) continue;
            for (int8_t index=0;index<LiveFlipper::kClientSlots;++index) {
                auto& hold=g_directScanout[head][index];
                const int8_t slot=LiveFlipper::kFirstClient+index;
                if (!hold.prime || DirectCaptureHoldsSlot(head,slot) ||
                    (!f.clientStopped && f.ClientOwned(slot))) continue;
                refs[count++]=hold.prime;
                hold={};
            }
        }
    }
    ~DirectScanoutRetired() {
        for (unsigned i=0;i<count;++i) NvPrimeUnref(refs[i]);
    }
};
nvdisp::DpReconnect g_dpReconnect[nvdisp::kDriverOutputs]{};
uint32_t g_dpPausedHeads = 0;
// Monitor standby (nv_display_standby.h): heads it owns are excluded from
// nv-dp-watch sampling and recovery; blanked heads take no presents. Written
// by the standby tick under the nv-aux lock, read lock-free.
uint32_t g_standbyOwned = 0, g_standbyBlanked = 0;
// Injected link-loss events (`display hpd`, `display unlink`): forced-low HPD
// per head, and a pending synthetic HPD event / matching plug for the watcher.
uint32_t g_dpHpdForcedLow = 0, g_dpInjectedPlug = 0;
uint32_t g_dpInjectedEvents = 0;
uint32_t g_dpReadmits[2]{}, g_dpInjectedUnlinks[2]{}, g_dpInjectedHpd[2]{};
uint32_t DisplayTickUnavailableLocked();
const NvCeOps* g_ceOps=nullptr;       // set/cleared under the nv-aux lock
#if defined(BROOK_RTX_PAIRING_RUNTIME)
uint64_t g_pairingCeGeneration=1;     // explicit channel reinstall may reuse the ops pointer
#endif
NvCeReadback g_ceReadback;
// If the CE semaphore times out, the engine may still access both BOs.
void* g_glassUncertainSource=nullptr; // keep a single quarantined PRIME until reboot
int8_t g_glassUncertainDestination=-1;
// Owned under NvAuxSharedLock. The in-flight DMA slot cannot be reused
// while the Glass syscall drops the lock between semaphore probes.
uint32_t g_glassCopyHead = NvGlassHeads;
int8_t g_glassCopySlot = -1;
int8_t g_glassCaptureSlot = -1;
uint32_t g_glassCaptureHead = 0; // the head g_glassCaptureSlot belongs to
bool g_glassCaptureCopying = false;
NvGlassDirectCaptureHold g_directCaptureHold;

bool DirectCaptureHoldsSlot(uint32_t head, int8_t slot)
{
    return g_directCaptureHold.Holds(head,slot);
}

void ReapGlassCaptureLocked()
{
    if (g_glassCaptureSlot < 0 || g_glassCaptureCopying) return;
    const int retired=g_ceReadback.RetirePending();
    if (!retired) return;
    // Fixed slots are boot-lifetime VRAM. A failed CE may still fetch a
    // client source, so keep that exact provider offer held until reboot.
    g_directCaptureHold.Retired(retired);
    g_glassCaptureSlot = -1;
    g_glassCaptureHead = 0;
}

bool g_ceStopPending = false;

uint32_t g_glassUncertainHead=NvGlassHeads;
int8_t g_softwareUncertainDestination=-1;
NvLayer g_softwareUncertainLayer{}; // pinned after an unconfirmed DMA read
bool g_ceVerifyOff=false;             // a read-back mismatch turned the CE path off this boot
// The compositor loop hook (completion, queued arms, wake time).
uint64_t g_pollNs=0;uint32_t g_polls=0,g_pollMaxUs=0,g_pollBusy=0;
// Loop timing (pacing diagnosis): the first head-0 present after each poll, against the
// wake target the poll set: early (a client commit woke the loop) or late by <1/<2/<4/<8/
// >=8 ms; the scanline it arms at (8 bins of vtotal); and the loop's busy time, first
// present to the next poll: <2/<4/<8/<16/>=16 ms.
uint32_t g_wakeHist[6]{},g_armLineHist[8]{},g_busyHist[5]{};uint64_t g_loopFirstUs=0;bool g_loopPresented=false;
// Output 1's desktop rectangle, published for lock-free Info/Count readers.
uint64_t g_head1Rect=0;   // x | w<<16 | h<<32 | pitch<<48 (pitch in 64-byte units); 0 = not presented
uint64_t PresentNowNs(){return TscClockAvailable()?TscClockReadNs():ApicTickCount()*1000000ull;}
struct SlotRows {
    uint32_t first=0,end=0;
    void Add(uint32_t y0,uint32_t y1){
        if(!end||y0<first)first=y0;
        if(y1>end)end=y1;
    }
};
void TraceSlotWrite(uint32_t head,uint32_t slot,const SlotRows& rows,const char* path){
    auto& p=g_presenter[head];
    const uint32_t frame=p.frames+1,previous=p.slotWriteFrame[slot];
    p.slotWriteFrame[slot]=frame;
    const uint64_t now=PresentNowNs();
    if(previous && now-p.lastSlotTrace<10000000000ull)return;
    p.lastSlotTrace=now;
    KPrintf("nv-display: slot write head=%u slot=%u rows=%u..%u age=%u first=%u path=%s\n",
            head,slot,rows.end?rows.first:0,rows.end,previous?frame-previous:0,previous?0:1,path);
}

// A kernel alias of `bytes` of BAR1 at `vram`, write-combining when PAT slot 4 is WC
// (the GOP framebuffer setup), else uncached.
uint32_t* MapBar1Surface(uint64_t vram,uint64_t bytes){
    const uint64_t pages=(bytes+4095)/4096,phys=g_backend.bar1+vram;
    if (vram > g_backend.bar1Size || bytes > g_backend.bar1Size - vram) return nullptr;
#ifdef BROOK_NV_GSP
    if (!VmmNvBar1DisplayAlias(g_backend.bar1, vram, bytes)) return nullptr;
#endif
    // No-GOP WC, if present, describes an unrelated loader RAM surface.
    const uint64_t cache=!g_backend.coldBoot&&VmmFramebufferWriteCombining()?VMM_LEAF_PAT:(VMM_CACHE_DISABLE|VMM_WRITE_THRU);
    const VirtualAddress va=VmmAllocPages(pages,VMM_WRITABLE|VMM_NO_EXEC,MemTag::Device,KernelPid);
    if(!va)return nullptr;
    for(uint64_t i=0;i<pages;++i){
        const VirtualAddress v(va.raw()+i*4096);
        const PhysicalAddress old=VmmVirtToPhys(KernelPageTable,v);
        VmmUnmapPage(KernelPageTable,v);if(old)PmmFreePage(old);
        if(!VmmMapPage(KernelPageTable,v,PhysicalAddress(phys+i*4096),VMM_WRITABLE|VMM_NO_EXEC|cache,MemTag::Device,KernelPid))return nullptr;
    }
    return reinterpret_cast<uint32_t*>(va.raw());
}
void NoteFrame(NvPresenterState& p){
    const uint64_t now=g_backend.nowUs();
    if(p.lastUs){const uint32_t d=uint32_t(now-p.lastUs);
        p.sumUs+=d;++p.intervals;if(d>p.maxUs)p.maxUs=d;
        ++p.hist[d<18000?0:d<35000?1:d<51000?2:3];}
    p.lastUs=now;
}
void NoteCpu(NvPresenterState& p,uint64_t t0){
    const uint64_t d=PresentNowNs()-t0;p.cpuNs+=d;if(d/1000>p.cpuMaxUs)p.cpuMaxUs=uint32_t(d/1000);}
// ---- CE present (head 0): check the kicked copy,
// spot-checks it through BAR1 against the shadow, then flips. An uncertain
// completion quarantines its destination and sources. False = still running (only with a short budget).
void PauseBetweenCeProbes()
{
    const uint64_t check = PresentNowNs() + 8000;
    while (PresentNowNs() < check) __asm__ volatile("pause" ::: "memory");
}
// Keep the original FIFO ticket and DMA reservation even on an overrun.
void ReacquireGlassPresentAux(NvAuxLock* lock, uint32_t head, int8_t slot, uint32_t ticket)
{
    static NvAuxLockSite site{__FILE__, __func__, __LINE__};
    static bool reported = false;
    constexpr uint64_t kGlassAuxReacquireNs = 100000000;
    NvAuxAcquireWatchAt(lock, site, kGlassAuxReacquireNs, PresentNowNs, [&](uint64_t waitedNs) {
        if (__atomic_exchange_n(&reported, true, __ATOMIC_RELAXED)) return;
        KPrintf("nv-glass: AUX reacquire timeout head=%u slot=%d ticket=%u wait_us=%lu (DMA reserved)\n",
                head, int(slot), ticket, static_cast<unsigned long>(waitedNs / 1000));
    });
}
bool SlotWritableLocked(uint32_t head,int8_t slot,bool ce){
    if ((head == g_glassCopyHead && slot == g_glassCopySlot) ||
        (head == g_glassCaptureHead && slot == g_glassCaptureSlot)) return false;
    auto& f=g_driver.f[head];
    if(!f.ScanoutOwns(slot)&&!f.HardwareArmed(slot))return true;
    if(ce){
        auto& p=g_presenter[head];
        if(++p.ceWriteOwned<=4)
            KPrintf("nv-display: blocked CE write head=%u slot=%d front=%d armed=%d retired=%d\n",
                    head,int(slot),int(f.front),int(f.armed),int(f.retired));
    }
    return false;
}
bool CeFinishLocked(bool allowBaselineWait = false){
    auto& p=g_presenter[0];
    if(!p.ceInflight)return true;
    auto& f=g_driver.f[0];
    const uint64_t w0=PresentNowNs();
    const uint32_t budget = allowBaselineWait && !NvAuxSharedLock()->FrameUnlocked() ? 100000 : 0;
    const int r=g_ceOps?g_ceOps->wait(p.ceTicket,budget):-1;
    p.ceWaitNs+=PresentNowNs()-w0;
    if(r==0)return false;
    if(r<0){
        g_softwareUncertainDestination=p.ceBb;
        g_softwareUncertainLayer=p.ceLayerRef;
        p.ceLayerRef={};
        p.ceInflight=false;p.ceLayer=false;
        // The engine may still read the shadow. Its pages stay allocated,
        // but fall back to the compositor image as the software source.
        p.shadow=nullptr;p.shadowValid=false;p.shadowContig=false;
        p.age.InvalidateAll();p.needFull=true;
        p.pending=DamageRects::Full(p.width,p.height);
        g_ceOps=nullptr;g_ceVerifyOff=true;
        KPrintf("nv-display: software CE completion uncertain; quarantining slot %d and its sources\n",int(p.ceBb));
        return true;
    }
    const NvLayer layerRef=p.ceLayerRef;
    p.ceLayerRef={};
    if((NvGlassUnavailableHeadMask()&1u) || !f.Live()||!SlotWritableLocked(0,p.ceBb,true)){
        p.ceInflight=false;p.ceLayer=false;
        p.age.Stale(p.ceBb);
        p.pending=DamageRects::Full(p.width,p.height);
        NvLayerPut(layerRef);
        return true;
    }
    uint32_t* dst=p.px[p.ceBb];const uint32_t pitch=p.pitchPx,width=p.width,height=p.height;
    if (!dst) {
        p.ceInflight=false;
        p.ceLayer=false;
        p.age.Stale(p.ceBb);
        p.pending=DamageRects::Full(width,height);
        NvLayerPut(layerRef);
        return true;
    }
    SlotRows rows;
    auto clip=[&](const NvCeRect& q,int32_t* x0,int32_t* y0,int32_t* x1,int32_t* y1){
        *x0=q.x0<0?0:q.x0;*y0=q.y0<0?0:q.y0;*x1=q.x1>int32_t(width)?int32_t(width):q.x1;*y1=q.y1>int32_t(height)?int32_t(height):q.y1;
        return *x1>*x0&&*y1>*y0;};
    auto cpu=[&](const NvCeRect& q){int32_t x0,y0,x1,y1;if(!clip(q,&x0,&y0,&x1,&y1))return;
        for(int32_t y=y0;y<y1;++y)__builtin_memcpy(dst+uint64_t(y)*pitch+x0,p.shadow+uint64_t(y)*width+x0,uint64_t(x1-x0)*4);};
    // The presenter retains the layer backing until this probe resolves its ticket.
    const uint32_t* bo=p.ceLayer?reinterpret_cast<const uint32_t*>(PhysToVirt(PhysicalAddress(p.ceLayerPhys)).raw()):nullptr;
    auto cpuLayer=[&]{if(bo){nvdisp::CopyLayerRect(dst,pitch,p.ceLayerRect,bo,p.ceLayerStride/4);++p.layerCpuFrames;}};
    if(r==1){
        ++p.ceFrames;
        if(p.ceFrames<=300||!(p.ceFrames&63)){
            for(uint32_t i=0;i<p.ceN&&i<4;++i){int32_t x0,y0,x1,y1;if(!clip(p.ceRects[i],&x0,&y0,&x1,&y1))continue;
                const int32_t xs[2]={x0,x1-1},ys[2]={y0,y1-1};
                for(int a=0;a<2;++a)for(int b2=0;b2<2;++b2){++p.ceVerified;
                    if(dst[uint64_t(ys[b2])*pitch+xs[a]]!=p.shadow[uint64_t(ys[b2])*width+xs[a]]){++p.ceMismatch;g_ceVerifyOff=true;}}}
            if(bo){const DamageRect& h=p.ceLayerRect;const uint32_t sp=p.ceLayerStride/4;
                const int32_t xs[2]={h.x0,h.x1-1},ys[2]={h.y0,h.y1-1};
                for(int a=0;a<2;++a)for(int b2=0;b2<2;++b2){++p.layerVerified;
                    if(dst[uint64_t(ys[b2])*pitch+xs[a]]!=(bo[uint64_t(ys[b2]-h.y0)*sp+uint32_t(xs[a]-h.x0)]|0xff000000u)){++p.ceMismatch;g_ceVerifyOff=true;}}}
            if(g_ceVerifyOff){KPrintf("nv-display: CE present read-back mismatch; CPU copies from now on\n");
                for(uint32_t i=0;i<p.ceN;++i)cpu(p.ceRects[i]);
                cpuLayer();}
            else if(bo)++p.layerCeFrames;
        }else if(bo)++p.layerCeFrames;
    }
    NvLayerPut(layerRef);
    for(uint32_t i=0;i<p.ceN;++i){
        int32_t x0,y0,x1,y1;
        if(clip(p.ceRects[i],&x0,&y0,&x1,&y1))rows.Add(y0,y1);
    }
    if(bo)rows.Add(p.ceLayerRect.y0,p.ceLayerRect.y1);
    p.ceInflight=false;p.ceLayer=false;
    __asm__ volatile("sfence":::"memory");
    TraceSlotWrite(0,p.ceBb,rows,r==1&&!g_ceVerifyOff?"software-ce":"software-repair");
    f.tag[p.ceBb]=0;
    if (NvGlassUnavailableHeadMask() & 1u) return true; // drain the CE without queuing a flip
    if(f.Present(p.ceBb)<0){g_driver.Tick(DisplayTickUnavailableLocked());return true;}
    ++p.frames;NoteFrame(p);
    return true;
}
// Never blocks on a flip (mailbox, triple buffered): render into a free buffer (or
// reclaim the queued one), arm it if nothing is in flight, else it waits as the queued
// frame and the poll hook arms it right after the next LOADV. `src` is the output's
// top-left pixel in the compositor back buffer; `damageIn` is output-local.
// nv-aux lock held, flip idle: copy what the back buffer `bb` lacks (its missed damage plus
// the pending changes) and flip it. 1 = flipped, 0 = no free buffer (pending kept), -1 = dead.
// Head-0 flip fence (26 Nov head-0 freeze: window 0 re-armed with a foreign ISO ctxdma during
// the GSP bring-up). While set, head-0 damage is kept pending and no flip is submitted.
volatile bool g_head0Fence=false;
// Glass owns the display (glass_cpu_policy.h): software slot writes are refused here, the one
// place every CPU/software-CE write and flip of the NV presenter passes through.
bool g_cpuScanoutBlocked=false;
uint64_t g_cpuScanoutRefused=0,g_cpuScanoutRefusedLogged=0;
int FlipPendingLocked(uint32_t o,const uint32_t* src,uint32_t srcStride){
    auto& p=g_presenter[o];auto& f=g_driver.f[o];
    if(o==0&&p.ceInflight)return CeFinishLocked(true)?1:0;
    if(__atomic_load_n(&g_cpuScanoutBlocked,__ATOMIC_ACQUIRE)){
        // Drop the deferred damage: the slots hold Glass frames. A later CPU takeover
        // (recovery) must send a complete frame, so the shadow is invalidated.
        p.pending={};p.shadowValid=false;p.needFull=true;
        const uint64_t n=__atomic_add_fetch(&g_cpuScanoutRefused,1,__ATOMIC_RELAXED);
        const uint64_t now=PresentNowNs();
        if(n==1||now-g_cpuScanoutRefusedLogged>=10000000000ull){
            g_cpuScanoutRefusedLogged=now;
            KPrintf("nv-display: CPU scanout refused head=%u (Glass owns the display) count=%lu\n",o,(unsigned long)n);
        }
        return 0;
    }
    const DamageRect hole=o==0?p.hole:DamageRect{};
    struct LayerPin {
        NvLayer layer{};
        ~LayerPin(){NvLayerPut(layer);}
    } layerPin;
    auto& layer=layerPin.layer;
    // The software frame omits this rectangle. Keep the last complete
    // frame until the compositor removes the hole or a complete layer arrives.
    if(!hole.empty()&&(!NvLayerGet(p.holeSlot,p.holeIdentity,&layer,true)||
       !nvdisp::LayerFillsHole(hole,layer.w,layer.h,layer.stride))){
        ++p.layerMissing;
        p.holeFlipped=false;
        return 0;
    }
    const int8_t excluded=o==g_glassUncertainHead?g_glassUncertainDestination:
                          o==0?g_softwareUncertainDestination:-1;
    const bool single=g_backend.StaticBar1();
    if (single && f.retired==0) f.ReleaseRetired(g_backend.rd(nvdisp::RegLoadvCounter(f.head)));
    const int8_t bb=single?0:f.Back(excluded);
    if(bb<0||!p.px[bb]||bb==excluded){++p.noBuffer;return 0;}
    const auto& privateRegion=p.capture.privateRegions[bb];
    const bool privateStorage=privateRegion.generation &&
        privateRegion.Occupies(p.vram[bb],uint64_t(p.pitchPx)*4*p.height);
    const bool ce=!privateStorage&&!single&&o==0&&!g_ceStopPending&&g_ceOps&&!g_ceVerifyOff&&p.shadow&&p.shadowValid;
    // Static mode software writes only the retained slot. Once it is the
    // sole scanning slot, copying there deliberately allows tearing.
    const bool scanning=single&&f.front==bb&&f.armed<0&&f.queued<0;
    if((o==g_glassCaptureHead && bb==g_glassCaptureSlot) ||
       (!scanning&&!SlotWritableLocked(o,bb,ce))){++p.noBuffer;return 0;}
    p.capture.Invalidate(bb);
    if(p.glassEpoch[bb] || privateStorage)p.age.Stale(bb);
    p.glassEpoch[bb]=0;
    f.ClearPolicy(bb); // The software copy can write the scanning slot in place.
    p.glassDamage.Reset();
    const uint32_t width=p.width,height=p.height;
    uint32_t* dst=p.px[bb];const uint32_t pitch=p.pitchPx;
    SlotRows rows;
    uint64_t bytes=0;const uint64_t c0=PresentNowNs();
    auto copy=[&](const DamageRect& r){
        const int32_t x0=r.x0<0?0:r.x0,y0=r.y0<0?0:r.y0;
        const int32_t x1=r.x1>int32_t(width)?int32_t(width):r.x1,y1=r.y1>int32_t(height)?int32_t(height):r.y1;
        if(x1<=x0||y1<=y0)return;
        for(int32_t y=y0;y<y1;++y)__builtin_memcpy(dst+uint64_t(y)*pitch+x0,src+uint64_t(y)*srcStride+x0,uint64_t(x1-x0)*4);
        rows.Add(y0,y1);
        bytes+=uint64_t(x1-x0)*4*uint32_t(y1-y0);
    };
    bool kicked=false;
    // Retiring the layer takes the nv-aux lock before releasing its backing.
    const DamageRect& lrect=hole;
    const uint32_t* bo=layer.phys?reinterpret_cast<const uint32_t*>(PhysToVirt(PhysicalAddress(layer.phys)).raw()):nullptr;
    auto copyOutside=[&](const DamageRect& r){nvdisp::ForEachOutside(r,hole,copy);};
    if(ce){
        // Collect the rectangles and kick one copy from the shadow (== this frame); the flip
        // happens when it lands, while the compositor composes the next frame. More than
        // 100 rectangles (99 with a layer), or a refused kick: the CPU copies them from the
        // back buffer.
        uint32_t n=0;bool over=false;const uint32_t cap=bo?99:100;
        auto collect1=[&](const DamageRect& r){if(n<cap)p.ceRects[n++]=NvCeRect{r.x0,r.y0,r.x1,r.y1};else{over=true;copy(r);}};
        auto collect=[&](const DamageRect& r){nvdisp::ForEachOutside(r,hole,collect1);};
        (void)p.age.Apply(bb,p.pending,width,height,collect);
        uint64_t ceBytes=0;uint32_t ticket=0;int r=0;
        if((n||bo)&&!over){NvCeJob job{p.shadow,width,width,height,p.vram[bb],pitch*4,p.ceRects,n};
            if(bo){job.layer_phys=layer.phys;job.layer_stride=layer.stride;job.layer_dst=NvCeRect{lrect.x0,lrect.y0,lrect.x1,lrect.y1};}
            r=g_ceOps->kick(job,&ceBytes,&ticket);}
        if(r==1){kicked=true;bytes+=ceBytes;p.ceBytes+=ceBytes;++p.ceKicks;p.ceInflight=true;p.ceBb=bb;p.ceTicket=ticket;p.ceN=n;
            p.ceLayer=bo!=nullptr;p.ceLayerRect=lrect;p.ceLayerPhys=layer.phys;p.ceLayerStride=layer.stride;
            p.ceLayerRef=layer;layer.life=nullptr;}
        else{if(r<0){g_ceOps=nullptr;KPrintf("nv-display: CE present kick failed; CPU copies from now on\n");}
            if(n)++p.ceCpuFrames;for(uint32_t i=0;i<n;++i)copy(DamageRect{p.ceRects[i].x0,p.ceRects[i].y0,p.ceRects[i].x1,p.ceRects[i].y1});
            if(bo){nvdisp::CopyLayerRect(dst,pitch,lrect,bo,layer.stride/4);++p.layerCpuFrames;bytes+=uint64_t(lrect.x1-lrect.x0)*4*uint32_t(lrect.y1-lrect.y0);}}
    }else{
        (void)p.age.Apply(bb,p.pending,width,height,copyOutside);
        if(bo){nvdisp::CopyLayerRect(dst,pitch,lrect,bo,layer.stride/4);++p.layerCpuFrames;bytes+=uint64_t(lrect.x1-lrect.x0)*4*uint32_t(lrect.y1-lrect.y0);}
    }
    if(!hole.empty()){p.holeSeqFlipped=layer.seq;p.holeFlipped=true;++p.directFrames;}
    p.pending=DamageRects{};
    __asm__ volatile("sfence":::"memory");
    {const uint64_t c1=PresentNowNs();p.copyNs+=c1-c0;p.copiedBytes+=bytes;if((c1-c0)/1000>p.copyMaxUs)p.copyMaxUs=uint32_t((c1-c0)/1000);}
    if(kicked)return 1;   // CeFinishLocked flips it
    if(privateStorage)p.capture.CleanPrivate(bb,p.vram[bb],width,height,pitch*4);
    if(bo)rows.Add(lrect.y0,lrect.y1);
    TraceSlotWrite(o,bb,rows,"software-cpu");
    if(!scanning)f.tag[bb]=0;
    if(!scanning&&f.Present(bb)<0){g_driver.Tick(DisplayTickUnavailableLocked());return g_driver.Live(o)?0:-1;}
    ++p.frames;NoteFrame(p);
    return 1;
}
// Never blocks on a flip. The damage is first diffed against the head's shadow; what
// really changed joins the head's pending changes. With nothing in flight they are copied
// and flipped now (shown at the next vblank); with a flip still armed (a client commit
// woke the loop mid-frame) they wait, and the poll after the LOADV flips them, so each
// vblank costs at most one copy, always into the buffer that missed the fewest frames
// (D2's mailbox rendered such frames into the third buffer, which then needed the whole
// drag history: 10-16 ms copies). `src` is the output's top-left pixel in the
// compositor back buffer; `damageIn` is output-local.
// Zero-copy step 2: the hole the compositor asked for this frame (compositor thread; applied
// by the next head-0 present that gets the lock).
CompositorDirectHole g_holeReq{};bool g_holeReqOn=false;
volatile bool g_directOff=false;   // `nv-disp direct off`: windows are composed as before
// The layer filling the hole has a frame the last flip did not copy, or the hole changed.
bool HoleNeedsFlip(const NvPresenterState& p){
    if(p.hole.empty())return false;
    if(!p.holeFlipped)return true;
    NvLayer l{};
    return NvLayerGet(p.holeSlot,p.holeIdentity,&l,false)&&l.seq!=p.holeSeqFlipped;
}
int PresentOutput(uint32_t o,const uint32_t* src,uint32_t srcStride,const DamageRects& damageIn){
    const uint64_t t0=PresentNowNs();
    auto& p=g_presenter[o];
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock)){++p.busy;return kPresenterBusy;}
    auto& f=g_driver.f[o];
    if(!p.active||!g_driver.Live(o)){NvAuxRelease(lock);return -1;}
    const uint32_t unavailable=DisplayTickUnavailableLocked();
    if(unavailable&(1u<<o)){NvAuxRelease(lock);return kPresenterBusy;}
    g_driver.Tick(unavailable);
    if(!g_driver.Live(o)){NvAuxRelease(lock);return -1;}
    const uint32_t width=p.width,height=p.height;
    if(o==0&&p.ceInflight&&!CeFinishLocked(true)){
        NvAuxRelease(lock);
        return kPresenterBusy; // defer the shadow update until CE stops reading it
    }
    DamageRects input=damageIn;
    if(p.needFull){input=DamageRects::Full(width,height);p.needFull=false;}
    // Only what really changed against the shadow goes over the link (D3).
    DamageRects changed;
    const uint64_t d0=PresentNowNs();
    if(o==0){
        // Zero-copy step 2: take the requested hole (clipped to the head). The old one, where
        // it is no longer a hole, is refreshed into the shadow and rewritten in every buffer.
        DamageRect want{};
        if(g_holeReqOn)want=nvdisp::ClipRect(DamageRect{g_holeReq.x0,g_holeReq.y0,g_holeReq.x1,g_holeReq.y1},width,height);
        const DamageRect was=p.hole;
        const bool other=!(want==was)||(!want.empty()&&(g_holeReq.slot!=p.holeSlot||g_holeReq.identity!=p.holeIdentity));
        if(other){
            if(p.shadow&&p.shadowValid&&nvdisp::RepairHole(src,srcStride,p.shadow,width,width,height,was,DamageRect{},changed))++p.holeRepairs;
            p.hole=want;p.holeSlot=g_holeReqOn?g_holeReq.slot:0;p.holeIdentity=g_holeReqOn?g_holeReq.identity:0;p.holeFlipped=false;
        }
    }
    if(!p.shadow||!p.shadowValid){
        changed=DamageRects::Full(width,height);
        if(p.shadow){for(uint32_t y=0;y<height;++y)__builtin_memcpy(p.shadow+uint64_t(y)*width,src+uint64_t(y)*srcStride,uint64_t(width)*4);p.shadowValid=true;}
    }else{
        if(input.full){input=DamageRects::Rows(0,height,width);++p.fullDiffs;}
        const DamageRect hole=o==0?p.hole:DamageRect{};
        for(uint32_t i=0;i<input.count;++i)p.compared+=nvdisp::HoleDiff(src,srcStride,p.shadow,width,width,height,input.rects[i],hole,changed);
    }
    p.diffNs+=PresentNowNs()-d0;
    p.pending.AddAll(changed);
    if(p.pending.empty()&&!p.pending.full&&!(o==0&&HoleNeedsFlip(p))){++p.unchanged;NvAuxRelease(lock);NoteCpu(p,t0);return 0;}
    if(changed.empty()&&!changed.full)++p.unchanged;
    if(f.state==nvdisp::FlipState::Armed||(o==0&&__atomic_load_n(&g_head0Fence,__ATOMIC_ACQUIRE))){++p.deferred;NvAuxRelease(lock);NoteCpu(p,t0);return 1;}
    const int r=FlipPendingLocked(o,src,srcStride);
    NvAuxRelease(lock);
    NoteCpu(p,t0);
    return r;
}
uint64_t g_wakeAtUs=0;uint32_t g_wakePeriodUs=16667;
void NoteLoopPresent(){
    if(g_loopPresented)return;
    g_loopPresented=true;const uint64_t now=g_backend.nowUs();g_loopFirstUs=now;
    if(g_wakeAtUs){const int64_t late=int64_t(now)-int64_t(g_wakeAtUs);
        ++g_wakeHist[late<0?0:late<1000?1:late<2000?2:late<4000?3:late<8000?4:5];}
    const auto& f=g_driver.f[0];
    if(f.vtotal)++g_armLineHist[uint64_t(g_backend.rd(nvdisp::RegRgPos(0))&0xffff)*8/f.vtotal>7?7:uint64_t(g_backend.rd(nvdisp::RegRgPos(0))&0xffff)*8/f.vtotal];
}
int NvPrimaryPresent(const uint32_t* src,uint32_t srcStride,uint32_t width,uint32_t height,const DamageRects& damage){
    auto& p=g_presenter[0];
    NoteLoopPresent();
    if(!p.active||width!=p.width||height!=p.height){p.active=false;g_driver.out0External=false;return -1;}
    const int r=PresentOutput(0,src,srcStride,damage);
    if(r==-1){p.active=false;g_driver.out0External=false;}
    return r;
}
// Output 1 leaves the desktop (failure or `desktop off1`): the compositor drops it from
// the layout at its next frame and the desktop shrinks back to head 0.
void Head1Unpublish(){
    if(!__atomic_exchange_n(&g_head1Rect,0,__ATOMIC_ACQ_REL))return;
    OutputNotifyChanged();CompositorWake();
}
// ---- output 1 as a compositor output backend (display_output.h)
uint32_t Head1Count(){return __atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE)?1u:0u;}
bool Head1Info(uint32_t id,OutputInfo* out){
    const uint64_t r=__atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE);
    if(id||!out||!r)return false;
    *out=OutputInfo{};
    out->connected=out->enabled=true;
    out->x=int32_t(r&0xffff);out->y=0;out->w=uint32_t((r>>16)&0xffff);out->h=uint32_t((r>>32)&0xffff);
    out->stride=uint32_t(r>>48)*64;out->format=OutputFormatXrgb8888;
    out->refreshMhz=g_driver.f[1].frameUs?uint32_t(1000000000ull/g_driver.f[1].frameUs):60000;
    out->scalePercent=WmGetAppliedScale();
    const char name[]="BROOK-2",make[]="nv-disp head1";
    for(uint32_t i=0;i<sizeof(name);++i)out->name[i]=name[i];
    for(uint32_t i=0;i<sizeof(make)&&i<sizeof(out->make)-1;++i)out->make[i]=make[i];
    return true;
}
int Head1Enable(uint32_t id){return id?-1:0;}
int Head1Disable(uint32_t){return -1;}
// Compositor thread, g_scanoutMappingLock held (CompositorFlipSoftware).
int Head1Present(uint32_t id,const OutputBuffer&,const DamageRects& damage){
    const uint64_t r=__atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE);
    if(id||!r)return -1;
    if(damage.empty())return 0;
    uint32_t stride=0;const uint32_t* src=CompositorPresentSource(&stride);
    const uint32_t x=uint32_t(r&0xffff);
    if(!src||stride<x+g_presenter[1].width)return -1;
    const int res=PresentOutput(1,src+x,stride,damage);
    if(res==kPresenterBusy){g_presenter[1].needFull=true;return 0;}   // this frame's damage is redone in full
    if(res<0){g_presenter[1].active=false;g_driver.out1External=false;Head1Unpublish();return -1;}
    return res;
}
uint32_t Head1Poll(uint32_t){return uint32_t(OutputFlipState::Idle);}
const OutputBackendOps g_head1Ops={
    "nv-head1",Head1Count,Head1Info,Head1Enable,Head1Disable,nullptr,
    Head1Present,Head1Poll,nullptr,nullptr,nullptr,nullptr,
};
bool g_head1Registered=false;
// Vblank-driven compositor pacing. The loop must run once per frame, just after the LOADV
// that put the last armed flip on screen: then the flip completes, the queued frame (if
// any) is armed at once, and the frame rendered in this loop is armed straight away and
// shows at the next vblank. The previous 16 ms timeout free-ran against the 16.67 ms
// frame, so twice per ~second two loops fell in one frame (mailbox replace) and one frame
// got no new image. The wake is predicted from the head's raster position (RG scanline)
// and its measured frame period; the 1 ms tick makes the sleep land 0.3..1.3 ms past the
// LOADV, never before it. With head 1 presented and its LOADV due within 5 ms after head
// 0's, the loop waits for that one too, so neither head's flip is still armed when the
// next frame is presented to it. Returns ms; the nv-aux lock is only try-locked.
// The last wake target (absolute us) and head 0's frame period, for a poll that finds the
// lock busy (dp-idle's AUX link watch): it sleeps to the same LOADV instead of polling
// again in 2 ms, which would run an extra compositor frame inside the current one.
uint32_t MsUntilUs(uint64_t atUs,uint64_t nowUs){
    const uint32_t ms=atUs>nowUs?uint32_t((atUs-nowUs+999)/1000)+1:1;
    return ms>g_wakePeriodUs/1000+2?g_wakePeriodUs/1000+2:ms;}
uint32_t WakeMsLocked(){
    const uint32_t unavailable=NvGlassUnavailableHeadMask();
    const bool first=g_presenter[0].active && g_driver.Live(0) && !(unavailable&1u);
    const bool second=g_presenter[1].active && g_driver.Live(1) && !(unavailable&2u);
    if(!first && !second)return 16;
    const auto& primary=g_driver.f[first ? 0 : 1];
    uint32_t target=primary.UsToWrap(primary.lastVline);
    if(first && second){
        const auto& f1=g_driver.f[1];const uint32_t t1=f1.UsToWrap(f1.lastVline);
        if(t1>target&&t1-target<5000)target=t1;
        if(f1.state==nvdisp::FlipState::Armed&&f1.queued>=0&&t1<target)target=t1;
    }
    const uint64_t now=g_backend.nowUs();
    g_wakePeriodUs=primary.frameUs?primary.frameUs:16667;g_wakeAtUs=now+target+300;
    return MsUntilUs(g_wakeAtUs,now);
}
uint32_t WakeMsUnlocked(){
    const uint64_t now=g_backend.nowUs();
    if(!g_wakeAtUs)return 2;
    uint64_t at=g_wakeAtUs;
    if(at<=now)at+=((now-at)/g_wakePeriodUs+1)*g_wakePeriodUs;   // the same phase, next frame
    return MsUntilUs(at,now);
}
uint32_t NvPrimaryPoll(){
    DirectScanoutRetired retired;
    const uint64_t t0=PresentNowNs();
    if(g_loopPresented){const uint64_t busy=g_backend.nowUs()-g_loopFirstUs;
        ++g_busyHist[busy<2000?0:busy<4000?1:busy<8000?2:busy<16000?3:4];g_loopPresented=false;}
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock)){++g_pollBusy;return g_presenter[0].active?WakeMsUnlocked():2;}
    ReapGlassCaptureLocked();
    uint32_t ms=16;bool lost1=false;
    if(g_driver.AnyLive()){
        const uint32_t unavailable=DisplayTickUnavailableLocked();
        g_driver.Tick(unavailable);
        if(g_presenter[0].ceInflight&&CeFinishLocked())++g_presenter[0].ceFlipsFromPoll;
        // Changes held back while a flip was armed go out once it has landed. The back
        // buffer equals the shadow here (between frames), so it is the copy source.
        for(uint32_t o=0;o<2;++o){
            auto& p=g_presenter[o];
            if(unavailable&(1u<<o))continue;
            if(!p.active||!g_driver.Live(o)||(p.pending.empty()&&!p.pending.full&&!(o==0&&HoleNeedsFlip(p)))||g_driver.f[o].state!=nvdisp::FlipState::Idle||p.ceInflight)continue;
            if(o==0&&__atomic_load_n(&g_head0Fence,__ATOMIC_ACQUIRE))continue;
            uint32_t stride=0;const uint32_t* src=CompositorPresentSource(&stride);
            const uint32_t x=o?uint32_t(__atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE)&0xffff):0;
            if(!src||(o&&!x)||stride<x+p.width)continue;
            (void)FlipPendingLocked(o,src+x,stride);
        }
        ms=WakeMsLocked();
        if(g_presenter[0].ceInflight)ms=1;   // look again soon: the copy lands in a few ms
    }
    if(g_presenter[1].active&&!g_driver.Live(1)){g_presenter[1].active=false;g_driver.out1External=false;lost1=true;}
    if(g_runner.base.clientIsoLimit) retired.CollectLocked();
    NvAuxRelease(lock);
    if(lost1)Head1Unpublish();
    const uint64_t d=PresentNowNs()-t0;g_pollNs+=d;++g_polls;if(d/1000>g_pollMaxUs)g_pollMaxUs=uint32_t(d/1000);
    return ms;
}
// Zero-copy step 2 hooks (compositor thread).
bool NvDirectAvailable(){
    if (g_backend.StaticBar1()) return false;
    const auto& p=g_presenter[0];
    return !g_directOff&&p.active&&p.shadow&&g_ceOps&&!g_ceVerifyOff&&g_driver.Live(0);}
void NvSetHole(const CompositorDirectHole* h){if(h){g_holeReq=*h;g_holeReqOn=true;}else g_holeReqOn=false;}
// Resolve all physical aliases, including a slot from a retired mode. A
// single matching completed receipt is necessary to interpret private pixels.
bool PrivateCaptureSlotLocked(uint32_t head, uint32_t slot, NvGlassPrivateRegion& region)
{
    const auto& p=g_presenter[head];
    region=p.capture.privateRegions[slot];
    const uint64_t vram=p.vram[slot];
    const uint32_t pitch=p.pitchPx*4;
    if(!p.Bar1Matches(slot,vram,uint64_t(pitch)*p.height))return false;
    for (const auto& output : g_presenter) {
        for (const auto& candidate : output.capture.privateRegions) {
            if (!candidate.Occupies(vram,uint64_t(pitch)*p.height)) continue;
            if (&candidate!=&p.capture.privateRegions[slot] || !region.completed ||
                !region.SameLayout(vram,p.width,p.height,pitch)) return false;
        }
    }
    if (region.generation && !region.SameLayout(vram,p.width,p.height,pitch)) region={};
    return true;
}

// A captured frame: the hole as the front buffer shows it (through BAR1), alpha forced.
void NvCaptureHole(uint32_t* dst,uint32_t dstStride,uint32_t width,uint32_t height){
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
    const auto& p=g_presenter[0];const auto& f=g_driver.f[0];
    if(p.active&&g_driver.Live(0)&&!p.hole.empty()&&f.front>=0&&f.front<int8_t(p.nbuf)&&p.px[f.front]){
        const DamageRect c=nvdisp::ClipRect(p.hole,width<p.width?width:p.width,height<p.height?height:p.height);
        NvGlassPrivateRegion region;
        if(PrivateCaptureSlotLocked(0,f.front,region) && !c.empty()){
            const uint32_t* s2=p.px[f.front];
            auto* hole=dst+uint64_t(c.y0)*dstStride+c.x0;
            for(int32_t y=c.y0;y<c.y1;++y)for(int32_t x=c.x0;x<c.x1;++x)
                dst[uint64_t(y)*dstStride+x]=s2[uint64_t(y)*p.pitchPx+x]|0xff000000u;
            region.Mask(hole,c.x1-c.x0,c.y1-c.y0,dstStride,c.x0,c.y0);
        }
    }
    NvAuxRelease(lock);
}
// nv-aux lock held. The in-flight presenter owns its own backing reference
// until the copy completes or its source is quarantined.
void NvLayerRetireLocked(){if(g_presenter[0].ceInflight)(void)CeFinishLocked(true);}
CompositorPrimaryPresenter MakePresenterOps(){CompositorPrimaryPresenter o{NvPrimaryPresent,NvPrimaryPoll};
    o.directAvailable=NvDirectAvailable;o.setHole=NvSetHole;o.captureHole=NvCaptureHole;return o;}
const CompositorPrimaryPresenter g_presenterOps=MakePresenterOps();
// Panic: put A back on screen without waiting or locking (best effort).
void NvPanicHook(){
    if(!g_runnersBuilt||!g_presenter[0].active||!g_driver.Live(0))return;
    auto& f=g_driver.f[0];
    if(f.front==0&&f.armed<0)return;
    f.state=nvdisp::FlipState::Idle;f.queued=-1;f.armed=-1;f.paced=false;
    if (g_backend.StaticBar1()) f.Arm(0);
    else {f.tag[0]=0;(void)f.Present(0);}
}
bool FitsExtraGlassSlot(const LiveFlipper& f)
{
    return f.nbuf==3 && nvdisp::SurfBytes(f.surf[0]) <= nvbar1::kScanoutSlot;
}
void AddExtraGlassSlot(NvPresenterState& p, LiveFlipper& f)
{
    if (!g_glassExtraVram || !g_backend.StaticBar1() || !FitsExtraGlassSlot(f)) return;
    auto extra=f.surf[0];
    extra.vram=g_glassExtraVram+f.head*nvbar1::kScanoutSlot;
    f.SetFourth(extra);
    p.vram[3]=extra.vram;
    p.nbuf=f.nbuf;
}
bool MapPresenter(NvPresenterState& p,LiveFlipper& f,const nvdisp::Surface& third){
    const nvdisp::Surface& a=f.surf[0];
    const uint64_t bytes=uint64_t(a.pitch)*a.height;
    // Reusing a BAR1 pointer after its slot changed layout could copy or
    // clear old private VRAM under the new slot's identity.
    if(!p.Bar1Matches(0,a.vram,bytes) || !p.Bar1Matches(1,f.surf[1].vram,bytes) ||
       (third.vram && !p.Bar1Matches(2,third.vram,bytes)))return false;
    const auto map=[&](unsigned slot,uint64_t offset) {
        if(p.px[slot])return;
        p.px[slot]=MapBar1Surface(offset,bytes);
        if(p.px[slot]) {
            p.bar1Offset[slot]=offset;
            p.bar1Extent[slot]=bytes;
        }
    };
    map(0,a.vram);
    map(1,f.surf[1].vram);
    if(third.vram)map(2,third.vram);
    const bool single=g_backend.StaticBar1();
    if(!p.px[0]||(!single&&!p.px[1]))return false;
    if(third.vram&&(p.px[2]||single))f.SetThird(third);
    p.vram[0]=a.vram;p.vram[1]=f.surf[1].vram;p.vram[2]=third.vram;
    p.nbuf=f.nbuf;p.pitchPx=a.pitch/4;p.width=a.width;p.height=a.height;
    AddExtraGlassSlot(p,f);
    p.age.Reset();p.lastUs=0;p.needFull=false;
    for(auto& epoch:p.glassEpoch)epoch=0;
    p.capture.Reset();
    p.captureAfterFlip=0;
    p.glassDamage.Reset();
    if(!p.shadow){
        // Physically contiguous and 2 MiB aligned when the PMM has the run (the CE present
        // path maps it with 2 MiB PTEs); scattered pages otherwise.
        const uint64_t sb=uint64_t(a.width)*a.height*4,big=(sb+0x1fffff)&~0x1fffffull;
        const PhysicalAddress ph=PmmAllocPages(big/4096+512,MemTag::Device,KernelPid);
        if(ph){const uint64_t al=(ph.raw()+0x1fffff)&~0x1fffffull;p.shadow=reinterpret_cast<uint32_t*>(PhysToVirt(PhysicalAddress(al)).raw());p.shadowContig=true;}
        else{const VirtualAddress va=VmmAllocPages((sb+4095)/4096,VMM_WRITABLE|VMM_NO_EXEC,MemTag::Device,KernelPid);
            p.shadow=va?reinterpret_cast<uint32_t*>(va.raw()):nullptr;}}
    p.shadowValid=false;   // the first present copies (and records) the whole head
    p.pending=DamageRects{};
    return true;
}
// Preserve the primary GOP frame and clear every other mapped slot before
// handing the ring to the presenter. The age tracker still repairs stale slots.
void ClearPresenterSlots(uint32_t head,uint32_t first){
    auto& p=g_presenter[head];
    p.lastSlotTrace=0;
    for(auto& frame:p.slotWriteFrame)frame=0;
    const uint64_t count=uint64_t(p.pitchPx)*p.height;
    for(uint32_t slot=first;slot<p.nbuf;++slot) {
        if (!p.px[slot] || (head == g_glassCopyHead && int8_t(slot) == g_glassCopySlot) ||
            (head == g_glassCaptureHead && int8_t(slot) == g_glassCaptureSlot)) continue;
        p.capture.Invalidate(slot);
        for(uint64_t i=0;i<count;++i)p.px[slot][i]=0xff000000u;
        if(p.capture.privateRegions[slot].generation) {
            __asm__ volatile("sfence":::"memory");
            p.capture.CleanPrivate(slot,p.vram[slot],p.width,p.height,p.pitchPx*4);
        }
    }
    __asm__ volatile("sfence":::"memory");
    KPrintf("nv-display: slot clear head=%u slots=%u..%u rows=0..%u\n",head,first,p.nbuf,p.height);
}
// Called with the nv-aux lock held.
bool PresenterOnLocked(){
    auto& p=g_presenter[0];
    if(p.active)return true;
    // An abandoned Glass destination still belongs to the old CE work.
    if(g_glassCopyHead==0||g_glassCaptureSlot>=0||g_glassUncertainHead==0||g_softwareUncertainDestination>=0)return false;
    if(!g_driver.Up0())return false;
    auto& f=g_driver.f[0];
    if(!MapPresenter(p,f,g_driver.HeadZeroThird())){KPrintf("nv-display: BAR1 surface mapping failed\n");(void)g_driver.Down0();return false;}
    // A holds the last GOP frame (AgeRepair::Reset); B and the third are stale.
    ClearPresenterSlots(0,1);
    p.active=true;g_driver.out0External=true;
#if defined(BROOK_NV_GSP)
    g_dpTrace.AwaitFrame(0, f.flipLogN);
#endif
    DisplaySetPanicHook(NvPanicHook);
    KPrintf("nv-display: head 0 presents by flipping (%u buffers), WC=%d\n",p.nbuf,!g_backend.coldBoot&&VmmFramebufferWriteCombining()?1:0);
    return true;
}
// D3, nv-aux lock held: head 1 (enable + window 2, the D1 sequence) joins the desktop as
// output 1 to the right of head 0. Only next to a flipped head 0. Publishing is done by
// the caller after the lock is released (Head1Publish).
bool Presenter1OnLocked(){
    auto& p=g_presenter[1];
    if(p.active)return true;
    if((g_glassCaptureHead==1 && g_glassCaptureSlot>=0) ||
       g_glassCopyHead==1 || g_glassUncertainHead==1 || !g_presenter[0].active||!g_driver.Live(0))return false;
    if(!g_driver.Live(1)){
        if(!(g_head.st.live||g_head.st.paused)&&!ConfigureHead())return false;
        if(!g_driver.Up1(true))return false;   // C and D black before head 1 shows them
    }
    auto& f=g_driver.f[1];
    if(!MapPresenter(p,f,g_driver.HeadOneThird(f.surf[0]))){KPrintf("nv-display: head 1 BAR1 mapping failed\n");(void)g_driver.Down1();return false;}
    // C holds the bring-up test pattern and the others uninitialised VRAM; until the desktop's
    // first head-1 present (after /nix mounts: seconds, or a long boot-time e2fsck) head 1 would
    // show them (27 Nov: "full-screen corruption on the second monitor during the disk repair").
    // Clear every head-1 buffer to black first. The age repair still treats them as stale.
    ClearPresenterSlots(1,0);
    p.age.Stale(0);   // C held the bring-up test pattern, not a desktop frame
    p.active=true;g_driver.out1External=true;
#if defined(BROOK_NV_GSP)
    g_dpTrace.AwaitFrame(1, f.flipLogN);
#endif
    if (g_head.cfg.usageBoundsTrial == g_usageBoundsRequested &&
        (!g_usageBoundsRequested ||
         nvdisp::TrialWindowUsage(g_head.cfg.windowUsage, g_head.cfg.mode) != g_head.cfg.windowUsage))
        BootFeatureApplied(kUsageBoundsFeature);
    KPrintf("nv-display: head 1 presents by flipping (%u buffers) as output 2 at x=%u\n",p.nbuf,g_presenter[0].width);
    return true;
}
void Head1Publish(){
    const auto& p0=g_presenter[0];const auto& p1=g_presenter[1];
    if(!p1.active)return;
    const uint64_t r=uint64_t(p0.width&0xffff)|(uint64_t(p1.width&0xffff)<<16)|(uint64_t(p1.height&0xffff)<<32)|(uint64_t((p1.pitchPx*4/64)&0xffff)<<48);
    if(!g_head1Registered)g_head1Registered=OutputRegisterBackend(&g_head1Ops);
    __atomic_store_n(&g_head1Rect,r,__ATOMIC_RELEASE);
    OutputNotifyChanged();CompositorWake();
}
// nv-aux lock held. The compositor stops presenting to head 1 (it sees !active under this
// lock), then head 1 goes down. The caller unpublishes after releasing the lock.
void Presenter1OffLocked(){
    g_presenter[1].active=false;g_driver.out1External=false;
    (void)g_driver.Down1();
}
void PresenterStatus(){
    for(uint32_t o=0;o<nvdisp::kDriverOutputs;++o){
        nvdisp::NvDisplayDriver<LiveBackend>::Line l;const auto& p=g_presenter[o];
        l.raw("{\"nv_display\":\"presenter\",\"output\":");l.dec(o);l.raw(",\"active\":");l.dec(p.active?1:0);l.raw(",\"buffers\":");l.dec(p.nbuf);
        l.raw(",\"frames\":");l.dec(p.frames);l.raw(",\"busy\":");l.dec(p.busy);l.raw(",\"no_buffer\":");l.dec(p.noBuffer);
        l.raw(",\"frame_avg_us\":");l.dec(p.intervals?uint32_t(p.sumUs/p.intervals):0);l.raw(",\"frame_max_us\":");l.dec(p.maxUs);
        l.raw(",\"frame_hist\":[");for(uint32_t i=0;i<4;++i){if(i)l.raw(",");l.dec(p.hist[i]);}
        l.raw("],\"cpu_ms\":");l.dec(p.cpuNs/1000000);l.raw(",\"cpu_max_us\":");l.dec(p.cpuMaxUs);l.raw("}\n");
        DebugChannelSend(l.t);
    }
    if (g_backend.StaticBar1()) {
        nvdisp::NvDisplayDriver<LiveBackend>::Line l;
        l.raw("{\"nv_display\":\"bar1_pool\",\"blocked_test_fills\":");
        l.dec(__atomic_load_n(&g_backend.blockedBar1Fills,__ATOMIC_RELAXED));l.raw("}\n");
        DebugChannelSend(l.t);
    }
}
nvdisp::UnderflowTotals g_underflow{};   // `nv-disp underflow` running totals (nv-aux lock)
// `driver desktop stats [reset]`: per-head counters over a window (pacing, LOADV, CPU).
struct StatsMark{uint64_t us=0,pollNs=0;uint32_t polls=0;
    uint32_t presents[2]{},completes[2]{},replaced[2]{},loadv[2]{},frames[2]{},hist[2][4]{};uint64_t vblanks[2]{},cpuNs[2]{};
    // Glass retry counters are lifetime totals (stats_glass_retry); the window
    // deltas are reported beside them so a run is not read against since-boot sums.
    uint64_t glassAux[2]{},glassCe[2]{},glassSlot[2]{},glassFence[2]{};};
StatsMark g_mark{};
StatsMark TakeMark(){
    StatsMark m{};m.us=g_backend.nowUs();m.pollNs=g_pollNs;m.polls=g_polls;
    for(uint32_t o=0;o<2;++o){const auto& f=g_driver.f[o];const auto& p=g_presenter[o];
        m.presents[o]=f.st.presents;m.completes[o]=f.st.completes;m.replaced[o]=f.st.replaced;m.vblanks[o]=f.st.vblanks;
        m.loadv[o]=g_driver.Live(o)?g_backend.rd(nvdisp::RegLoadvCounter(o)):0;m.frames[o]=p.frames;m.cpuNs[o]=p.cpuNs;
        for(uint32_t i=0;i<4;++i)m.hist[o][i]=p.hist[i];
        m.glassAux[o]=__atomic_load_n(&p.glassAuxBusy,__ATOMIC_RELAXED);m.glassCe[o]=p.glassCeBusy;
        m.glassSlot[o]=p.glassSlotBusy;m.glassFence[o]=p.glassFenceBusy;}
    return m;
}
void PresenterStats(bool reset){
    const StatsMark now=TakeMark();
    const bool zero=reset||!g_mark.us;
    if(zero){g_mark=now;g_pollMaxUs=0;for(auto& p:g_presenter){p.cpuMaxUs=0;p.compared=p.copiedBytes=p.diffNs=p.copyNs=0;p.unchanged=p.fullDiffs=p.copyMaxUs=p.deferred=0;
            p.glassPartial=p.glassUnchanged=0;
            p.ceFrames=p.ceBytes=p.ceCpuFrames=p.glassFrames=p.glassBytes=p.clientScanouts=0;p.ceVerified=p.ceMismatch=0;p.ceWaitNs=p.ceKicks=p.ceFlipsFromPoll=0;}
        for(auto& v:g_wakeHist)v=0;for(auto& v:g_armLineHist)v=0;for(auto& v:g_busyHist)v=0;}
    const StatsMark& a=g_mark;
    const uint64_t us=now.us-a.us;
    for(uint32_t o=0;o<2;++o){
        nvdisp::NvDisplayDriver<LiveBackend>::Line l;const auto& f=g_driver.f[o];
        l.raw("{\"nv_display\":\"stats\",\"output\":");l.dec(o);l.raw(",\"live\":");l.dec(g_driver.Live(o)?1:0);
        l.raw(",\"us\":");l.dec(us);l.raw(",\"frame_us\":");l.dec(f.frameUs);
        l.raw(",\"presents\":");l.dec(now.presents[o]-a.presents[o]);l.raw(",\"completes\":");l.dec(now.completes[o]-a.completes[o]);
        l.raw(",\"replaced\":");l.dec(now.replaced[o]-a.replaced[o]);l.raw(",\"vblank_bits\":");l.dec(now.vblanks[o]-a.vblanks[o]);
        l.raw(",\"loadv\":");l.dec(uint32_t(now.loadv[o]-a.loadv[o]));l.raw(",\"loadv_now\":");l.dec(now.loadv[o]);
        l.raw(",\"frames\":");l.dec(now.frames[o]-a.frames[o]);
        l.raw(",\"hist\":[");for(uint32_t i=0;i<4;++i){if(i)l.raw(",");l.dec(now.hist[o][i]-a.hist[o][i]);}
        l.raw("],\"cpu_us\":");l.dec((now.cpuNs[o]-a.cpuNs[o])/1000);l.raw(",\"cpu_max_us\":");l.dec(g_presenter[o].cpuMaxUs);l.raw("}\n");
        DebugChannelSend(l.t);
    }
    for(uint32_t o=0;o<2;++o){
        nvdisp::NvDisplayDriver<LiveBackend>::Line c;const auto& p=g_presenter[o];
        c.raw("{\"nv_display\":\"stats_copy\",\"output\":");c.dec(o);c.raw(",\"compared_px\":");c.dec(p.compared);
        c.raw(",\"copied_bytes\":");c.dec(p.copiedBytes);c.raw(",\"diff_us\":");c.dec(p.diffNs/1000);c.raw(",\"copy_us\":");c.dec(p.copyNs/1000);
        c.raw(",\"copy_max_us\":");c.dec(p.copyMaxUs);c.raw(",\"unchanged\":");c.dec(p.unchanged);c.raw(",\"full_diffs\":");c.dec(p.fullDiffs);c.raw(",\"deferred\":");c.dec(p.deferred);
        c.raw(",\"busy\":");c.dec(p.busy);c.raw(",\"no_buffer\":");c.dec(p.noBuffer);
        c.raw("}\n");DebugChannelSend(c.t);
        {   // CE present counters on their own line (the copy line's buffer is full)
            nvdisp::NvDisplayDriver<LiveBackend>::Line ce;
            ce.raw("{\"nv_display\":\"stats_ce\",\"output\":");ce.dec(o);
            ce.raw(",\"ce\":");ce.dec(g_ceOps&&!g_ceVerifyOff?1:0);ce.raw(",\"ce_kicks\":");ce.dec(p.ceKicks);
            ce.raw(",\"ce_wait_us\":");ce.dec(p.ceWaitNs/1000);ce.raw(",\"ce_poll_flips\":");ce.dec(p.ceFlipsFromPoll);ce.raw(",\"shadow_contig\":");ce.dec(p.shadowContig?1:0);ce.raw(",\"ce_frames\":");ce.dec(p.ceFrames);ce.raw(",\"ce_bytes\":");ce.dec(p.ceBytes);
            ce.raw(",\"ce_cpu_frames\":");ce.dec(p.ceCpuFrames);ce.raw(",\"ce_verified\":");ce.dec(p.ceVerified);ce.raw(",\"ce_mismatch\":");ce.dec(p.ceMismatch);
            ce.raw(",\"glass_frames\":");ce.dec(p.glassFrames);ce.raw(",\"glass_bytes\":");ce.dec(p.glassBytes);
            ce.raw(",\"glass_quarantined\":");ce.dec(g_glassUncertainHead==o?1:0);
            ce.raw("}\n");DebugChannelSend(ce.t);
            nvdisp::NvDisplayDriver<LiveBackend>::Line damage;
            damage.raw("{\"nv_display\":\"stats_glass_damage\",\"output\":");damage.dec(o);
            damage.raw(",\"glass_partial\":");damage.dec(p.glassPartial);
            damage.raw(",\"glass_unchanged\":");damage.dec(p.glassUnchanged);
            damage.raw("}\n");DebugChannelSend(damage.t);
            nvdisp::NvDisplayDriver<LiveBackend>::Line direct;
            direct.raw("{\"nv_display\":\"stats_fullscreen_copy\",\"output\":");direct.dec(o);
            direct.raw(",\"copies\":");direct.dec(p.glassFullscreenCopies);
            direct.raw(",\"block_copies\":");direct.dec(p.glassFullscreenBlockCopies);
            direct.raw(",\"scanouts\":");direct.dec(p.clientScanouts);
            direct.raw("}\n");DebugChannelSend(direct.t);
        }
        {   // lifetime counters, including lock misses outside nv-aux; "window" = since the stats mark
            nvdisp::NvDisplayDriver<LiveBackend>::Line retry;
            retry.raw("{\"nv_display\":\"stats_glass_retry\",\"output\":");retry.dec(o);
            retry.raw(",\"aux_busy\":");retry.dec(__atomic_load_n(&p.glassAuxBusy,__ATOMIC_RELAXED));
            retry.raw(",\"ce_busy\":");retry.dec(p.glassCeBusy);
            retry.raw(",\"slot_busy\":");retry.dec(p.glassSlotBusy);
            retry.raw(",\"fence_busy\":");retry.dec(p.glassFenceBusy);
            retry.raw(",\"ce_refused\":");retry.dec(p.glassCeRefused);
            retry.raw(",\"ce_write_owned\":");retry.dec(p.ceWriteOwned);
            retry.raw(",\"software_ce_quarantined\":");retry.dec(o==0&&g_softwareUncertainDestination>=0);
            retry.raw(",\"cpu_refused\":");retry.dec(__atomic_load_n(&g_cpuScanoutRefused,__ATOMIC_RELAXED));
            retry.raw(",\"window\":{\"aux_busy\":");retry.dec(now.glassAux[o]-a.glassAux[o]);
            retry.raw(",\"ce_busy\":");retry.dec(now.glassCe[o]-a.glassCe[o]);
            retry.raw(",\"slot_busy\":");retry.dec(now.glassSlot[o]-a.glassSlot[o]);
            retry.raw(",\"fence_busy\":");retry.dec(now.glassFence[o]-a.glassFence[o]);
            retry.raw("}}\n");DebugChannelSend(retry.t);
        }
        if(o==0){
            nvdisp::NvDisplayDriver<LiveBackend>::Line zc;const NvLayerStats ls=NvLayerStatsGet();
            zc.raw("{\"nv_display\":\"stats_direct\",\"direct_frames\":");zc.dec(p.directFrames);zc.raw(",\"layer_ce\":");zc.dec(p.layerCeFrames);
            zc.raw(",\"layer_cpu\":");zc.dec(p.layerCpuFrames);zc.raw(",\"hole_repairs\":");zc.dec(p.holeRepairs);zc.raw(",\"layer_missing\":");zc.dec(p.layerMissing);
            zc.raw(",\"layer_verified\":");zc.dec(p.layerVerified);zc.raw(",\"hole\":[");zc.dec(uint32_t(p.hole.x0));zc.raw(",");zc.dec(uint32_t(p.hole.y0));zc.raw(",");zc.dec(uint32_t(p.hole.x1));zc.raw(",");zc.dec(uint32_t(p.hole.y1));
            zc.raw("],\"layer_sets\":");zc.dec(ls.sets);zc.raw(",\"layer_detaches\":");zc.dec(ls.detaches);zc.raw(",\"layer_retires\":");zc.dec(ls.retires);
            zc.raw("}\n");DebugChannelSend(zc.t);
        }
    }
    {   // compositor frame cost and escalations (zeroed with the window)
        const CompositorFrameStats cs=CompositorReadFrameStats(zero);
        nvdisp::NvDisplayDriver<LiveBackend>::Line c;
        auto hist=[&](const char* k,const uint32_t (&h)[6]){c.raw(",\"");c.raw(k);c.raw("\":[");for(uint32_t i=0;i<6;++i){if(i)c.raw(",");c.dec(h[i]);}c.raw("]");};
        c.raw("{\"nv_display\":\"stats_frame\",\"loops\":");c.dec(cs.loops);
        c.raw(",\"compose_us\":");c.dec(cs.composeNs/1000);c.raw(",\"present_us\":");c.dec(cs.presentNs/1000);
        c.raw(",\"compose_max\":");c.dec(cs.composeMaxUs);c.raw(",\"present_max\":");c.dec(cs.presentMaxUs);c.raw(",\"loop_max\":");c.dec(cs.loopMaxUs);
        hist("compose",cs.composeHist);hist("present",cs.presentHist);hist("loop",cs.loopHist);
        c.raw(",\"damage_mpx\":");c.dec(cs.damagePixels/1000000);c.raw("}\n");DebugChannelSend(c.t);
        nvdisp::NvDisplayDriver<LiveBackend>::Line e;
        e.raw("{\"nv_display\":\"stats_escalate\",\"flips\":");e.dec(cs.flips);e.raw(",\"full_flips\":");e.dec(cs.fullFlips);
        e.raw(",\"all_marks\":");e.dec(cs.allMarks);e.raw(",\"force\":");e.dec(cs.fullForce);e.raw(",\"requested\":");e.dec(cs.fullRequested);
        e.raw(",\"global\":");e.dec(cs.fullGlobal);e.raw(",\"gpu\":");e.dec(cs.fullGpu);e.raw(",\"hover_full\":");e.dec(cs.fullHover);
        e.raw(",\"unexplained\":");e.dec(cs.sceneUnexplained);e.raw(",\"scene_local\":");e.dec(cs.sceneLocalized);
        e.raw(",\"shell_local\":");e.dec(cs.shellLocalized);e.raw(",\"hover_local\":");e.dec(cs.hoverLocalized);e.raw("}\n");DebugChannelSend(e.t);
    }
    nvdisp::NvDisplayDriver<LiveBackend>::Line l;
    {nvdisp::NvDisplayDriver<LiveBackend>::Line t;t.raw("{\"nv_display\":\"stats_loop\",\"wake\":[");
        for(uint32_t i=0;i<6;++i){if(i)t.raw(",");t.dec(g_wakeHist[i]);}t.raw("],\"arm_line\":[");
        for(uint32_t i=0;i<8;++i){if(i)t.raw(",");t.dec(g_armLineHist[i]);}t.raw("],\"busy\":[");
        for(uint32_t i=0;i<5;++i){if(i)t.raw(",");t.dec(g_busyHist[i]);}t.raw("]}\n");DebugChannelSend(t.t);}
    {nvdisp::JsonBuf<512> u;nvdisp::UnderflowTotalsJson(u,g_underflow);DebugChannelSend(u.t);} // lifetime; no RM control here
    l.raw("{\"nv_display\":\"stats_poll\",\"us\":");l.dec(us);l.raw(",\"polls\":");l.dec(now.polls-a.polls);
    l.raw(",\"poll_busy\":");l.dec(g_pollBusy);l.raw(",\"poll_cpu_us\":");l.dec((now.pollNs-a.pollNs)/1000);l.raw(",\"poll_max_us\":");l.dec(g_pollMaxUs);l.raw("}\n");
    DebugChannelSend(l.t);
}
// Marker files hold "1\n" (as the Intel opt-ins).
bool MarkerSet(const char* path){auto* f=VfsOpen(path,VFS_O_STREAM);if(!f)return false;
    VnodeStat st{};uint64_t offset=0;char t[2]{};bool ok=!VfsStat(f,&st)&&!st.isDir&&!st.isSymlink&&st.size==2&&
        VfsRead(f,t,2,&offset)==2&&t[0]=='1'&&t[1]=='\n';VfsRelease(f);return ok;}
bool FileExists(const char* path){auto* f=VfsOpen(path,VFS_O_STREAM);if(!f)return false;VfsRelease(f);return true;}
// Board routes from the same pinned VBIOS as the head-1 bring-up. Validate
// each ARM DP protocol/attachment before touching its AUX channel.
struct DpWatchRoute { uint8_t aux, sor, link; };
constexpr DpWatchRoute kDpWatchRoutes[] = {{3, 1, 2}, {4, 2, 1}};
nvdisp::DpLinkWatch g_dpWatch[2]{};
uint64_t g_dpEdidRetry[2]{};
nvdisp::DpEdidRead g_dpEdidRead[2]{};
#if defined(BROOK_NV_GSP)
nvdisp::DpReadmission g_dpReadmission[2]{};
nvdisp::DpRmStream g_dpStream[2]{};
uint32_t g_dpRmDisplayId[2]{};
#endif
bool g_dpWatchEnabled = false;
bool g_dpRecoverEnabled = false;
uint32_t g_dpDesiredHeads = 0;
uint32_t g_dpWatchBusy = 0;
uint32_t g_dpWatchEvents = 0;
#if defined(BROOK_NV_GSP)
bool g_dpDisplayAutostarted = false;
#endif

const char* DpWatchStateName(nvdisp::DpLinkState state)
{
    switch (state) {
    case nvdisp::DpLinkState::Idle: return "inactive";
    case nvdisp::DpLinkState::RouteMismatch: return "route-mismatch";
    case nvdisp::DpLinkState::Disconnected: return "disconnected";
    case nvdisp::DpLinkState::Unreadable: return "unreadable";
    case nvdisp::DpLinkState::Untrained: return "untrained";
    case nvdisp::DpLinkState::Trained: return "trained";
    }
    return "unknown";
}

struct DpWatchIo {
    uint32_t rd(uint32_t reg) { return g_backend.rd(reg); }
    void wr(uint32_t reg, uint32_t value) { g_backend.wr(reg, value); }
    void udelay(uint32_t us) {
        const uint64_t end = g_backend.nowUs() + us;
        while (g_backend.nowUs() < end) g_backend.relax();
    }
};

bool DpRouteAttached(unsigned head)
{
    const auto route = kDpWatchRoutes[head];
    const uint32_t arm = g_backend.rd(nvdisp::RegArm(nvdisp::kChidCore,
                                           nvdisp::c57d::SorSetControl(route.sor)));
    return (arm & 0xffu) == (1u << head) &&
           ((arm >> 8) & 15u) == (route.link == 1 ? nvdisp::c57d::SOR_PROTOCOL_DP_A
                                                : nvdisp::c57d::SOR_PROTOCOL_DP_B);
}

bool DpPresenterModeIntact(unsigned head)
{
    if (!head) return g_driver.Head0Intact();
    // Head 1's native enable sequence owns window 2. RM's active-display
    // book can lack that head even while the pinned SOR/raster is scanning.
    return g_head.st.enabled && g_head.st.windowLive &&
        g_backend.rd(nvdisp::RegArm(nvdisp::kChidCore, nvdisp::c57d::HeadRasterSize(head))) ==
            g_head.cfg.mode.rasterSize &&
        (g_backend.rd(nvdisp::RegArm(nvdisp::kChidCore,
            nvdisp::c57d::WindowSetControl(nvdisp::kDriverWindow[head]))) & 0xfu) == head;
}

bool DpHpd(unsigned head)
{
    if (__atomic_load_n(&g_dpHpdForcedLow, __ATOMIC_ACQUIRE) & (1u << head)) return false;
    DpWatchIo io;
    NvAux<DpWatchIo> aux{io, kDpWatchRoutes[head].aux};
    return (aux.R(0xd958) & 0x10000000u) != 0;
}

// Another owner (dp-idle D3, monitor standby) holds this head's sink.
bool DpHeadHeld(unsigned head)
{
    return DpIdleBlankedAux() == kDpWatchRoutes[head].aux ||
           (__atomic_load_n(&g_standbyOwned, __ATOMIC_ACQUIRE) & (1u << head));
}

bool PauseDpPresentLocked(unsigned head)
{
    auto& reconnect = g_dpReconnect[head];
    if (reconnect.paused) return false;
    reconnect.Pause();
    g_driver.f[head].DropQueuedPresent();
    g_presenter[head].capture.Reset();
    for(auto& epoch:g_presenter[head].glassEpoch)epoch=0;
    g_presenter[head].captureAfterFlip=g_driver.f[head].flipLogN;
    ++g_presenter[head].linkEpoch;
    __atomic_or_fetch(&g_dpPausedHeads, 1u << head, __ATOMIC_RELEASE);
    return true;
}

uint32_t DisplayTickUnavailableLocked()
{
    if (__atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE) && g_dpRecoverEnabled)
        for (unsigned head = 0; head < NvGlassHeads; ++head)
            if (g_driver.Live(head) && !DpHeadHeld(head) &&
                (!DpHpd(head) || !DpRouteAttached(head)))
                (void)PauseDpPresentLocked(head);
    return NvGlassUnavailableHeadMask();
}

bool DpCanRetrain(unsigned head)
{
    const auto& flip = g_driver.f[head];
    return flip.ReadyForLinkRestore() &&
           !g_presenter[head].ceInflight && g_glassCopyHead != head &&
           !(g_glassCaptureSlot >= 0 && g_glassCaptureHead == head) && !g_ceStopPending &&
           !(g_glassUncertainSource && g_glassUncertainHead == head) &&
           (head != 0 || g_softwareUncertainDestination < 0);
}

template<typename Io>
bool ReadDpExact(NvAux<Io>& aux, uint32_t address, uint8_t* bytes, uint32_t size,
                 uint32_t attempts = 1)
{
    uint32_t length = size;
    return aux.Xfer(kAuxNativeRead, address, bytes, length, attempts) == 0 && length == size;
}

// SET_POWER ACK only proves the request got through AUX. Confirm D0 before
// using receiver capabilities or driving a training pattern.
template<typename Io>
int DpSetAndObservePower(NvAux<Io>& aux, Io& io, uint8_t value,
                         uint32_t writeAttempts, unsigned polls, uint8_t& readback)
{
    uint32_t length = 1;
    const int rc = aux.Xfer(kAuxNativeWrite, nvdisp::kDpcdPower, &value, length, writeAttempts);
    if (rc || length != 1) return rc ? rc : -5;
    for (unsigned i = 0; i < polls; ++i) {
        if (value == 1) io.udelay(1000);
        uint8_t observed = 0;
        readback = 0;
        if (!ReadDpExact(aux, nvdisp::kDpcdPower, &observed, 1, 3)) continue;
        readback = observed;
        if ((readback & 7) == value) break;
    }
    return 0;
}

template<typename Io>
bool DpFixedSst(NvAux<Io>& aux)
{
    uint8_t mst = 0, repeaters = 0;
    return ReadDpExact(aux, 0x111, &mst, 1) && !(mst & 1u) &&
           (!ReadDpExact(aux, 0xf0002, &repeaters, 1) || !repeaters);
}

// Native in-place DP link retraining (nouveau dp.c via nv_disp_head.h
// DpTrainer<Recovery>) on a head whose SOR still drives an active DP link:
// clock, lane enables and stream stay as programmed; the trainer drives the
// VBIOS drive-table levels the sink asks for, the SOR training pattern and
// the sink's DPCD training registers. The same sequence brings head 1 up, and
// the simpler fixed-drive variant woke head 0 from D3 on hardware (Nov 22).
// GSP-RM's DP_CTRL refused head 0 every time after a KVM switch (dp_error
// 0x80000000, no lanes done), so this is the first relink tier for both heads.
nvdisp::DpOut g_dpDrive[2]{};
bool g_dpDriveTried[2]{}, g_dpDriveResolved[2]{};
bool DpDriveTableLocked(unsigned head)
{
    if (g_dpDriveTried[head]) return g_dpDriveResolved[head];
    g_dpDriveTried[head] = true;
    if (!ReadVbios()) return false;
    const nvdisp::Vbios v{g_vbios, sizeof(g_vbios)};
    if (nvdisp::VbiosHash(v) != kVbiosHash) return false;
    const auto route = kDpWatchRoutes[head];
    for (uint32_t index = 0; index < 16; ++index) {
        nvdisp::DcbOutp out{};
        if (!nvdisp::ParseDcb(v, index, out)) break;
        if (out.type != 6 || !(out.orMask & (1u << route.sor)) || (out.link == 2 ? 2u : 1u) != route.link) continue;
        if (nvdisp::FindDpOut(v, out.hasht, out.hashm, g_dpDrive[head])) {
            g_dpDriveResolved[head] = true;
            KPrintf("nv-dp-native: head=%u drive table from DCB %u (sor %u link %u)\n", head, index, route.sor, route.link);
            break;
        }
    }
    if (!g_dpDriveResolved[head]) KPrintf("nv-dp-native: head=%u no VBIOS DP drive table\n", head);
    return g_dpDriveResolved[head];
}

int RunDpNativeTrainingLocked(unsigned head, DpWatchIo& io, NvAux<DpWatchIo>& aux,
                              const nvdisp::DpLink& link, nvdisp::DpTrainResult& r,
                              bool verifiedD0)
{
    struct TrainIo {
        DpWatchIo& io;
        NvAux<DpWatchIo>& ax;
        unsigned head;
        uint32_t rd(uint32_t a) { return g_backend.rd(a); }
        void wr(uint32_t a, uint32_t v) { g_backend.wr(a, v); }
        void udelay(uint32_t us) { io.udelay(us); }
        int aux(bool read, uint32_t a, uint8_t* d, uint32_t n) { return ax.Dpcd(read, a, d, n); }
        bool drive(uint32_t, uint8_t pc, uint8_t vs, uint8_t pe, nvdisp::DpCfg& o)
        {
            return nvdisp::DpDrive(nvdisp::Vbios{g_vbios, sizeof(g_vbios)}, g_dpDrive[head], pc, vs, pe, o);
        }
    } trainIo{io, aux, head};
    NvDisplayMarkWritten();
    g_driver.f[head].InvalidatePolicyRoute();
    g_underflow.h[head].InvalidateSample();
    const bool ok = nvdisp::DpTrain<true>(trainIo, link, r, verifiedD0);
    if (ok) { r.err = 0; r.stage = "native: trained"; }
    else if (!r.err) r.err = -5;
    KPrintf("nv-dp-native: head=%u sor=%u link=%u bw=%x lanes=%u ef=%u cr=%u eq=%u cr_tries=%u eq_tries=%u rc=%d stage=%s lane=%02x%02x%02x\n",
            head, link.sor, link.link, link.bw, link.nr, unsigned(link.ef), unsigned(r.cr), unsigned(r.eq),
            r.crTries, r.eqTries, r.err, r.stage, r.stat[0], r.stat[1], r.stat[2]);
    return r.err;
}

int DpNativeRetrainLocked(unsigned head, nvdisp::DpTrainResult& r)
{
    r = nvdisp::DpTrainResult{};
    r.stage = "native: route not an active DP link";
    r.err = -22;
    if (head >= NvGlassHeads || !DpRouteAttached(head)) return r.err;
    const auto route = kDpWatchRoutes[head];
    const uint32_t sor = route.sor * 0x800;
    const uint32_t dp = g_backend.rd(0x61c10c + sor + (route.link == 2 ? 0x80 : 0));
    nvdisp::DpLink link{};
    link.sor = route.sor;
    link.link = route.link;
    link.bw = (g_backend.rd(0x612300 + sor) >> 18) & 0x1f;
    link.nr = __builtin_popcount((dp >> 16) & 15);
    link.ef = (dp & 0x4000) != 0;
    const auto& saved = g_dpReconnect[head];
    if (saved.lanes && nvdisp::DpLinkConfigValid(saved.rate, saved.lanes)) { link.bw = saved.rate; link.nr = saved.lanes; }
    if (!(dp & 1) || !nvdisp::DpLinkConfigValid(link.bw, link.nr)) return r.err;
    r.err = -95;
    r.stage = "native: no VBIOS drive table";
    if (!DpDriveTableLocked(head)) return r.err;
    DpWatchIo io;
    NvAux<DpWatchIo> aux{io, route.aux};
    r.stage = "native: AUX acquire";
    if (const int acquired = aux.Acquire()) {
        if (acquired == -17) aux.Release();
        r.err = acquired;
        return r.err;
    }
    if (aux.Dpcd(true, 0, link.dpcd, sizeof(link.dpcd))) {
        aux.Release();
        r.err = -6;
        r.stage = "native: sink caps";
        return r.err;
    }
    const int rc = RunDpNativeTrainingLocked(head, io, aux, link, r, false);
    aux.Release();
    return rc;
}

#if defined(BROOK_NV_GSP)
struct DpTraceLinkConfig {
    uint64_t at = 0;
    unsigned generation = 0;
    uint8_t rate = 0, lanes = 0;
};
struct DpTraceAuxReply {
    int result = -6;
    uint32_t bytes = 0;
    uint8_t data[3]{};
};
struct DpTraceLaneSample {
    uint64_t at = 0;
    unsigned generation = 0;
    DpTraceAuxReply reply;
};
DpTraceLinkConfig g_dpTraceConfig[2]{};
DpTraceLaneSample g_dpTraceLane[2]{};

struct DpTraceCapture {
    unsigned head, request, generation, count = 0;
    DpTraceAuxReply power{};
    struct Phase {
        nvdisp::DpRmTraceSample rm;
        uint64_t sampledAt;
        struct Route {
            uint32_t sorCtl;
            uint64_t epoch;
            bool hpd;
            DpTraceLaneSample lane;
            DpTraceLinkConfig config;
        } routes[2];
    } phases[3]{};
};

void DpTraceCaptureSample(void* context, const nvdisp::DpRmTraceSample& sample)
{
    auto& trace = *static_cast<DpTraceCapture*>(context);
    if (trace.count >= 3) return;
    auto& phase = trace.phases[trace.count++];
    phase.rm = sample;
    phase.sampledAt = ApicTickCount();
    for (unsigned head = 0; head < NvGlassHeads; ++head) {
        const auto route = kDpWatchRoutes[head];
        auto& row = phase.routes[head];
        row.sorCtl = g_backend.rd(nvdisp::RegArm(nvdisp::kChidCore, nvdisp::c57d::SorSetControl(route.sor)));
        row.epoch = g_presenter[head].linkEpoch;
        row.hpd = DpHpd(head);
        row.config = g_dpTraceConfig[head];
        row.lane = g_dpTraceLane[head];
    }
}

void DpTracePostSequence(DpTraceCapture& trace)
{
    if (!trace.count) return;
    // The existing RM transaction and verification have finished. Read one
    // lane-status sample per present sink, without taking any other lock.
    nvdisp::DpRmTraceSample sample = trace.phases[trace.count-1].rm;
    sample.phase = "post-sequence";
    sample.training = false;
    const uint64_t now = ApicTickCount();
    for (auto& age : sample.ageUs)
        age += 1000 * (now - trace.phases[trace.count-1].sampledAt);
    for (unsigned head = 0; head < NvGlassHeads; ++head) {
        const auto route = kDpWatchRoutes[head];
        auto& lane = g_dpTraceLane[head];
        lane = {ApicTickCount(), trace.generation, {}};
        if (!DpHpd(head) || DpHeadHeld(head)) continue;
        DpWatchIo io;
        NvAux<DpWatchIo> aux{io, route.aux};
        const int acquired = aux.Acquire();
        lane.reply.result = acquired;
        if (!acquired) {
            uint32_t size = 3;
            lane.reply.result = aux.Xfer(kAuxNativeRead,nvdisp::kDpcdLaneStatus,lane.reply.data,size,1);
            if (!lane.reply.result) lane.reply.bytes = size;
        }
        if (acquired == 0 || acquired == -17) aux.Release();
    }
    DpTraceCaptureSample(&trace,sample);
}

void DpTraceReport(const DpTraceCapture& trace)
{
    if (!trace.request) return;
    KPrintf("nv-dp-trace: gen=%u req=%u target=%u preflight_d0=%02x rc=%d/%u\n",
        trace.generation, trace.request, trace.head, trace.power.data[0], trace.power.result, trace.power.bytes);
    for (unsigned index = 0; index < trace.count; ++index) {
        const auto& phase = trace.phases[index];
        const auto& sample = phase.rm;
        for (unsigned head = 0; head < NvGlassHeads; ++head) {
            const auto route = kDpWatchRoutes[head];
            const auto& row = phase.routes[head];
            const auto& lane = row.lane.reply;
            const bool laneKnown = row.lane.generation == trace.generation;
            const bool configKnown = row.config.generation == trace.generation;
            KPrintf("nv-dp-trace: gen=%u req=%u %s ms=%lu h=%u id=%x idok=%u idage_us=%lu\n",
                trace.generation, trace.request, sample.phase, (unsigned long)phase.sampledAt, head,
                sample.ids[head], (sample.activeOk >> head) & 1u, (unsigned long)sample.ageUs[head]);
            KPrintf("nv-dp-trace: gen=%u req=%u %s h=%u aux=%u sor=%u/%u arm=%x hpd=%u epoch=%lu\n",
                trace.generation, trace.request, sample.phase, head, route.aux, route.sor, route.link,
                row.sorCtl, unsigned(row.hpd), (unsigned long)row.epoch);
            KPrintf("nv-dp-trace: gen=%u req=%u %s h=%u dpcd=%02x%02x%02x rc=%d/%u known=%u age_ms=%lu cfg=%02x%02x cfgok=%u cfgage_ms=%lu\n",
                trace.generation, trace.request, sample.phase, head, lane.data[0], lane.data[1], lane.data[2],
                lane.result, lane.bytes, unsigned(laneKnown), (unsigned long)(laneKnown ? phase.sampledAt - row.lane.at : 0),
                row.config.rate, row.config.lanes, unsigned(configKnown),
                (unsigned long)(configKnown ? phase.sampledAt - row.config.at : 0));
        }
        if (sample.training)
            KPrintf("nv-dp-trace: gen=%u req=%u %s wanted=%x/%x got=%x/%x status=%x ok=%u error=%x retry_ms=%u\n",
                trace.generation, trace.request, sample.phase, sample.wantedCommand, sample.wantedData,
                sample.command, sample.data, sample.status, unsigned(sample.controlOk), sample.error, sample.retryMs);
    }
}

void DpTraceRetired(unsigned head, uint64_t sequence)
{
    const auto& flip = g_driver.f[head];
    if (!g_dpTrace.FreshFrame(head, sequence, !(NvGlassUnavailableHeadMask() & (1u << head)))) return;
    const auto& record = flip.flipLog[(sequence - 1) % LiveFlipper::kFlipLog];
    KPrintf("nv-dp-trace: gen=%u first-frame h=%u epoch=%lu flip=%lu frame=%lu loadv=%x slot=%d raw_us=%lu\n",
        g_dpTrace.generation, head, (unsigned long)g_presenter[head].linkEpoch,
        (unsigned long)sequence, (unsigned long)record.tag,
        flip.lastLoadv, int(record.buf), (unsigned long)record.completeUs);
}

void RememberDpStream(unsigned head)
{
    if (g_dpStream[head].tuSize) return;
    const auto route = kDpWatchRoutes[head];
    const uint32_t sor = route.sor * 0x800;
    const uint32_t dp = g_backend.rd(0x61c10c + sor + (route.link == 2 ? 0x80 : 0));
    const uint8_t lanes = __builtin_popcount((dp >> 16) & 15);
    const uint8_t rate = (g_backend.rd(0x612300 + sor) >> 18) & 0x1f;
    if (!(dp & 1) || !nvdisp::DpLinkConfigValid(rate, lanes)) return;
    auto& recovery = g_dpReconnect[head];
    recovery.Remember(rate, lanes);
    const uint32_t base = head * 0x800;
    if (recovery.rate == rate && recovery.lanes == lanes)
        g_dpStream[head] = nvdisp::DpRmSavedStream(head, route.sor, route.link,
            g_backend.rd(0x616568 + base), g_backend.rd(0x61656c + base),
            g_backend.rd(0x616550 + base), dp);
}

bool DpCommittedVideoReady(unsigned head, DpWatchIo& io)
{
    const auto& recovery = g_dpReconnect[head];
    const auto& stream = g_dpStream[head];
    const auto route = kDpWatchRoutes[head];
    return stream.tuSize && nvdisp::ReadDpLiveSource(io, route.sor, route.link)
        .VideoReady(recovery.rate, recovery.lanes, stream.enhancedFraming);
}

void RelinkDisplayLocked(unsigned head, nvdisp::DpTrainResult& result)
{
    using namespace nvdisp;
    auto& recovery = g_dpReconnect[head];
    const auto route = kDpWatchRoutes[head];
    result.err = -22;
    result.stage = "inactive DP route";
    if (!g_presenter[head].active || !g_driver.Live(head) || !DpRouteAttached(head)) return;
    result.err = -11;
    result.stage = "head quiesced, draining existing scanout";
    if (!recovery.paused || !DpCanRetrain(head)) return;
    RememberDpStream(head);
    result.err = -5;
    result.stage = "missing committed SST state";
    const auto& stream = g_dpStream[head];
    if (!stream.tuSize) {
        recovery.Attempt(ApicTickCount(), 0);
        return;
    }

    DpWatchIo io;
    NvAux<DpWatchIo> aux{io, route.aux};
    result.stage = "AUX acquire";
    const int acquired = aux.Acquire();
    if (acquired) {
        if (acquired == -17) aux.Release();
        result.err = acquired;
        recovery.Attempt(ApicTickCount(), 0);
        return;
    }

    const uint64_t epoch = g_presenter[head].linkEpoch;
    const auto current = [&] {
        return DpLiveRecoveryCurrent(g_presenter[head].active && g_driver.Live(head) && recovery.paused,
             DpRouteAttached(head), DpHpd(head), DpHeadHeld(head), DpCanRetrain(head),
             route.sor != kDpWatchRoutes[head ^ 1].sor, g_presenter[head].linkEpoch, epoch);
    };
    if (!current()) {
        aux.Release();
        result.stage = "relink route changed";
        return;
    }
    const auto sinkTrained = [&] {
        uint8_t config[2]{};
        return ReadDpExact(aux, kDpcdLinkBw, config, sizeof(config)) &&
               config[0] == recovery.rate && (config[1] & 0x1f) == recovery.lanes &&
               ReadDpExact(aux, kDpcdLaneStatus, result.stat, 3) &&
               DpLinkTrained(result.stat, recovery.lanes);
    };
    const auto videoReady = [&] {
        return !recovery.injectedPending && current() && DpPresenterModeIntact(head) &&
               DpCommittedVideoReady(head, io);
    };
    const auto readmit = [&] {
        aux.Release();
        recovery.Attempt(ApicTickCount(), 0);
        recovery.RestoreOutcome(true, false);
        result.cr = result.eq = true;
        result.err = 0;
        result.stage = "existing link trained, confirming";
    };
    if (g_dpWatch[head].state == DpLinkState::Trained &&
        sinkTrained() && videoReady()) {
        readmit();
        return;
    }

    uint8_t power = 0;
    DpLink link{};
    link.sor = route.sor;
    link.link = route.link;
    link.bw = recovery.rate;
    link.nr = recovery.lanes;
    link.ef = stream.enhancedFraming;
    auto& caps = link.dpcd;
    g_driver.f[head].InvalidatePolicyRoute();
    const int wake = DpSetAndObservePower(aux, io, 1, 3, 4, power);
    const bool awake = !wake && (power & 7) == 1;
    const bool supported = awake && current() && ReadDpExact(aux, 0, caps, sizeof(caps), 3) &&
        DpReceiverSupportsLiveSst(caps, recovery.rate, recovery.lanes, stream.enhancedFraming) &&
        DpFixedSst(aux);
    const unsigned traceRequest = supported ? g_dpTrace.Request(head, ApicTickCount()) : 0;
    DpTraceCapture traceCapture{head, traceRequest, g_dpTrace.generation};
    if (traceRequest) traceCapture.power = {wake, 1, {power}};
    uint8_t observed[3]{};
    if (supported) (void)ReadDpExact(aux, kDpcdLaneStatus, observed, sizeof(observed));
    const bool routeCurrent = current();
    if (!supported || !routeCurrent) {
        aux.Release();
        result.stage = !routeCurrent ? "relink route changed" : !awake ? "sink D0 unverified" : "fixed SST capabilities";
        KPrintf("nv-dp-watch: head=%u preflight rc=%d d0=%x caps=%02x%02x%02x%02x stage=%s\n",
                head, wake, power, caps[0], caps[1], caps[2], caps[3], result.stage);
        if (routeCurrent) recovery.Attempt(ApicTickCount(), 0);
        return;
    }
    if (sinkTrained() && videoReady()) {
        readmit();
        if (traceRequest) DpTraceReport(traceCapture);
        return;
    }

    DpTrainResult native{};
    native.err = -5;
    native.stage = "presenter mode changed";
    const auto before = ReadDpLiveSource(io, route.sor, route.link);
    bool rmIdle = true;
    const auto sourceCurrent = [&] { return current() && DpPresenterModeIntact(head); };
    if (sourceCurrent()) {
        native.err = -95;
        native.stage = "native: no VBIOS drive table";
        if (DpDriveTableLocked(head)) {
            // Arm diagnostics before issuing a bounded SOR-local power repair.
            if (before.Matches(recovery.rate, recovery.lanes, stream.enhancedFraming) &&
                (!(before.sorPower & 1u) || (before.lanePower & 0xfu) != ((1u << recovery.lanes) - 1)))
                NvDisplayMarkWritten();
            const auto prepared = PrepareDpLiveSource(io, sourceCurrent, link.sor, link.link,
                                                       recovery.rate, recovery.lanes, link.ef);
            const auto after = ReadDpLiveSource(io, route.sor, route.link);
            KPrintf("nv-dp-watch: head=%u source=%s d0=%x caps=%02x%02x%02x%02x lane=%02x%02x%02x\n",
                    head, DpLiveSourceResultName(prepared), power, caps[0], caps[1], caps[2], caps[3],
                    observed[0], observed[1], observed[2]);
            KPrintf("nv-dp-watch: head=%u source regs sor=%x/%x state=%x lanes=%x/%x seq=%x clk=%x ctl=%x pattern=%08x\n",
                    head, before.sorPower, after.sorPower, after.sorState, before.lanePower,
                    after.lanePower, after.laneSequence, before.clock, before.control, after.pattern);
            native.stage = DpLiveSourceResultName(prepared);
            rmIdle = prepared == DpLiveSourceResult::Ready || prepared == DpLiveSourceResult::Restored ||
                     prepared == DpLiveSourceResult::ConfigMismatch;
            if (prepared == DpLiveSourceResult::Ready || prepared == DpLiveSourceResult::Restored) {
                // TPS1 or another non-video pattern blocks readmission, but is
                // the expected starting point for repairing an injected loss.
                if (sourceCurrent() && after.Ready(recovery.rate, recovery.lanes, stream.enhancedFraming))
                    RunDpNativeTrainingLocked(head, io, aux, link, native, true);
                else { rmIdle = false; native.stage = "source changed before training"; }
            }
        }
    }
    aux.Release();
    if (!native.err) {
        recovery.Attempt(ApicTickCount(), 0);
        recovery.RestoreOutcome(true, false);
        result = native;
        result.stage = "native retrain, confirming";
        KPrintf("nv-dp-watch: head=%u relink tier=native ok lane=%02x%02x%02x\n",
                head, native.stat[0], native.stat[1], native.stat[2]);
        if (traceRequest) DpTraceReport(traceCapture);
        return;
    }
    if (!current()) {
        result.stage = "relink route changed";
        return;
    }
    if (!rmIdle) {
        result = native;
        recovery.Attempt(ApicTickCount(), 0);
        if (traceRequest) DpTraceReport(traceCapture);
        return;
    }
    KPrintf("nv-dp-watch: head=%u relink tier=native rc=%d stage=%s; trying RM\n",
            head, native.err, native.stage);

    DpRmResult rm{};
    const DpRmTraceObserver trace{DpTraceCaptureSample, &traceCapture, g_dpTrace.generation};
    g_underflow.h[head].InvalidateSample(); // this stream is about to be re-established
    NvDisplayMarkWritten();
    const bool restored = NvGspDpRetrainLocked(head, route.sor, route.link, recovery.rate,
        recovery.lanes, caps[2], caps[3], stream, rm, result.stage, traceRequest ? &trace : nullptr);
    const bool mayHaveChangedStream = DpRmMayChangeStream(rm.command);
    if (mayHaveChangedStream)
        g_dpRmDisplayId[head] = rm.displayId;
    if (!restored) {
        KPrintf("nv-dp-watch: head=%u RM cmd=%x status=%x control_ok=%u id=%x dp_error=%x retry_ms=%u\n",
                head, rm.command, rm.status, unsigned(rm.controlOk), rm.displayId, rm.trainError, rm.retryMs);
        KPrintf("nv-dp-watch: head=%u route=sor%u/%u anchor=%u caps=%02x%02x%02x%02x dp_cmd=%x dp_data=%x\n",
                head, route.sor, route.link, unsigned(g_driver.Head0Intact()),
                caps[0], caps[1], caps[2], caps[3], rm.trainCommand, rm.trainData);
    }
    recovery.Attempt(ApicTickCount(), rm.retryMs);
    recovery.RestoreOutcome(restored, mayHaveChangedStream);
    if (restored) {
        // The watcher also requires consecutive good samples before resetting
        // the presenter's damage history.
        const int verify = aux.Acquire();
        if (!verify || verify == -17) {
            if (!verify) result.eq = ReadDpExact(aux, kDpcdLaneStatus, result.stat, sizeof(result.stat), 3)
                                    && DpLinkTrained(result.stat, recovery.lanes);
            aux.Release();
        }
        result.cr = result.eq;
        result.err = result.eq ? 0 : -5;
        result.stage = result.eq ? "stream restored, confirming" : "stream restored, link not yet stable";
    }
    if (traceRequest) {
        DpTracePostSequence(traceCapture);
        DpTraceReport(traceCapture);
    }
}
#endif

void RefreshDpPresenterLocked(unsigned head)
{
    auto& presenter = g_presenter[head];
    presenter.needFull = true;
    presenter.shadowValid = false;
    presenter.age.Reset();
    presenter.glassDamage.Reset();
    presenter.capture.Reset();
    for(auto& epoch:presenter.glassEpoch)epoch=0;
    presenter.captureAfterFlip = g_driver.f[head].flipLogN;
    ++presenter.linkEpoch;
#if defined(BROOK_NV_GSP)
    g_dpTrace.AwaitFrame(head, presenter.captureAfterFlip);
#endif
}

bool PollDisplayLink(unsigned head, uint64_t now, bool hpdEvent, uint32_t freshHpd)
{
    using nvdisp::DpLinkState;
    auto& watch = g_dpWatch[head];
    auto& reconnect = g_dpReconnect[head];
    // Watch ahead of the regular DPCD deadline if an armed flip missed
    // several refreshes without HPD. Do not wait for its 250 ms watchdog
    // to tear down a channel that can resume after link training.
    const auto& flip = g_driver.f[head];
    const bool missedVblanks = !reconnect.paused && flip.state == nvdisp::FlipState::Armed &&
        g_backend.nowUs() - flip.armedAtUs >= uint64_t(flip.frameUs)*3;
    if (!hpdEvent && !missedVblanks && now < watch.nextSample) return false;
    const auto route = kDpWatchRoutes[head];
    // A debug HPD-low intentionally changes the recovery gate, not the real
    // AUX/HPD observation or its loss/reconnect counters.
    if (DpHeadHeld(head) || (__atomic_load_n(&g_dpHpdForcedLow, __ATOMIC_ACQUIRE) & (1u << head))) {
        watch.nextSample = now + 2000;
        return false;
    }
    const bool attached = DpRouteAttached(head);
    DpLinkState state = DpLinkState::Idle;
    uint8_t status[6]{};
    bool edidChanged = false, edidRead = false, edidTried = false;
    unsigned lanes = 0;
    uint8_t rate = 0;
    const bool active = g_presenter[head].active && g_driver.Live(head);
    const bool hpd = DpHpd(head);
    if (active && !attached) state = hpd ? DpLinkState::RouteMismatch : DpLinkState::Disconnected;
    if (active && attached) {
#if defined(BROOK_NV_GSP)
        if (g_dpRecoverEnabled) RememberDpStream(head);
#endif
        DpWatchIo io;
        NvAux<DpWatchIo> aux{io, route.aux};
        if (!hpd) state = DpLinkState::Disconnected;
        else {
            state = DpLinkState::Unreadable;
            const int acquired = aux.Acquire();
            if (acquired == 0) {
                // SINK_COUNT through ADJUST_REQUEST. Keep per-transaction
                // retries low: flips and RM share this lock.
                uint8_t link[2]{};
                const bool config = ReadDpExact(aux, 0x100, link, sizeof(link));
                if (config) {
                    lanes = link[1] & 0x1f;
                    rate = link[0];
#if defined(BROOK_NV_GSP)
                    if (g_dpTrace.enabled)
                        g_dpTraceConfig[head] = {now, g_dpTrace.generation, link[0], link[1]};
#endif
                }
                uint32_t laneBytes = 3;
                const int laneResult = aux.Xfer(kAuxNativeRead, nvdisp::kDpcdLaneStatus, status, laneBytes, 1);
#if defined(BROOK_NV_GSP)
                if (g_dpTrace.enabled) {
                    auto& lane = g_dpTraceLane[head];
                    lane = {now, g_dpTrace.generation, {}};
                    lane.reply.result = laneResult;
                    lane.reply.bytes = laneResult ? 0 : laneBytes;
                    memcpy(lane.reply.data, status, sizeof(lane.reply.data));
                }
#endif
                if (!laneResult && laneBytes == 3) {
                    const bool valid = config && nvdisp::DpLinkConfigValid(rate, lanes);
                    const auto statusLanes = valid ? lanes : reconnect.lanes;
                    state = statusLanes == 0 ? DpLinkState::Unreadable :
                        nvdisp::DpLinkTrained(status, statusLanes) ? DpLinkState::Trained : DpLinkState::Untrained;
                    const bool entering = watch.state != state;
                    const bool upd = (status[2] & 0xc0u) != 0;
                    const bool newUpdate = upd && !watch.lastUpdate;
                    const bool edidDue = entering || ((watch.needEdid || hpdEvent || newUpdate) &&
                                                      now >= g_dpEdidRetry[head]);
                    if (edidDue) {
                        edidTried = true;
                        g_dpEdidRetry[head] = now + 5000;
                        g_dpEdidRead[head] = nvdisp::ReadDpEdid(aux, [] { return g_backend.nowUs(); });
                        edidRead = g_dpEdidRead[head].Valid();
                        if (edidRead) edidChanged = watch.Edid(g_dpEdidRead[head].hash);
                    }
                }
                aux.Release();
            } else if (acquired == -17) aux.Release(); // our grant timed out
        }
    }
    const bool update = (status[2] & 0xc0u) != 0;
    const auto previous = watch.state;
    const bool changed = watch.Sample(now, state, update);
    if ((changed && state != DpLinkState::Trained) || edidChanged)
        g_driver.f[head].InvalidatePolicyRoute();
    if (edidRead) watch.needEdid = false;
    else if (hpdEvent || edidTried) watch.needEdid = true;
    if (changed || edidChanged)
        KPrintf("nv-dp-watch: head=%u aux=%u %s -> %s lanes=%u dpcd=%02x%02x%02x edid_changed=%u\n",
                head, route.aux, DpWatchStateName(previous), DpWatchStateName(state), lanes,
                status[0], status[1], status[2], unsigned(edidChanged));
    if (!g_dpRecoverEnabled) return false;
    bool repaint = false;
    if (watch.BlocksPresent())
        repaint = PauseDpPresentLocked(head);
    if (changed && (previous == DpLinkState::Disconnected || previous == DpLinkState::RouteMismatch) &&
        (state == DpLinkState::Untrained || state == DpLinkState::Trained ||
         state == DpLinkState::Unreadable))
        reconnect.Rearm(now);
#if defined(BROOK_NV_GSP)
    // IRQ_HPD from training is useful for an early sample. Only a real
    // matching plug and an elapsed quiet period can refill an exhausted budget.
    reconnect.ObservePlug(now, (freshHpd & g_dpRmDisplayId[head]) != 0);
#else
    (void)freshHpd;
#endif
    const bool trained = state == DpLinkState::Trained &&
        nvdisp::DpLinkConfigValid(rate, lanes);
    if (trained && !reconnect.paused) {
        reconnect.Remember(rate, lanes);
        if (edidRead && rate == reconnect.rate && lanes == reconnect.lanes)
            reconnect.RememberEdid(watch.edidHash);
    }
    bool canConfirm = trained && rate == reconnect.rate && lanes == reconnect.lanes &&
                      reconnect.SinkMatches(watch.edidValid, watch.edidHash) &&
                      g_driver.f[head].PresentDrained() && DpPresenterModeIntact(head);
#if defined(BROOK_NV_GSP)
    if (canConfirm && reconnect.paused) {
        DpWatchIo io;
        canConfirm = DpCommittedVideoReady(head, io);
    }
#endif
    if (reconnect.Observe(now, canConfirm)) {
        RefreshDpPresenterLocked(head);
        __atomic_and_fetch(&g_dpPausedHeads, ~(1u << head), __ATOMIC_RELEASE);
        ++g_dpReadmits[head];
        KPrintf("nv-dp-watch: head=%u readmit=stable hpd=%u train=0 refreshing scanout (readmits=%u)\n",
                head, unsigned(hpd), g_dpReadmits[head]);
        return true;
    }
    return repaint;
}

#if defined(BROOK_NV_GSP)
void TryDpRecoveryLocked(unsigned head, uint64_t now)
{
    const auto& watch = g_dpWatch[head];
    auto& recovery = g_dpReconnect[head];
    const auto& flip = g_driver.f[head];
    const bool stalled = watch.state == nvdisp::DpLinkState::Trained &&
        flip.state == nvdisp::FlipState::Armed &&
        g_backend.nowUs() - flip.armedAtUs >= uint64_t(flip.frameUs)*3;
    if (!recovery.paused || !g_presenter[head].active || !g_driver.Live(head)) return;
    const bool hpd = DpHpd(head);
    if (!hpd || !DpRouteAttached(head)) {
        if (g_dpReadmission[head].Log(now))
            KPrintf("nv-dp-watch: head=%u readmit=%s hpd=%u train=-11\n",
                    head, hpd ? "awaiting-committed-route" : "sink-absent", unsigned(hpd));
        return;
    }
    DpWatchIo io;
    const bool trainedWithStaleSource = watch.state == nvdisp::DpLinkState::Trained &&
                                       !DpCommittedVideoReady(head, io);
    if (!trainedWithStaleSource && !recovery.NeedsRelink(watch.state)) {
        if (stalled && g_dpReadmission[head].Log(now))
            KPrintf("nv-dp-watch: head=%u readmit=awaiting-LOADV hpd=1 train=0\n", head);
        return;
    }
    if (!NvGspDispRmInfoGet().rmUp) return;
    if (!DpCanRetrain(head)) {
        if (g_dpReadmission[head].Log(now))
            KPrintf("nv-dp-watch: head=%u readmit=awaiting-scanout-drain hpd=1 train=-11\n", head);
        return;
    }
    if (!recovery.CanTrain(now, watch.edidValid, watch.edidHash)) return;
    nvdisp::DpTrainResult result{};
    RelinkDisplayLocked(head, result);
    KPrintf("nv-dp-watch: head=%u readmit=relink hpd=%u train=%d stage=%s try=%u\n",
            head, unsigned(DpHpd(head)), result.err, result.stage, recovery.attempts);
}

bool TryDpReadmissionLocked(unsigned head, uint64_t now, bool hpdEvent)
{
    const auto route = kDpWatchRoutes[head];
    auto& admission = g_dpReadmission[head];
    if (!(g_dpDesiredHeads & (1u << head)) || g_driver.Live(head) ||
        DpHeadHeld(head) || !admission.Sample(now, hpdEvent)) return false;
    const bool hpd = DpHpd(head);
    const auto report = [&](const char* reason, int train) {
        if (admission.Log(now) || !train)
            KPrintf("nv-dp-watch: head=%u readmit=%s hpd=%u train=%d\n", head, reason, unsigned(hpd), train);
    };
    if (!admission.Try(now, hpd)) {
        if (!hpd) report("sink-absent", -11);
        return false;
    }
    if (g_presenter[head].ceInflight || g_glassCaptureSlot >= 0 ||
        g_glassCopyHead == head || g_glassUncertainHead == head || g_ceStopPending ||
        (head == 0 && g_softwareUncertainDestination >= 0) ||
        (g_driver.f[head].clientUncertain && !g_driver.f[head].clientStopped)) {
        report("old-scanout-busy", -11);
        return false;
    }
    for (const auto& hold : g_directScanout[head])
        if (hold.prime) { report("old-client-held", -11); return false; }

    DpWatchIo io;
    NvAux<DpWatchIo> aux{io, route.aux};
    const int acquired = aux.Acquire();
    if (acquired) {
        if (acquired == -17) aux.Release();
        report("AUX-acquire", acquired);
        return false;
    }
    uint8_t caps[4]{}, status[6]{}, config[2]{};
    const bool qualified = ReadDpExact(aux, 0, caps, sizeof(caps)) &&
        caps[0] >= 0x11 && caps[1] >= 0x06 && (caps[2] & 0x1f) && DpFixedSst(aux);
    const bool trained = qualified && ReadDpExact(aux, 0x100, config, sizeof(config)) &&
        nvdisp::DpLinkConfigValid(config[0], config[1] & 0x1f) &&
        ReadDpExact(aux, nvdisp::kDpcdLaneStatus, status, 3) &&
        nvdisp::DpLinkTrained(status, config[1] & 0x1f);
    auto& recovery = g_dpReconnect[head];
    if (g_backend.coldBoot && head && qualified) {
        uint8_t base[128]{};
        const auto edid = nvdisp::ReadDpEdid(aux, [] { return g_backend.nowUs(); }, base);
        if (!edid.Valid() || !nvdisp::ColdNativeMode(base) || !nvdisp::ColdLinkCapable(caps) ||
            !recovery.SinkMatches(true, edid.hash)) {
            aux.Release();
            report("cold-secondary-mode", -22);
            return false;
        }
        g_dpWatch[head].Edid(edid.hash);
    } else if (qualified && recovery.edidKnown) {
        const auto edid = nvdisp::ReadDpEdid(aux, [] { return g_backend.nowUs(); });
        if (edid.Valid()) {
            g_dpWatch[head].Edid(edid.hash);
            if (!recovery.SinkMatches(true, edid.hash)) {
                aux.Release();
                report("different-sink-EDID", -22);
                return false;
            }
        }
    }
    aux.Release();
    if (!qualified) { report("sink-qualification", -5); return false; }
    if (head == 0) {
        // Window 0 is an adoption of the existing firmware mode. The known
        // board does not make an unprogrammed raster or SOR a safe mode.
        if (!DpRouteAttached(0) || !g_driver.Head0Intact()) {
            report("no-qualified-GOP-route", -22);
            return false;
        }
        if (!trained) { report("GOP-link-not-trained", -11); return false; }
    }
    // A driver failure may leave the presenter published. Reconstruct only
    // this output through its existing preflight and first-flip path.
    g_presenter[head].active = false;
    const bool ready = head ? Presenter1OnLocked() : PresenterOnLocked();
    if (!ready) { report("presenter-bring-up", -5); return false; }
    RefreshDpPresenterLocked(head);
    RememberDpStream(head);
    if (head && nvdisp::DpLinkConfigValid(g_head.cfg.dp.bw, g_head.cfg.dp.nr))
        recovery.Remember(g_head.cfg.dp.bw, g_head.cfg.dp.nr);
    else if (trained)
        recovery.Remember(config[0], config[1] & 0x1f);
    recovery.streamPending = false;
    recovery.manualPending = false;
    recovery.Rearm(now);
    recovery.rmRetryUntil = 0;
    // Reconfirm through the ordinary trained-link path before Glass requires
    // this head, including when only the second head was absent at boot.
    recovery.Pause();
    __atomic_or_fetch(&g_dpPausedHeads, 1u << head, __ATOMIC_RELEASE);
    g_dpWatch[head].nextSample = now;
    report("presenter-mapped", 0);
    return true;
}
#endif

// ---- Monitor standby (nv_display_standby.h). Ticked from the nv-dp-watch
// thread under the nv-aux lock; the bridge and the live feature setters only
// post requests and configuration.
struct StandbyOps {
    bool repaint = false;
    bool Eligible(unsigned h)
    {
        if (h >= NvGlassHeads) return false;
        const auto state = g_dpWatch[h].state;
        return g_presenter[h].active && g_driver.Live(h) && DpRouteAttached(h) && DpHpd(h) &&
               !g_dpReconnect[h].paused && DpIdleBlankedAux() != kDpWatchRoutes[h].aux &&
               (state == nvdisp::DpLinkState::Trained || state == nvdisp::DpLinkState::Idle);
    }
    bool SinkPresent(unsigned h) { return DpHpd(h); }
    // The owned/blanked masks are published from the machine's state at the
    // end of the same locked tick (PublishStandbyMasksLocked), before any
    // present or watcher step can see the head.
    void Pause(unsigned h)
    {
        g_driver.f[h].DropQueuedPresent();
        g_presenter[h].capture.Reset();
        for (auto& epoch : g_presenter[h].glassEpoch) epoch = 0;
        g_presenter[h].captureAfterFlip = g_driver.f[h].flipLogN;
        ++g_presenter[h].linkEpoch;
        repaint = true;
    }
    void Resume(unsigned h)
    {
        RefreshDpPresenterLocked(h);
        repaint = true;
    }
    int Power(unsigned h, uint8_t value, uint8_t& readback)
    {
        DpWatchIo io;
        NvAux<DpWatchIo> aux{io, kDpWatchRoutes[h].aux};
        if (const int acquired = aux.Acquire()) {
            if (acquired == -17) aux.Release();
            return acquired;
        }
        // DP 1.4 2.5.3.1.2: the sink exits D3 within 1 ms. Read back
        // until it reports D0, at most ten times; D3 needs one readback.
        const int rc = DpSetAndObservePower(aux, io, value, 8, value == 1 ? 10 : 1, readback);
        aux.Release();
        g_driver.f[h].InvalidatePolicyRoute();
        return rc;
    }
    int Link(unsigned h, uint8_t (&status)[4], unsigned& lanes)
    {
        DpWatchIo io;
        NvAux<DpWatchIo> aux{io, kDpWatchRoutes[h].aux};
        if (const int acquired = aux.Acquire()) {
            if (acquired == -17) aux.Release();
            return acquired;
        }
        uint8_t config[2]{};
        int rc = ReadDpExact(aux, 0x100, config, sizeof(config), 3) ? 0 : -5;
        if (!rc) rc = ReadDpExact(aux, nvdisp::kDpcdLaneStatus, status, 4, 3) ? 0 : -5;
        aux.Release();
        lanes = config[1] & 0x1f;
        if (!nvdisp::DpLinkConfigValid(config[0], lanes)) lanes = g_dpReconnect[h].lanes;
        return rc;
    }
    int Retrain(unsigned h, const char*& tier)
    {
        nvdisp::DpTrainResult native{};
        tier = "native";
        const int rc = DpNativeRetrainLocked(h, native);
        if (!rc) return 0;
#if defined(BROOK_NV_GSP)
        if (!NvGspDispRmInfoGet().rmUp) return rc;
        tier = "native+rm";
        RememberDpStream(h);
        const auto& recovery = g_dpReconnect[h];
        const auto& stream = g_dpStream[h];
        if (!recovery.lanes || !stream.tuSize) return rc;
        const auto route = kDpWatchRoutes[h];
        DpWatchIo io;
        NvAux<DpWatchIo> aux{io, route.aux};
        uint8_t caps[4]{};
        if (const int acquired = aux.Acquire()) {
            if (acquired == -17) aux.Release();
            return rc;
        }
        const bool read = ReadDpExact(aux, 0, caps, sizeof(caps), 3);
        aux.Release();
        if (!read) return rc;
        nvdisp::DpRmResult rm{};
        const char* stage = "";
        g_underflow.h[h].InvalidateSample();
        NvDisplayMarkWritten();
        const bool restored = NvGspDpRetrainLocked(h, route.sor, route.link, recovery.rate, recovery.lanes,
                                                   caps[2], caps[3], stream, rm, stage, nullptr);
        if (nvdisp::DpRmMayChangeStream(rm.command)) g_dpRmDisplayId[h] = rm.displayId;
        KPrintf("nv-standby: head=%u RM tier %s stage=%s cmd=%x status=%x id=%x dp_error=%x\n", h,
                restored ? "ok" : "FAILED", stage, rm.command, rm.status, rm.displayId, rm.trainError);
        return restored ? 0 : -5;
#else
        return rc;
#endif
    }
    void Fallback(unsigned h)
    {
        // There is no safe full re-modeset of a live head (the head-0
        // preflight wants the GOP state, head 1's wants the GOP core). The
        // fallback is nv-dp-watch's managed recovery: it holds presents,
        // retries native then RM training on its own schedule, readmits after
        // 2 s of stable lanes, and refills its budget on a real plug.
        (void)PauseDpPresentLocked(h);
        g_dpReconnect[h].RequestManual(ApicTickCount());
        g_dpWatch[h].nextSample = 0;
        KPrintf("nv-standby: head=%u handed to nv-dp-watch managed recovery (presents held, relink queued)\n", h);
        repaint = true;
    }
    template<typename... Args> void Log(const char* format, Args... args) { KPrintf(format, args...); }
};
nvdisp::DisplayStandby<StandbyOps> g_standby;
// Configuration from the live feature setters (lock-free stores).
bool g_standbyReady = false;            // the watch thread ticks the policy
bool g_standbyWant = false;
uint32_t g_standbySeconds = 600;
uint32_t g_standbyMinutes = 10;
uint32_t g_standbyRequestStandby = 0, g_standbyRequestWake = 0;
bool g_standbyRequestActivity = false; // explicit wake: restart the idle timer

void PublishStandbyMasksLocked()
{
    const uint32_t owned = g_standby.OwnedMask(), blanked = g_standby.BlankedMask();
    const bool changed = __atomic_load_n(&g_standbyBlanked, __ATOMIC_ACQUIRE) != blanked;
    __atomic_store_n(&g_standbyOwned, owned, __ATOMIC_RELEASE);
    if (changed) {
        DpGlassRouteChanged(true);
        __atomic_store_n(&g_standbyBlanked, blanked, __ATOMIC_RELEASE);
        DpGlassRouteChanged(false);
    }
}

bool StandbyTickLocked(uint64_t now, uint64_t inputSequence, bool inhibited)
{
    StandbyOps ops;
    const bool want = __atomic_load_n(&g_standbyWant, __ATOMIC_ACQUIRE);
    const uint32_t seconds = __atomic_load_n(&g_standbySeconds, __ATOMIC_ACQUIRE);
    if (g_standby.idle.timeoutSeconds != seconds) g_standby.SetTimeout(ops, seconds, now);
    g_standby.SetEnabled(ops, want, now);
    g_standby.requestStandby |= __atomic_exchange_n(&g_standbyRequestStandby, 0u, __ATOMIC_ACQ_REL);
    g_standby.requestWake |= __atomic_exchange_n(&g_standbyRequestWake, 0u, __ATOMIC_ACQ_REL);
    if (__atomic_exchange_n(&g_standbyRequestActivity, false, __ATOMIC_ACQ_REL)) g_standby.idle.Reset(now);
    g_standby.Tick(ops, now, inputSequence, inhibited);
    PublishStandbyMasksLocked();
    return ops.repaint;
}

// Force the source from video to TPS1 while keeping the SOR, head, clock
// and route programmed. Arm the paused recovery directly because the sink
// can keep reporting trained. This tests recovery, not a physical HPD drop.
bool DpInjectUnlinkLocked(unsigned head, const char* why)
{
    const auto route = kDpWatchRoutes[head];
    if (!DpRouteAttached(head) || !g_driver.Live(head)) {
        KPrintf("nv-dp-watch: head=%u INJECTED %s refused: route not attached or head not live\n", head, why);
        return false;
    }
    using namespace nvdisp;
#if defined(BROOK_NV_GSP)
    RememberDpStream(head);
#endif
    if (!g_dpReconnect[head].lanes) {
        KPrintf("nv-dp-watch: head=%u INJECTED %s refused: missing committed lanes\n", head, why);
        return false;
    }
    const uint32_t reg = DpSourcePatternRegister(route.sor, route.link);
    const uint32_t before = g_backend.rd(reg);
    (void)PauseDpPresentLocked(head);
    g_dpReconnect[head].InjectedUnlink(ApicTickCount());
    NvDisplayMarkWritten();
    g_backend.wr(reg, (before & ~DpSourcePatternMask) | DpSourcePatternTps1);
    const uint32_t after = g_backend.rd(reg);
    const bool applied = DpSourcePatternIs(after, DpSourcePatternTps1, g_dpReconnect[head].lanes);
    if (applied) ++g_dpInjectedUnlinks[head];
    g_dpWatch[head].nextSample = 0;
    KPrintf("nv-dp-watch: head=%u INJECTED %s: SOR%u link %u TPS1=%u pattern %08x -> %08x; recovery armed\n",
            head, why, route.sor, route.link, unsigned(applied), before, after);
    return applied;
}

void StandbyStatusLocked(BridgeReplyBuffer<DebugChannelSend>* lines, unsigned count)
{
    const uint64_t now = ApicTickCount(), nowUs = g_backend.nowUs();
    {
        auto& line = lines[0];
        line.text("{\"nv_standby\":1,");
        line.field("supported", __atomic_load_n(&g_standbyReady, __ATOMIC_ACQUIRE));
        line.text(","); line.field("enabled", g_standby.enabled);
        line.text(","); line.field("timeout_s", g_standby.idle.timeoutSeconds);
        line.text(","); line.field("minutes", __atomic_load_n(&g_standbyMinutes, __ATOMIC_ACQUIRE));
        line.text(","); line.field("idle_ms", now - g_standby.idle.lastActivityMs);
        line.text(","); line.field("idle_fires", g_standby.idleFires);
        line.text(","); line.field("input_wakes", g_standby.inputWakes);
        line.text(","); line.field("owned", g_standby.OwnedMask());
        line.text(","); line.field("blanked", g_standby.BlankedMask());
        line.text(","); line.field("dark", g_standby.DarkMask());
        line.text(","); line.field("hpd_forced_low", __atomic_load_n(&g_dpHpdForcedLow, __ATOMIC_ACQUIRE));
        line.text("}\n");
    }
    for (unsigned h = 0; h < 2 && h + 1 < count; ++h) {
        const auto& s = g_standby.heads[h];
        const auto& f = g_driver.f[h];
        const uint64_t lastFlip = f.flipLogN ? f.flipLog[(f.flipLogN - 1) % LiveFlipper::kFlipLog].completeUs : 0;
        auto& line = lines[h + 1];
        line.text("{\"nv_standby_head\":"); line.number(h);
        line.text(",\"state\":"); line.quoted(nvdisp::StandbyStateName(s.state));
        line.text(","); line.field("power_write", s.powerValue);
        line.text(","); line.field("power_errno", unsigned(s.powerRc < 0 ? -s.powerRc : s.powerRc));
        line.text(","); line.field("power_read", s.powerRead);
        line.text(","); line.field("link_errno", unsigned(s.linkRc < 0 ? -s.linkRc : s.linkRc));
        char hex[9];
        static const char digits[] = "0123456789abcdef";
        for (unsigned i = 0; i < 4; ++i) { hex[2*i] = digits[s.link[i] >> 4]; hex[2*i+1] = digits[s.link[i] & 15]; }
        hex[8] = 0;
        line.text(",\"dpcd_202\":"); line.quoted(hex);
        line.text(","); line.field("retrains", s.retrains);
        line.text(","); line.field("retrain_ok", s.retrainOk);
        line.text(","); line.field("retrain_errno", unsigned(s.retrainRc < 0 ? -s.retrainRc : s.retrainRc));
        line.text(",\"retrain_tier\":"); line.quoted(s.retrainTier);
        line.text(","); line.field("tries", s.tries);
        line.text(","); line.field("standbys", s.standbys);
        line.text(","); line.field("wakes", s.wakes);
        line.text(","); line.field("wake_fails", s.wakeFails);
        line.text(","); line.field("fallbacks", s.fallbacks);
        line.text(","); line.field("restored", s.restored);
        line.text(","); line.field("since_flip_ms", lastFlip && nowUs > lastFlip ? (nowUs - lastFlip) / 1000 : 0);
        line.text(","); line.field("in_state_ms", s.standbyAt ? now - s.standbyAt : 0);
        line.text(","); line.field("watch_readmits", g_dpReadmits[h]);
        line.text(","); line.field("injected_unlinks", g_dpInjectedUnlinks[h]);
        line.text(","); line.field("injected_recovery_pending", g_dpReconnect[h].injectedPending);
        line.text(","); line.field("injected_hpd", g_dpInjectedHpd[h]);
        line.text(",\"watch_state\":"); line.quoted(DpWatchStateName(g_dpWatch[h].state));
        line.text(","); line.field("watch_paused", g_dpReconnect[h].paused);
        line.text(","); line.field("watch_tries", g_dpReconnect[h].attempts);
        line.text(",\"reason\":"); line.quoted(s.reason);
        line.text("}\n");
    }
}

void DpWatchThread(void*)
{
#if defined(BROOK_NV_GSP)
    bool subscribed = false;
#endif
    for (;;) {
        SchedulerSleepMs(g_dpRecoverEnabled ? 100 : 1000);
        if (!ShutdownLaunchAllowed()) return;
        // Idle inhibitors take the WM mutex: sample them outside the nv-aux
        // lock, at most once a second.
        // Only local input wakes the monitors (display_idle.h).
        const uint64_t inputSequence = InputLatestLocalSequence();
        static uint64_t inhibitAt = 0;
        static bool inhibited = false;
        const bool standby = __atomic_load_n(&g_standbyReady, __ATOMIC_ACQUIRE);
        if (standby && ApicTickCount() - inhibitAt >= 1000) {
            const bool active = WmIdleInhibitActive();
            if (active != inhibited) KPrintf("nv-standby: idle inhibit %s\n", active ? "active" : "released");
            inhibited = active;
            inhibitAt = ApicTickCount();
        }
        NvAuxLock* lock = NvAuxSharedLock();
        if (!NvAuxTryAcquire(lock)) {
            __atomic_add_fetch(&g_dpWatchBusy, 1u, __ATOMIC_RELAXED);
            continue;
        }
        ReapGlassCaptureLocked();
        const uint64_t now = ApicTickCount();
        bool hpdEvent = false, repaint = false;
        uint32_t freshHpd = 0;
        uint32_t publish = 0;
        if (standby) repaint |= StandbyTickLocked(now, inputSequence, inhibited);
        const uint32_t injectedPlug = __atomic_exchange_n(&g_dpInjectedPlug, 0u, __ATOMIC_ACQ_REL);
        const uint32_t injectedEvents = __atomic_exchange_n(&g_dpInjectedEvents, 0u, __ATOMIC_ACQ_REL);
        if (injectedEvents)
            KPrintf("nv-dp-watch: INJECTED HPD event heads=%x plug=%x forced_low=%x\n", injectedEvents,
                    injectedPlug, __atomic_load_n(&g_dpHpdForcedLow, __ATOMIC_ACQUIRE));
#if defined(BROOK_NV_GSP)
        if (g_dpRecoverEnabled && NvGspDispRmInfoGet().rmUp) {
            if (!subscribed) {
                const bool events = NvGspDpSubscribeLocked();
                subscribed = true;
                KPrintf("nv-dp-watch: RM HPD and IRQ subscription %s\n", events ? "ready" : "incomplete");
            }
            const uint32_t events = NvGspDpTakeEventsLocked(freshHpd);
            hpdEvent |= events != 0;
            if (hpdEvent) {
                ++g_dpWatchEvents;
                KPrintf("nv-dp-watch: RM HPD/IRQ_HPD mask=%x\n", events);
            }
        }
#endif
        for (unsigned head = 0; head < 2; ++head)
            repaint |= PollDisplayLink(head, now, hpdEvent || (injectedEvents & (1u << head)), freshHpd);
#if defined(BROOK_NV_GSP)
        if (g_dpRecoverEnabled && NvGlassPausedHeadMask()) {
            g_driver.Tick(DisplayTickUnavailableLocked());
            if (g_dpReconnect[0].paused && g_glassCopyHead >= NvGlassHeads &&
                g_glassCaptureSlot < 0)
                (void)CeFinishLocked();
            for (unsigned head = 0; head < 2; ++head)
                if (!DpHeadHeld(head))
                    TryDpRecoveryLocked(head, now);
        }
        if (g_dpRecoverEnabled)
            for (unsigned head = 0; head < NvGlassHeads; ++head)
                if (TryDpReadmissionLocked(head, now, hpdEvent)) publish |= 1u << head;
#endif
        NvAuxRelease(lock);
        if (publish & 1u) {
            NvLayerSetRetireHook(NvLayerRetireLocked);
            CompositorSetPrimaryPresenter(&g_presenterOps);
        }
        if (publish & 2u) Head1Publish();
        repaint |= publish != 0;
        if (repaint) { CompositorMarkDirty(); CompositorWake(); }
#if defined(BROOK_NV_GSP)
        if ((publish & 1u) && !g_dpDisplayAutostarted) {
            g_dpDisplayAutostarted = true;
            NvGspAutostart();
        }
#endif
    }
}

void StandbyBootPolicy()
{
    constexpr char flag[] = "nv-display-standby";
    constexpr char minutesFlag[] = "display-standby-minutes";
    const auto request = BootFeatureRuntimeInitial(flag, features::Platform::Nvidia);
    const auto minutes = BootFeatureRuntimeInitial(minutesFlag, features::Platform::Nvidia);
    const bool on = features::ResolveBootSwitch(request, NvDispStandbyImageDefault());
    uint32_t value = 10;
    if (minutes.data) {
        value = 0;
        for (uint32_t i = 0; i < minutes.size; ++i) value = value * 10 + uint32_t(minutes.data[i] - '0');
    }
    NvDispStandbySetMinutes(value);
    NvDispStandbySetEnabled(on);
    // Ready before reading the Settings display-idle preference (seq-cst
    // pairs with DisplayIdleSet: one of the two applies a racing preference).
    __atomic_store_n(&g_standbyReady, true, __ATOMIC_SEQ_CST);
    uint32_t preference = 0;
    if (DisplayIdlePreference(preference)) {
        if (preference) NvDispStandbySetSeconds(preference);
        NvDispStandbySetEnabled(preference != 0);
        KPrintf("nv-standby: Settings display idle %u s overrides the boot policy\n", preference);
    }
    if (request.data) BootFeatureApplied(flag);
    if (minutes.data) BootFeatureApplied(minutesFlag);
    KPrintf("nv-standby: boot policy %s after %u min (%s)\n", on ? "on" : "off", value,
            request.data ? "features" : "image default");
}

void StartDpWatch()
{
    const bool observe = MarkerSet("/etc/nv-dp-link-watch");
    if (!observe && !g_dpRecoverEnabled) return;
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool match = ReadVbios() &&
        nvdisp::VbiosHash(nvdisp::Vbios{g_vbios, sizeof(g_vbios)}) == kVbiosHash;
#if defined(BROOK_NV_GSP)
    if (match && g_dpRecoverEnabled && !NvGspDispRmInfoGet().rmUp)
        KPrintf("nv-dp-watch: sink discovery available; RM retrain unavailable\n");
    if (match && g_dpRecoverEnabled)
        for (unsigned head = 0; head < 2; ++head)
            if (g_presenter[head].active && DpRouteAttached(head)) RememberDpStream(head);
#endif
    NvAuxRelease(lock);
    if (!match) { KPrintf("nv-dp-watch: board routes not qualified\n"); return; }
    if (!observe && !g_dpRecoverEnabled) return;
    if (auto* thread = KernelThreadCreate("nv_dp_watch", DpWatchThread, nullptr, 3)) {
        __atomic_store_n(&g_dpWatchEnabled, true, __ATOMIC_RELEASE);
        if (g_dpRecoverEnabled) StandbyBootPolicy();
        else KPrintf("nv-standby: unavailable (nv-dp-reconnect off: the watch thread does not tick it)\n");
        SchedulerAddProcess(thread);
    } else KPrintf("nv-dp-watch: thread start failed\n");
}

void DpWatchStatus()
{
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const nvdisp::DpLinkWatch snapshot[] = {g_dpWatch[0], g_dpWatch[1]};
    const nvdisp::DpReconnect recovery[] = {g_dpReconnect[0], g_dpReconnect[1]};
    const bool drained[] = {
        recovery[0].paused && DpCanRetrain(0),
        recovery[1].paused && DpCanRetrain(1)
    };
    const nvdisp::DpEdidRead edid[] = {g_dpEdidRead[0], g_dpEdidRead[1]};
    const uint32_t events = g_dpWatchEvents;
    const bool recoveryEnabled = g_dpRecoverEnabled && __atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE);
    NvAuxRelease(lock);
    for (unsigned head = 0; head < 2; ++head) {
        const auto& watch = snapshot[head];
        BridgeReplyBuffer<DebugChannelSend> line;
        line.text("{\"nv_dp_watch\":1,");
        line.field("enabled", __atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE));
        line.text(","); line.field("recovery", recoveryEnabled);
        line.text(","); line.field("head", head);
        line.text(","); line.field("aux", kDpWatchRoutes[head].aux);
        line.text(",\"state\":"); line.quoted(DpWatchStateName(watch.state));
        line.text(","); line.field("losses", watch.losses);
        line.text(","); line.field("reconnects", watch.reconnects);
        line.text(","); line.field("sink_updates", watch.sinkUpdates);
        line.text(","); line.field("edid_changes", watch.edidChanges);
        line.text(","); line.field("edid_valid", watch.edidValid);
        line.text(","); line.field("hpd_irq_wakes", events);
        line.text(","); line.field("train_tries", recovery[head].attempts);
        line.text(","); line.field("stream_pending", recovery[head].streamPending);
        line.text(","); line.field("present_paused", recovery[head].paused);
        line.text(","); line.field("drain_ready", drained[head]);
        line.text(","); line.field("manual_pending", recovery[head].manualPending);
        line.text(","); line.field("retry_exhausted", recovery[head].Exhausted());
        line.text(","); line.field("next_attempt_ms", recovery[head].nextAttempt);
        line.text(","); line.field("confirm_samples", recovery[head].confirmed);
        line.text(","); line.field("busy", __atomic_load_n(&g_dpWatchBusy, __ATOMIC_RELAXED));
        line.text(",\"edid_result\":"); line.quoted(edid[head].stage ? edid[head].stage : "ok");
        line.text(","); line.field("edid_block", edid[head].block);
        line.text(","); line.field("edid_errno", edid[head].error < 0 ? -edid[head].error : edid[head].error);
        line.text(","); line.field("saved_rate", recovery[head].rate);
        line.text(","); line.field("saved_lanes", recovery[head].lanes);
        line.text("}\n"); line.send();
    }
}

#if defined(BROOK_NV_GSP)
// A headless boot has neither a trained stream nor a scanout surface.
// Keep the original RAM desktop until the first real flip. No warm-relink
// code runs on the unprogrammed primary.
bool ColdBoardLocked()
{
    EnsureRunners();
    if (g_driver.AnyLive() || g_runner.st.live || g_head.st.live ||
        !Configure() || g_backend.rd(0) != 0x164000a1 ||
        g_backend.bar1Size != nvdisp::kColdEnd || g_backend.StaticBar1() ||
        !ReadVbios() || nvdisp::VbiosHash({g_vbios,sizeof(g_vbios)}) != kVbiosHash)
        return false;
    g_backend.coldBoot = true;
    g_runner.base = nvdisp::ColdWindowConfig();
    g_driver.b = &g_backend;
    g_driver.r0 = &g_runner;
    g_driver.r1 = &g_head;
    return true;
}

bool ColdSinkLocked(uint64_t& hash, const char*& stage)
{
    stage = "hpd-low";
    if (!DpHpd(0)) return false;
    DpWatchIo io;
    NvAux<DpWatchIo> aux{io,kDpWatchRoutes[0].aux};
    stage = "aux-busy";
    const int rc = aux.Acquire();
    if (rc) {
        if (rc == -17) aux.Release();
        return false;
    }
    uint8_t caps[4]{}, base[128]{};
    stage = "dpcd";
    bool ok = ReadDpExact(aux, 0, caps, sizeof(caps)) &&
              nvdisp::ColdLinkCapable(caps) && DpFixedSst(aux);
    if (ok) {
        auto& edid = g_dpEdidRead[0];
        edid = nvdisp::ReadDpEdid(aux, [] { return g_backend.nowUs(); }, base);
        stage = edid.Valid() ? "preferred-mode" : edid.stage;
        ok = edid.Valid() && nvdisp::ColdNativeMode(base);
        if (ok) { hash = edid.hash; stage = "debounce"; }
    }
    aux.Release();
    return ok && DpHpd(0);
}

bool ColdPrimaryLocked(const char*& stage)
{
    using namespace nvdisp;
    stage = "ownership";
    if (!NvGspColdDisplayRangeLocked(g_backend.bar1, kColdStart, kColdEnd) ||
        !g_ceOps || g_driver.AnyLive() || g_runner.st.live || g_head.st.live)
        return false;
    auto& c = g_head.cfg;
    c = ColdPrimaryConfig(g_runner.base);
    c.routeRestore = g_backend.rd(RegRoute(2,2)) & 0x1f;
    c.base.praminRestore = g_runner.base.praminRestore = g_backend.rd(kRegPraminBase);
    g_head.b = &g_backend;
    g_head.quiet = true;
    g_head.auxCh = 3;
    g_head.vb = Vbios{g_vbios,sizeof(g_vbios)};
    stage = "vbios";
    g_head.resolved = ResolveHeadConfig(g_head.vb,0,c,g_head.dpout,kVbiosHash);
    if (!g_head.resolved) return false;
    stage = "preflight";
    g_head.Preflight();
    if (!g_head.st.preflightOk) return false;

    // Clear the first scanout *before* it can be armed. Use the same
    // boot-lifetime mapping as MapPresenter, and order posted BAR1 writes.
    stage = "scanout-map";
    auto& p = g_presenter[0];
    const uint64_t bytes = SurfBytes(c.base.surf[0]);
    if (p.px[0] || !(p.px[0] = MapBar1Surface(kColdStart,bytes))) return false;
    p.bar1Offset[0] = kColdStart;
    p.bar1Extent[0] = bytes;
    memset(p.px[0],0,bytes);
    g_backend.fence();
    if (static_cast<volatile uint32_t*>(p.px[0])[bytes/4-1] || !DpHpd(0)) return false;

    stage = "modeset";
    g_head.Enable(true,~0u,false);
    if (!g_head.st.enabled) return false;
    stage = "release-core";
    if (!g_head.ReleaseColdCore()) return false;
    stage = "post-train";
    if (!DpRouteAttached(0) || !g_driver.Head0Intact() || !DpHpd(0)) return false;
    DpWatchIo io;
    NvAux<DpWatchIo> aux{io,3};
    const int rc = aux.Acquire();
    if (rc) {
        if (rc == -17) aux.Release();
        return false;
    }
    uint8_t lanes[6]{}, config[2]{};
    const bool trained = ReadDpExact(aux,0x100,config,2) && config[0]==0x14 && config[1]==0x84 &&
        ReadDpExact(aux,kDpcdLaneStatus,lanes,3) && DpLinkTrained(lanes,4);
    aux.Release();
    if (!trained) return false;

    // The primary no longer owns the head runner. Keep Glass detached
    // between the first hardware flip and publishing matching geometry.
    stage = "first-flip";
    __atomic_or_fetch(&g_dpPausedHeads,1u,__ATOMIC_RELEASE);
    if (!PresenterOnLocked()) return false;
    g_runner.base.coldWindow = false;
    p.age.Stale(0);
    g_dpReconnect[0].RememberEdid(g_dpEdidRead[0].hash);
    g_dpWatch[0].Edid(g_dpEdidRead[0].hash);
    RememberDpStream(0);
    return true;
}

void ColdStartThread(void*)
{
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool board = ColdBoardLocked();
    NvAuxRelease(lock);
    if (!board) {
        KPrintf("nv-dp-cold: refused stage=board, keeping RAM desktop\n");
        NvGspAutostartHeadless();
        return;
    }
    // Preserve the headless boot's USB/network startup window (the
    // ordinary display autostart includes the last three seconds).
    SchedulerSleepMs(7000);
    if (!ShutdownLaunchAllowed()) return;
    NvGspAutostart();
    NvAuxAcquire(lock);
    const bool ready = NvGspColdDisplayRangeLocked(g_backend.bar1,nvdisp::kColdStart,nvdisp::kColdEnd);
    const bool ce = g_ceOps != nullptr;
    KPrintf("nv-dp-cold: RM ready=%u CE=%u core=%x/%x inst=%x/%x sor1=%x win0=%x raster=%x\n",
        unsigned(ready), unsigned(ce), g_backend.rd(0x6104e0), g_backend.rd(0x610630),
        g_backend.rd(0x610010), g_backend.rd(0x610014), g_backend.rd(0x688320),
        g_backend.rd(0x689000), g_backend.rd(0x68a064));
    NvAuxRelease(lock);
    if (!ready || !ce) return;
    const bool second = !FileExists("/etc/nv-no-second-head");
    nvdisp::ColdAdmission admission;
    const char* lastStage = nullptr;
    for (;;) {
        SchedulerSleepMs(500);
        if (!ShutdownLaunchAllowed()) return;
        if (!NvAuxTryAcquire(lock)) continue;
        uint64_t hash = 0;
        const char* stage = nullptr;
        const bool sink = ColdSinkLocked(hash,stage);
        if (!admission.Ready(sink,hash)) {
            NvAuxRelease(lock);
            if (stage != lastStage) KPrintf("nv-dp-cold: waiting aux=3 stage=%s\n",stage);
            lastStage = stage;
            continue;
        }
        KPrintf("nv-dp-cold: stable native sink, starting head=0 SOR1-B HBR2x4\n");
        const bool ok = ColdPrimaryLocked(stage);
        // Never leave the debug head-1 runner armed with a primary plan.
        g_head.resolved = false;
        g_head.st.preflightOk = false;
        g_head.cfg.coldPrimary = false;
        if (!ok)
            KPrintf("nv-dp-cold: failed stage=%s step=%u cr=%u eq=%u guard=%u warnings=%u\n",
                stage,g_head.st.failAt,unsigned(g_head.tr.cr),unsigned(g_head.tr.eq),
                g_head.st.guardHits,g_head.st.softWarnings);
        NvAuxRelease(lock);
        if (!ok) return;
        break;
    }

    // Drain TTY readers and serialize with frame production. Never take
    // the compositor lock from inside the shared display/RM lock.
    bool installed = false;
    for (unsigned i=0; i<20 && ShutdownLaunchAllowed(); ++i) {
        DisplayFramebufferChange change(true);
        if (change) {
            const auto& p = g_presenter[0];
            installed = CompositorInstallResidentPrimary(g_backend.bar1 + p.vram[0], p.px[0],
                                                          p.width, p.height, p.pitchPx);
            break;
        }
        SchedulerSleepMs(25);
    }
    if (!installed) {
        KPrintf("nv-dp-cold: failed stage=desktop-handoff, retaining RAM desktop\n");
        return;
    }
    NvLayerSetRetireHook(NvLayerRetireLocked);
    CompositorSetPrimaryPresenter(&g_presenterOps);
    NvAuxAcquire(lock);
    g_dpDisplayAutostarted = true;
    g_dpRecoverEnabled = true;
    g_dpDesiredHeads = second ? 3u : 1u;
    __atomic_and_fetch(&g_dpPausedHeads,~1u,__ATOMIC_RELEASE);
    NvAuxRelease(lock);
    KPrintf("nv-dp-cold: primary presented 3840x2160, secondary_requested=%u\n",unsigned(second));
    CompositorMarkDirty();
    CompositorWake();
    StartDpWatch(); // ordinary delayed head-1 admission and standby/relink
}
#endif

void DesktopStartThread(void*){
#if defined(BROOK_NV_GSP)
    const auto flag = BootFeatureOverride("nv-dp-reconnect", features::Platform::Nvidia);
    const bool recover = !flag.data || features::Matches(flag, {"on", 2});
#endif
    const bool second = !FileExists("/etc/nv-no-second-head");
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
#if defined(BROOK_NV_GSP)
    g_dpRecoverEnabled = recover;
    g_dpDesiredHeads = second ? 3u : 1u;
#endif
    EnsureRunners();
    const bool configured=Configure();
    bool ok=false;
    if(configured){g_driver.b=&g_backend;g_driver.r0=&g_runner;g_driver.r1=&g_head;ok=PresenterOnLocked();}
    const bool canWatch = configured && g_dpRecoverEnabled && ReadVbios() &&
        nvdisp::VbiosHash(nvdisp::Vbios{g_vbios, sizeof(g_vbios)}) == kVbiosHash;
    NvAuxRelease(lock);
#if defined(BROOK_NV_GSP)
    if (g_dpTraceBoot)
        KPrintf("nv-dp-trace: boot gop=present configured=%u primary=%u discovery=%u secondary_requested=%u\n",
            unsigned(configured), unsigned(ok), unsigned(canWatch), unsigned(second));
#endif
    if(ok){
        NvLayerSetRetireHook(NvLayerRetireLocked);
        CompositorSetPrimaryPresenter(&g_presenterOps);
        BootFeatureApplied(kRmDisplayFeature);
    }
    else{KPrintf("nv-display: bring-up failed; the desktop stays on the GOP framebuffer\n");if(!canWatch)return;}
    // D3: the second monitor (conn2) joins unless /etc/nv-no-second-head exists. The head-1
    // preflight reads the sink's DPCD first and refuses without one; DP training takes
    // ~1-2 s, during which head 0 presents are deferred (try-lock busy).
    if(ok && second){
        NvAuxAcquire(lock);
        const bool on1=Presenter1OnLocked();
        NvAuxRelease(lock);
        if(on1)Head1Publish();
        else KPrintf("nv-display: head 1 bring-up failed or no sink; the desktop stays on head 0\n");
#if defined(BROOK_NV_GSP)
        if (g_dpTraceBoot) KPrintf("nv-dp-trace: boot secondary=%u\n", unsigned(on1));
#endif
    }
#if defined(BROOK_NV_GSP)
    if (ok) {
        g_dpDisplayAutostarted = true;
        NvGspAutostart();
    }
#endif
    StartDpWatch();
}

} // namespace

bool NvDispStandbySupported() { return __atomic_load_n(&g_standbyReady, __ATOMIC_SEQ_CST); }
void NvDispStandbyRequestWakeAll()
{
    __atomic_store_n(&g_standbyRequestActivity, true, __ATOMIC_RELEASE);
    __atomic_or_fetch(&g_standbyRequestWake, 3u, __ATOMIC_ACQ_REL);
}
uint32_t NvDispStandbyBlankedHeads() { return __atomic_load_n(&g_standbyBlanked, __ATOMIC_ACQUIRE); }
uint32_t NvDispStandbySeconds() { return __atomic_load_n(&g_standbySeconds, __ATOMIC_ACQUIRE); }
void NvDispStandbySetSeconds(uint32_t seconds)
{
    if (!seconds || seconds > 86400) return;
    __atomic_store_n(&g_standbySeconds, seconds, __ATOMIC_RELEASE);
    if (seconds % 60 == 0) __atomic_store_n(&g_standbyMinutes, seconds / 60, __ATOMIC_RELEASE);
}
bool NvDispStandbyEnabled() { return __atomic_load_n(&g_standbyWant, __ATOMIC_ACQUIRE); }
void NvDispStandbySetEnabled(bool on) { __atomic_store_n(&g_standbyWant, on, __ATOMIC_RELEASE); }
unsigned NvDispStandbyMinutes() { return __atomic_load_n(&g_standbyMinutes, __ATOMIC_ACQUIRE); }
void NvDispStandbySetMinutes(unsigned minutes)
{
    if (!minutes || minutes > 1440) return;
    __atomic_store_n(&g_standbyMinutes, uint32_t(minutes), __ATOMIC_RELEASE);
    __atomic_store_n(&g_standbySeconds, uint32_t(minutes) * 60, __ATOMIC_RELEASE);
}
// This trial line images standby on; /etc/nv-display-standby-off opts an image out.
bool NvDispStandbyImageDefault() { return !FileExists("/etc/nv-display-standby-off"); }

// `bridge hardware display ...` (see STANDBY-TEST.md):
//   standby [now] [0|1|all] | wake [0|1|all] | standby status
//   standby on|off | standby minutes <1|5|10|15|30> | standby seconds <10..86400>
//   unlink <0|1> | hpd <0|1> low|high
bool NvDispStandbyHandle(const char* command)
{
    static const char prefix[] = "bridge hardware display";
    const uint32_t n = sizeof(prefix) - 1;
    if (strncmp(command, prefix, n) || (command[n] && command[n] != ' ')) return false;
    const char* p = command + n;
    auto word = [&](const char* w) {
        while (*p == ' ') ++p;
        const char* q = p;
        while (*w) { if (*q != *w) return false; ++q; ++w; }
        if (*q && *q != ' ') return false;
        p = q;
        return true;
    };
    auto number = [&](uint32_t& v) {
        while (*p == ' ') ++p;
        if (*p < '0' || *p > '9') return false;
        v = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + uint32_t(*p - '0'); ++p; if (v > 1000000) return false; }
        return true;
    };
    auto heads = [&](uint32_t& mask) {
        uint32_t h = 0;
        if (word("all")) { mask = 3; return true; }
        while (*p == ' ') ++p;
        if (!*p) { mask = 3; return true; }
        if (!number(h) || h > 1) return false;
        mask = 1u << h;
        return true;
    };
    auto reply = [](const char* key, const char* value, bool ok) {
        BridgeReplyBuffer<DebugChannelSend> line;
        line.text("{\"nv_standby_cmd\":"); line.quoted(key);
        line.text(",\"ok\":"); line.text(ok ? "true" : "false");
        line.text(",\"msg\":"); line.quoted(value);
        line.text("}\n"); line.send();
    };
    const bool ready = __atomic_load_n(&g_standbyReady, __ATOMIC_ACQUIRE);
    uint32_t mask = 0, value = 0;
    if (word("standby")) {
        if (word("status")) {
            BridgeReplyBuffer<DebugChannelSend> lines[3];
            NvAuxLock* lock = NvAuxSharedLock();
            NvAuxAcquire(lock);
            StandbyStatusLocked(lines, 3);
            NvAuxRelease(lock);
            for (auto& line : lines) line.send();
            return true;
        }
        if (word("on") || word("off")) {
            const bool on = p[-1] == 'n';
            NvDispStandbySetEnabled(on);
            KPrintf("nv-standby: bridge set policy %s (live, not persisted)\n", on ? "on" : "off");
            reply("policy", on ? "on" : "off", true);
            return true;
        }
        if (word("minutes")) {
            const bool ok = number(value) && (value == 1 || value == 5 || value == 10 || value == 15 || value == 30);
            if (ok) { NvDispStandbySetMinutes(value); KPrintf("nv-standby: bridge set timeout %u min\n", value); }
            reply("minutes", ok ? "set (live, not persisted)" : "expected 1|5|10|15|30", ok);
            return true;
        }
        if (word("seconds")) {
            const bool ok = number(value) && value >= 10 && value <= 86400;
            if (ok) { __atomic_store_n(&g_standbySeconds, value, __ATOMIC_RELEASE); KPrintf("nv-standby: bridge test timeout %u s\n", value); }
            reply("seconds", ok ? "set (test override until the next minutes change)" : "expected 10..86400", ok);
            return true;
        }
        (void)word("now");
        if (!heads(mask)) { reply("standby", "expected [now] [0|1|all]", false); return true; }
        if (!ready) { reply("standby", "unavailable: nv-dp-watch recovery is not running", false); return true; }
        __atomic_or_fetch(&g_standbyRequestStandby, mask, __ATOMIC_ACQ_REL);
        KPrintf("nv-standby: bridge request standby heads=%x\n", mask);
        reply("standby", "queued; poll `display standby status`", true);
        return true;
    }
    if (word("wake")) {
        // Deliberate wake is an authenticated operator action (as the
        // generic `display wake` in debug_hardware.cpp); input never is.
        if (!DebugChannelReplyAuthenticated()) { reply("wake", "authenticated operator required", false); return true; }
        if (!heads(mask)) { reply("wake", "expected [0|1|all]", false); return true; }
        if (!ready) { reply("wake", "unavailable: nv-dp-watch recovery is not running", false); return true; }
        __atomic_or_fetch(&g_standbyRequestWake, mask, __ATOMIC_ACQ_REL);
        KPrintf("nv-standby: bridge request wake heads=%x\n", mask);
        reply("wake", "queued; poll `display standby status`", true);
        return true;
    }
    if (word("unlink")) {
        if (!number(value) || value > 1) { reply("unlink", "expected unlink <0|1>", false); return true; }
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        const bool held = DpHeadHeld(value);
        const bool ok = !held && g_dpRecoverEnabled && DpInjectUnlinkLocked(value, "unlink");
        NvAuxRelease(lock);
        reply("unlink", held ? "refused: head is in standby or dp-idle" :
              !g_dpRecoverEnabled ? "refused: nv-dp-reconnect recovery is off" :
              ok ? "injected; watch `nv-dp-watch:` lines" : "TPS1 not verified; check `nv-dp-watch:` lines", ok);
        return true;
    }
    if (word("hpd")) {
        if (!number(value) || value > 1) { reply("hpd", "expected hpd <0|1> low|high", false); return true; }
        const bool low = word("low");
        if (!low && !word("high")) { reply("hpd", "expected hpd <0|1> low|high", false); return true; }
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        const bool held = DpHeadHeld(value);
        bool ok = !held && g_dpRecoverEnabled;
        if (ok && low) {
            __atomic_or_fetch(&g_dpHpdForcedLow, 1u << value, __ATOMIC_ACQ_REL);
            // A KVM leaving drops the link too: the source stops the stream.
            (void)DpInjectUnlinkLocked(value, "hpd-low link drop");
        } else if (ok) {
            ok = (__atomic_load_n(&g_dpHpdForcedLow, __ATOMIC_ACQUIRE) & (1u << value)) != 0;
            if (ok) {
                __atomic_and_fetch(&g_dpHpdForcedLow, ~(1u << value), __ATOMIC_ACQ_REL);
                __atomic_or_fetch(&g_dpInjectedPlug, 1u << value, __ATOMIC_ACQ_REL);
            }
        }
        if (ok) {
            ++g_dpInjectedHpd[value];
            g_dpWatch[value].nextSample = 0;
            __atomic_or_fetch(&g_dpInjectedEvents, 1u << value, __ATOMIC_ACQ_REL);
            KPrintf("nv-dp-watch: head=%u INJECTED HPD %s (synthetic; the sink stays powered)\n", value, low ? "deassert" : "assert");
        }
        NvAuxRelease(lock);
        reply("hpd", held ? "refused: head is in standby or dp-idle" :
              !g_dpRecoverEnabled ? "refused: nv-dp-reconnect recovery is off" :
              ok ? "injected; watch `nv-dp-watch:` lines" : "refused: HPD was not forced low", ok);
        return true;
    }
    reply("usage", "display standby [now] [0|1|all] | standby status|on|off | standby minutes N | standby seconds N | wake [0|1|all] | unlink <h> | hpd <h> low|high", false);
    return true;
}

bool NvDispProtectedVramRangeLocked(uint64_t offset, uint64_t bytes)
{
    for (const auto& p : g_presenter)
        for (const auto& region : p.capture.privateRegions)
            if (region.Occupies(offset, bytes)) return true;
    return false;
}
// 27 Nov NVK head freeze diagnostics: display state snapshots (window ARM/status, LOADV, the
// last ring kick read back through BAR1 and through PRAMIN, BAR1's PD3[0] in VRAM). nv-gsp
// registers the PRAMIN reader and the PD3[0] location once its BAR1 identity map is committed.
namespace { uint32_t (*g_snapPramin)(uint64_t)=nullptr;uint64_t g_snapPd3=0,g_snapPd3Want=0;uint32_t g_snapSeq=0; }
void NvDispSetBar1Diag(uint32_t (*pramin)(uint64_t),uint64_t pd3Addr,uint64_t pd3Want){g_snapPramin=pramin;g_snapPd3=pd3Addr;g_snapPd3Want=pd3Want;}
void NvDispSnapLocked(const char* why){
    if(!g_runnersBuilt||!g_configured||!g_backend.ok)return;
    const uint32_t seq=++g_snapSeq;
    uint32_t pd3lo=0,pd3hi=0;
    if(g_snapPramin&&g_snapPd3){pd3lo=g_snapPramin(g_snapPd3);pd3hi=g_snapPramin(g_snapPd3+4);}
    KPrintf("{\"nv_snap\":\"%s\",\"seq\":%u,\"core_st\":\"%x\",\"exc_win\":\"%x\",\"exc_other\":\"%x\",\"pd3\":\"%x%08x\",\"pd3_ok\":%d,\"b1blk\":\"%x\"}\n",
            why,seq,g_backend.rd(nvdisp::RegChnStatus(nvdisp::kChidCore)),g_backend.rd(nvdisp::kRegExcWin),g_backend.rd(nvdisp::kRegExcOther),
            pd3hi,pd3lo,g_snapPd3?((((uint64_t(pd3hi)<<32)|pd3lo)==g_snapPd3Want)?1:0):-1,g_backend.rd(0xb80f40));
    for(uint32_t o=0;o<nvdisp::kDriverOutputs;++o){
        auto& f=g_driver.f[o];
        if(f.state==nvdisp::FlipState::Off)continue;
        const uint32_t ch=nvdisp::ChidWndw(nvdisp::kDriverWindow[o]);
        uint32_t same=0,n=f.lastKickN>32?32:f.lastKickN,b1=0,pm=0;bool diff=false;
        for(uint32_t i=0;i<n&&g_snapPramin;++i){
            const uint64_t a=f.ring+f.lastKickOff+i*4;const uint32_t x=g_backend.vrd(a),y=g_snapPramin(a);
            if(x==y)++same;else if(!diff){diff=true;b1=x;pm=y;}
        }
        const uint32_t want=f.state==nvdisp::FlipState::Armed?f.armedTarget:uint32_t(f.Address(f.front)>>8);
        KPrintf("{\"nv_snap\":%u,\"o\":%u,\"flip\":%u,\"get\":\"%x\",\"put\":\"%x\",\"st\":\"%x\",\"exc\":\"%x\",\"off\":\"%x\",\"want\":\"%x\",\"iso\":\"%x\"}\n",
                seq,o,uint32_t(f.state),g_backend.rd(nvdisp::RegGet(ch)),f.put,g_backend.rd(nvdisp::RegChnStatus(ch)),g_backend.rd(nvdisp::RegExcept(ch)),
                g_backend.rd(nvdisp::RegArm(ch,nvdisp::c57e::SET_OFFSET0)),want,g_backend.rd(nvdisp::RegArm(ch,nvdisp::c57e::SET_CONTEXT_DMA_ISO0)));
        KPrintf("{\"nv_snap_r\":%u,\"o\":%u,\"lv\":\"%x\",\"rg\":\"%x\",\"kick\":\"%x\",\"ring\":\"%u/%u\",\"b1\":\"%x\",\"pm\":\"%x\"}\n",
                seq,o,g_backend.rd(nvdisp::RegLoadvCounter(f.head)),g_backend.rd(nvdisp::RegRgPos(f.head))&0xffff,f.lastKickOff,same,n,b1,pm);
    }
}
void NvDispSnap(const char* why){NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);NvDispSnapLocked(why);NvAuxRelease(lock);}
namespace { void SnapOnFail(uint32_t){NvDispSnapLocked("flip-failed");} }
bool NvDispDrainCePresentLocked() {
    ReapGlassCaptureLocked();
    return g_glassCopyHead >= NvGlassHeads && g_glassCaptureSlot < 0 && CeFinishLocked();
}
void NvDispSetCeStopPendingLocked(bool pending) { g_ceStopPending = pending; }
void NvDispSetCePresent(const NvCeOps* ops) {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(g_pairingCeGeneration)++g_pairingCeGeneration;
#endif
    g_ceOps = ops;
}
void NvDispSetCeReadback(const NvCeOps* ops) { g_ceReadback.SetOps(ops); }
// nv_disp_live.h. Every input is written by its owner under the nv-aux lock (presenter, driver
// output, link watch) or g_dpIdleLock (dp-idle) and read here with single atomic loads, so a
// reader may see a state one transition old: the perf hold debounces "asleep" for 10 s.
uint32_t NvDispAwakeHeads(){
    const uint32_t blanked=DpIdleBlankedAux();
    // dp-idle sleeps only the sink it manages, but it fires on user idleness: once it has, nobody
    // is watching the other head either, so the desktop counts as asleep (no P0 hold overnight
    // because a second monitor stayed lit). Activity wakes dp-idle's sink and with it the hold.
    if(blanked!=~0u)return 0;
    const bool watch=__atomic_load_n(&g_dpWatchEnabled,__ATOMIC_ACQUIRE);
    uint32_t mask=0;
    for(uint32_t h=0;h<nvdisp::kDriverOutputs;++h){
        if(!__atomic_load_n(&g_presenter[h].active,__ATOMIC_ACQUIRE))continue;   // the desktop presents here
        if(__atomic_load_n(reinterpret_cast<const uint8_t*>(&g_driver.out[h]),__ATOMIC_ACQUIRE)!=uint8_t(nvdisp::OutState::Live))continue;
        const uint32_t aux=kDpWatchRoutes[h].aux;
        if(NvAuxSinkDetect(aux)==0)continue;                      // HPD low: unplugged, KVM away, monitor off
        if(__atomic_load_n(&g_standbyBlanked,__ATOMIC_ACQUIRE)&(1u<<h))continue;   // monitor standby (D3)
        if(watch){const auto s=nvdisp::DpLinkState(__atomic_load_n(reinterpret_cast<const uint8_t*>(&g_dpWatch[h].state),__ATOMIC_ACQUIRE));
            if(s!=nvdisp::DpLinkState::Trained&&s!=nvdisp::DpLinkState::Idle)continue;}   // lost, untrained, unreadable, mismatch
        mask|=1u<<h;
    }
    return mask;
}

// Conditions that end Glass on this head until something is rebuilt (no CE, a
// quarantined copy, the head down). Only these may hand the head back to the
// kernel's software presenter (EOPNOTSUPP releases the Glass lease).
static NvGlassRefusal NvGlassHeadRefusalLocked(uint32_t head){
    if(head>=NvGlassHeads)return NvGlassRefusal::HeadOff;
    return NvGlassHeadRefusal(g_driver.out[head]==nvdisp::OutState::Failed,g_driver.Live(head),
        g_presenter[head].active,!head || __atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE)!=0,
        g_ceOps,g_ceStopPending,g_ceVerifyOff,g_glassUncertainSource);
}
static bool NvGlassUsableLocked(uint32_t head){
    return NvGlassHeadRefusalLocked(head)==NvGlassRefusal::None;
}
// The head-0 fence is held for bounded RM work: Glass waits (EAGAIN keeps its
// lease) instead of letting the CPU compositor present an older scene meanwhile.
static bool NvGlassFencedLocked(uint32_t head){
    return !head && __atomic_load_n(&g_head0Fence,__ATOMIC_ACQUIRE);
}
static bool NvGlassReadyLocked(uint32_t head){
    return NvGlassUsableLocked(head) && !NvGlassFencedLocked(head) &&
           !(NvGlassUnavailableHeadMask()&(1u<<head));
}

void NvDispConfigureBootPolicy() {
    g_rmDisplayImage = MarkerSet("/etc/nv-disp-rm");
    g_usageBoundsImage = MarkerSet("/etc/nv-disp-usage-bounds");
    g_glassImage = FileExists("/etc/nv-glass");
    g_glassProvisioned = FileExists("/boot/VKSUP.ELF") && FileExists("/boot/VKRENDER.ELF");
    const auto glass = BootFeatureOverride(kGlassFeature, features::Platform::Nvidia);
    g_glassEnabled = glass.data ? g_glassProvisioned && features::Matches(glass, "on") : g_glassImage;
    g_rmDisplayRequested = features::ResolveBootSwitch(
        BootFeatureOverride(kRmDisplayFeature, features::Platform::Nvidia), g_rmDisplayImage);
    g_usageBoundsRequested = features::ResolveBootSwitch(
        BootFeatureOverride(kUsageBoundsFeature, features::Platform::Nvidia), g_usageBoundsImage);
#if defined(BROOK_NV_GSP)
    // Latch the image opt-in from the initrd before mounting any writable overlay.
    // A reconnect override may veto cold start, but cannot authorize it.
    g_coldStartImage = MarkerSet("/etc/nv-dp-cold-start");
    g_dpTraceBoot = features::Matches(BootFeatureOverride("nv-dp-trace", features::Platform::Nvidia), "on");
    if (g_dpTraceBoot) {
        g_dpTrace.Enable(true);
        BootFeatureApplied("nv-dp-trace");
        KPrintf("nv-dp-trace: armed by boot policy\n");
    }
#endif
    g_bootPolicyReady = true;
}

bool NvDispRmRequested() { return g_rmDisplayRequested; }
bool NvDispRmBoot(){return g_dispRmBoot;}
bool NvDispGlassBootProvisioned() { return g_glassProvisioned; }
bool NvDispGlassBootEnabled() { return g_glassEnabled; }
bool NvDispFeatureImageDefault(const char* name, bool& enabled) {
    if (!g_bootPolicyReady) return false;
    if (!strcmp(name, kRmDisplayFeature)) enabled = g_rmDisplayImage;
    else if (!strcmp(name, kUsageBoundsFeature)) enabled = g_usageBoundsImage;
    else if (!strcmp(name, kGlassFeature)) enabled = g_glassImage;
    else return false;
    return true;
}
void NvDispSetCpuScanoutBlocked(bool blocked){__atomic_store_n(&g_cpuScanoutBlocked,blocked,__ATOMIC_RELEASE);}
uint64_t NvDispCpuScanoutRefused(){return __atomic_load_n(&g_cpuScanoutRefused,__ATOMIC_RELAXED);}
bool NvGlassAvailable(){
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return false;
    const bool ready=NvGlassReadyLocked(0) || NvGlassReadyLocked(1);
    NvAuxRelease(lock);
    return ready;
}

uint32_t NvGlassPausedHeadMask() {
    return __atomic_load_n(&g_dpPausedHeads, __ATOMIC_ACQUIRE);
}

uint32_t NvGlassBlankedHeadMask(){
    uint32_t mask=__atomic_load_n(&g_standbyBlanked,__ATOMIC_ACQUIRE);
    const uint32_t aux=DpIdleBlankedAux();
    for(uint32_t h=0;h<NvGlassHeads;++h)
        if(kDpWatchRoutes[h].aux==aux)mask|=1u<<h;
    return mask;
}

uint32_t NvGlassUnavailableHeadMask() {
    uint32_t mask = NvGlassBlankedHeadMask() | NvGlassPausedHeadMask();
    if (__atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE) && g_dpRecoverEnabled)
        for (unsigned head = 0; head < NvGlassHeads; ++head)
            if (!__atomic_load_n(&g_presenter[head].active, __ATOMIC_ACQUIRE) ||
                __atomic_load_n(reinterpret_cast<const uint8_t*>(&g_driver.out[head]), __ATOMIC_ACQUIRE)
                    != uint8_t(nvdisp::OutState::Live))
                mask |= 1u << head;
    return mask;
}

void NvGlassLogRefusal(NvGlassRefusal reason,NvGlassStage stage,int64_t error,uint32_t head,uint32_t detail){
    static constexpr const char* names[]={"none","geometry","linear_source","modifier_source",
        "head_failed","head_off","presenter_off","head_unmapped","ce_unavailable","ce_stopping",
        "ce_verification","ce_quarantined","ownership","generation","output_unrouted","no_output",
        "fullscreen_multiple","fullscreen_head","fullscreen_dimensions","fullscreen_window",
        "fullscreen_privacy","fullscreen_overlap","fullscreen_sibling","slot_busy"};
    static constexpr const char* stages[]={"present","after_tick","after_software_ce","attach","scene"};
    static_assert(sizeof(names)/sizeof(*names)==unsigned(NvGlassRefusal::Count));
    static_assert(sizeof(stages)/sizeof(*stages)==unsigned(NvGlassStage::Count));
    static uint64_t last[unsigned(NvGlassStage::Count)][unsigned(NvGlassRefusal::Count)][NvGlassHeads+1]{};
    const uint32_t index=head<NvGlassHeads?head:NvGlassHeads;
    auto* slot=&last[unsigned(stage)][unsigned(reason)][index];
    const uint64_t now=ApicTickCount()+1;
    uint64_t prior=__atomic_load_n(slot,__ATOMIC_RELAXED);
    if(NvGlassCanLog(prior,now,10000) &&
       __atomic_compare_exchange_n(slot,&prior,now,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))
        KPrintf("nv-glass: refused stage=%s reason=%s head=%d errno=%ld detail=%u\n",
                stages[unsigned(stage)],names[unsigned(reason)],head<NvGlassHeads?int(head):-1,-long(error),detail);
}

bool NvGlassAllHeadsReady(uint32_t required){
    if(!required)return false;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return false;
    NvGlassRefusal reasons[NvGlassHeads]{};
    uint32_t detail[NvGlassHeads]{};
    uint32_t ready=0;
    for(uint32_t h=0;h<NvGlassHeads;++h)if(required&(1u<<h)){
        reasons[h]=NvGlassHeadRefusalLocked(h);
        detail[h]=uint32_t(g_driver.f[h].fail);
        if(reasons[h]==NvGlassRefusal::None && NvGlassReadyLocked(h))
            ready|=1u<<h;
    }
    NvAuxRelease(lock);
    for(uint32_t h=0;h<NvGlassHeads;++h)if(reasons[h]!=NvGlassRefusal::None)
        NvGlassLogRefusal(reasons[h],NvGlassStage::Attach,-11,h,
                          reasons[h]==NvGlassRefusal::HeadFailed?detail[h]:0);
    return NvGlassHeadsCovered(required,ready);
}

int NvGlassPolicyLoadv(uint64_t revision,uint32_t required,uint32_t& confirmed,uint64_t material,
                      bool (*publish)(void*,uint32_t),void* context)
{
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return -11;
    confirmed=0;
    int result=0;
    for(uint32_t head=0;head<NvGlassHeads;++head){
        const uint32_t bit=1u<<head;
        if(!(required&bit))continue;
        if(!NvGlassUsableLocked(head)){result=-95;continue;}
        if(!NvGlassReadyLocked(head)){
            if(publish)result=-95;
            continue;
        }
        if(g_driver.f[head].PolicyOnFront(revision,material))confirmed|=bit;
    }
    if(!result && publish && !publish(context,confirmed))result=-116;
    NvAuxRelease(lock);
    return result;
}

bool NvGlassIsSecondary(const OutputBackendOps* backend){
    return backend==&g_head1Ops;
}

int64_t NvGlassVblankPhase(::BrookGpuNvVblankPhase& phase, const ::BrookGpuNvVblankClock* clock)
{
    NvAuxLock* lock = NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) return -11; // EAGAIN
    const uint32_t head = NvGlassReadyLocked(0) ? 0 : NvGlassReadyLocked(1) ? 1 : NvGlassHeads;
    static BrookGpuNvVblankClock sampled{};
    static uint32_t sampledHead = NvGlassHeads;
    const bool off = clock && clock->state == BROOK_GPU_NV_VBLANK_CLOCK_OFF;
    const bool changed = sampledHead != head ||
        (clock && (sampled.epoch != clock->epoch || sampled.provider != clock->provider ||
                   sampled.display != clock->display));
    if(clock)sampled = *clock;
    sampledHead = head;
    for(uint32_t h=0;h<NvGlassHeads;++h){
        g_driver.f[h].sampleVblankPhase = !off && h==head;
        if(off || changed)g_driver.f[h].flipRasterUs = 0;
    }
    bool valid = false;
    if (!off && head<NvGlassHeads && g_driver.f[head].flipLogN) {
        const auto& flipper = g_driver.f[head];
        constexpr uint64_t capacity = sizeof(flipper.flipLog) / sizeof(flipper.flipLog[0]);
        const auto& flip = flipper.flipLog[(flipper.flipLogN - 1) % capacity];
        const uint64_t elapsedUs = ElapsedClockNs() / 1000;
        const uint64_t backendUs = g_backend.nowUs();
        if (flipper.flipRasterUs && backendUs >= flipper.flipRasterUs) {
            const uint64_t ageUs = backendUs - flipper.flipRasterUs;
            const auto blankStart = flipper.vblankStart && flipper.vblankStart < flipper.vtotal
                ? flipper.vblankStart : flipper.surf[0].height;
            if (ageUs < elapsedUs && ageUs <= BROOK_NV_VBLANK_MAX_AGE_US)
                valid = BrookNvVblankPhase(&phase, elapsedUs - ageUs, flipper.frameUs,
                                           flip.line, flipper.vtotal, blankStart);
        }
    }
    NvAuxRelease(lock);
    return off || valid ? 0 : -61; // ENODATA
}

int64_t NvGlassFlipLog(::BrookGpuNvFlipLog& log){
    if(log.head>=2)return -22;
    if(!log.capacity||log.capacity>BROOK_GPU_NV_FLIP_LOG_MAX)log.capacity=BROOK_GPU_NV_FLIP_LOG_MAX;
    log.count=log.dropped=0;
    NvAuxLock* lock=NvAuxSharedLock();
    const uint64_t end=g_backend.nowUs()+2000;bool held=false;
    while(!(held=NvAuxTryAcquire(lock))&&g_backend.nowUs()<end)__asm__ volatile("pause");
    if(!held)return -11;
    auto& f=g_driver.f[log.head];
    constexpr uint64_t kLog=sizeof(f.flipLog)/sizeof(f.flipLog[0]);
    const uint64_t n=f.flipLogN;
    uint64_t from=log.cursor>n?n:log.cursor;
    if(n-from>kLog){log.dropped=uint32_t(n-from-kLog);from=n-kLog;}
    // nowUs and CLOCK_MONOTONIC (ElapsedClockNs) are one clock on hardware (invariant TSC);
    // the offset keeps them in one domain where they are not (KVM pvclock).
    const int64_t offsetNs=int64_t(ElapsedClockNs())-int64_t(g_backend.nowUs()*1000);
    for(;from<n&&log.count<log.capacity;++from){
        const auto& r=f.flipLog[from%kLog];
        auto& e=log.events[log.count++];
        e.completeNs=uint64_t(int64_t(r.completeUs*1000)+offsetNs);
        e.armNs=uint64_t(int64_t(r.armUs*1000)+offsetNs);
        e.serial=r.tag;e.line=r.line;e.vtotal=f.vtotal;e.frameUs=f.frameUs;
        e.latUs=uint32_t(r.completeUs-r.armUs);e.completes=r.completes;e.slot=r.buf;
    }
    log.cursor=from;
    NvAuxRelease(lock);
    return 0;
}

NvGlassRetained NvGlassRetainedCurrent(uint32_t head,uint64_t owner,uint64_t display,uint64_t serial){
    if(!serial || head>=NvGlassHeads)return NvGlassRetained::Stale;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return NvGlassRetained::Busy;
    const auto& frames=g_presenter[head].glassDamage;
    const bool valid=NvGlassReadyLocked(head) && frames.Accepted(owner,display,serial);
    NvAuxRelease(lock);
    return valid ? NvGlassRetained::Current : NvGlassRetained::Stale;
}

bool NvGlassDirectAvailable() {
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool available=g_runner.base.clientIsoLimit &&
        ((NvGlassUsableLocked(0) && !g_driver.f[0].clientUncertain) ||
         (NvGlassUsableLocked(1) && !g_driver.f[1].clientUncertain));
    NvAuxRelease(lock);
    return available;
}

int64_t NvGlassDirectPolicy(int mode,uint64_t observer,uint64_t display, ::BrookGpuNvDirectPolicy& status)
{
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return -11;
    const int64_t result=[&]() -> int64_t {
        const bool provisioned=g_runner.base.clientIsoLimit!=0;
        uint32_t usable=0,held=0,uncertain=0,replacements=0;
        const uint32_t unavailable=NvGlassUnavailableHeadMask();
        for(uint32_t head=0;head<NvGlassHeads;++head) {
            const uint32_t bit=1u<<head;
            const auto& f=g_driver.f[head];
            if(!(unavailable&bit) && NvGlassUsableLocked(head))usable|=bit;
            if(f.clientUncertain && !f.clientStopped)uncertain|=bit;
            if(f.IsClient(f.front) || f.IsClient(f.armed) || f.IsClient(f.queued) || f.IsClient(f.retired))
                held|=bit;
            for(const auto& hold:g_directScanout[head])if(hold.prime)held|=bit;
            if(f.confirmedReplacement && f.confirmedReplacement==g_directAdmission.generation &&
               f.front>=0 && !f.IsClient(f.front))replacements|=bit;
        }
        const uint64_t owner=DesktopNvRendererCurrentOwner();
        const uint64_t now=ApicTickCount();
        using nvdisp::DirectAdmissionPhase;
        static_assert(unsigned(DirectAdmissionPhase::Uncertain)==BROOK_GPU_NV_DIRECT_UNCERTAIN);
        static_assert(NvGlassHeads==decltype(g_standby)::kHeads);
        const uint64_t disarmsBefore=g_directAdmission.disarms;
        g_directAdmission.RefreshDisplay(owner,display,usable,held,uncertain,replacements,now,
            g_standby,unavailable,NvGlassPausedHeadMask(),DpIdleBlankedAux()!=~0u,
            [](unsigned h){return NvGlassUsableLocked(h) && StandbyOps{}.Eligible(h);});
        if(g_directAdmission.disarms!=disarmsBefore)
            KPrintf("nv-display: direct scanout disarmed: %s\n",nvdisp::DirectDisarmName(g_directAdmission.lastDisarm));
        if(observer && observer!=owner)return -116;
        int64_t rc=0;
        if(observer && provisioned) {
            g_directAdmission.Observe(observer,display);
            // An explicit legacy boot On still enables the first matching
            // renderer. A manual Off or a lost owner never rearms it.
            if(g_directAdmission.allowBootOn &&
               g_directAdmission.Enable(owner,display,usable,held,uncertain,nvdisp::DirectArm::Boot))
                KPrintf("nv-display: direct scanout armed by the boot trial for renderer %lx (generation %lu); "
                        "`nv-aux direct-scanout off` disarms it\n",(unsigned long)owner,
                        (unsigned long)g_directAdmission.generation);
        }
        if(mode==1 && (!provisioned || !g_directAdmission.Enable(owner,display,usable,held,uncertain)))
            rc=provisioned ? -16 : -19;
        if(mode==0)g_directAdmission.Disable(now);
        status={g_directAdmission.generation,display,BROOK_GPU_NV_DIRECT_POLICY_VERSION,
                unsigned(g_directAdmission.phase),provisioned,g_directAdmission.affected,
                g_directAdmission.confirmed,held};
        return rc;
    }();
    NvAuxRelease(lock);
    return result;
}

NvGlassDirectProvenance NvGlassDirectProvenanceRead() {
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
    const auto& a=g_directAdmission;
    const NvGlassDirectProvenance p{nvdisp::DirectArmName(a.armedBy),nvdisp::DirectDisarmName(a.lastDisarm),
                                    a.arms,a.disarms,a.allowBootOn,a.everUsed};
    NvAuxRelease(lock);
    return p;
}

static uint64_t DirectOfferLocked(uint32_t head, int8_t slot, uint64_t owner) {
    if (!LiveFlipper::IsClient(slot)) return 0;
    const auto& hold=g_directScanout[head][slot-LiveFlipper::kFirstClient];
    return hold.client.owner==owner ? hold.client.offer : 0;
}

NvGlassRetained NvGlassHeadPresentable(uint32_t head) {
    if (head>=NvGlassHeads) return NvGlassRetained::Stale;
    NvAuxLock* lock=NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) return NvGlassRetained::Busy;
    const bool ready=NvGlassReadyLocked(head) && !g_dpReconnect[head].paused;
    NvAuxRelease(lock);
    return ready ? NvGlassRetained::Current : NvGlassRetained::Stale;
}

NvGlassRetained NvGlassDirectRetained(uint32_t head, const NvGlassClientUpdate& client) {
    if (head>=NvGlassHeads || !client.offer) return NvGlassRetained::Stale;
    NvAuxLock* lock=NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) return NvGlassRetained::Busy;
    const auto& f=g_driver.f[head];
    bool active=false;
    if (g_directAdmission.Admit(client.owner,client.display) && DesktopNvRendererOwnedBy(client.owner) &&
        NvGlassReadyLocked(head) && !f.clientUncertain && !g_dpReconnect[head].paused) {
        const int8_t slots[]={f.front,f.armed,f.queued};
        for (int8_t slot : slots) if (LiveFlipper::IsClient(slot)) {
            const auto& x=g_directScanout[head][slot-LiveFlipper::kFirstClient].client;
            active|=x.display==client.display && x.owner==client.owner && x.offer==client.offer;
        }
    }
    NvAuxRelease(lock);
    return active ? NvGlassRetained::Current : NvGlassRetained::Stale;
}

int64_t NvGlassDirectStatus(uint64_t owner, ::BrookGpuNvDirectStatus& status) {
    DirectScanoutRetired retired;
    NvAuxLock* lock=NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) return -11;
    status={};
    retired.CollectLocked();
    for (uint32_t head=0;head<NvGlassHeads;++head) {
        auto& out=status.heads[head];
        const auto& f=g_driver.f[head];
        if (f.clientUncertain && !f.clientStopped) status.uncertainHeads|=1u<<head;
        out.front=DirectOfferLocked(head,f.front,owner);
        out.armed=DirectOfferLocked(head,f.armed,owner);
        out.queued=DirectOfferLocked(head,f.queued,owner);
        for (int8_t i=0;i<LiveFlipper::kClientSlots;++i)
            out.held[i]=DirectOfferLocked(head,LiveFlipper::kFirstClient+i,owner);
    }
    NvAuxRelease(lock);
    return 0;
}

int64_t NvGlassDirectPresent(uint32_t head, void* prime, uint32_t stride, const OutputRect& rect,
                             const NvGlassClientUpdate& client, uint64_t epoch) {
    if (head>=NvGlassHeads || !prime || !client.offer) return -22;
    const bool block=client.modifier!=0;
    const uint32_t blockHeight=block ? brook_gpu_window_nv_effective_height(rect.h,client.modifier&15u) : 0;
    const uint64_t extent=block ? brook_gpu_window_nv_fullscreen_bytes(rect.w,rect.h,stride,client.modifier) :
                                  uint64_t(stride)*rect.h;
    uint64_t address=0;
    if (!(block ? NvPrimeTuringBlockVram(prime,extent,blockHeight,&address) :
                  NvPrimeLinearVram(prime,extent,&address))) return -22;
    DirectScanoutRetired retired;
    NvAuxLock* lock=NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) return -11;
    const auto result=[&]() -> int64_t {
        auto& p=g_presenter[head];
        auto& f=g_driver.f[head];
        if (!g_directAdmission.Admit(client.owner,client.display) || !DesktopNvRendererOwnedBy(client.owner) ||
            !NvGlassUsableLocked(head) || f.clientUncertain) return -95;
        if (!NvGlassReadyLocked(head) || g_glassCopyHead==head || p.ceInflight) return -11;
        const uint64_t second=__atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE);
        if (rect.w!=p.width || rect.h!=p.height || rect.y ||
            rect.x!=int32_t(head ? second&0xffff : 0)) return -116;
        nvdisp::ClientSurface image{};
        if (!nvdisp::ClientScanoutSurface({address,rect.w,rect.h,stride,nvdisp::c57e::FORMAT_X8R8G8B8},
                extent,g_runner.base.clientIsoLimit,block,blockHeight,image)) return -22;
        const uint32_t unavailable=DisplayTickUnavailableLocked();
        if (unavailable & (1u<<head)) return -11;
        g_driver.Tick(unavailable);
        retired.CollectLocked();
        if (!NvGlassReadyLocked(head) || f.clientUncertain) return -95;
        int8_t free=-1;
        for (int8_t i=0;i<LiveFlipper::kClientSlots;++i) {
            auto& hold=g_directScanout[head][i];
            if (!hold.prime) { if (free<0) free=i; continue; }
            if (hold.prime!=prime) continue;
            const int8_t slot=LiveFlipper::kFirstClient+i;
            if (hold.client.offer==client.offer && hold.client.owner==client.owner && hold.client.display==client.display &&
                (slot==f.front || slot==f.armed || slot==f.queued)) return 0;
            return -11; // the previous use still owns the backing
        }
        if (free<0) return -11;
        NvPrimeRef(prime);
        g_directScanout[head][free]={prime,client,address,
            WmCaptureProtectionEpoch()?0:epoch,SessionLockCaptureEpoch(),f.flipLogN,stride,NvCeVideoBlockHeight(block,blockHeight)};
        g_directAdmission.NoteClient(head);
        if (f.PresentClient(LiveFlipper::kFirstClient+free,image)<0) {
            // A channel failure may have reached scanout. Confirm fallback
            // before the display or provider gives this backing back.
            f.clientUncertain=true;
            return -5;
        }
        p.age.InvalidateAll();p.shadowValid=false;p.needFull=true;
        p.pending={};p.hole={};p.holeFlipped=false;p.glassDamage.Reset();
        ++p.clientScanouts;++p.glassFrames;++p.frames;
        NoteFrame(p);
        return 0;
    }();
    NvAuxRelease(lock);
    return result;
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
static bool NvGlassPairingConnectedLocked(uint32_t head)
{
    return NvGlassReadyLocked(head) && !g_dpReconnect[head].paused &&
        !(NvGlassBlankedHeadMask()&(1u<<head)) && NvAuxSinkDetect(kDpWatchRoutes[head].aux)>0;
}

bool NvGlassNeutralRoutes(uint32_t heads,RtxNeutralRoutes& routes)
{
    routes={};
    if(!heads || (heads&~3u))return false;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return false;
    RtxNeutralRoutes candidate{heads,{}};
    for(unsigned head=0;head<NvGlassHeads;++head) {
        if(!(heads&(1u<<head)))continue;
        if(NvGlassPairingConnectedLocked(head))candidate.route[head]=g_driver.f[head].policyRoute;
    }
    NvAuxRelease(lock);
    if(!candidate.Valid())return false;
    routes=candidate;
    return true;
}

// The pairing checks run once per compositor pass (or per key event) and a
// lost try-lock read as "not on screen": a busy presenter made the attach,
// the visible-prompt proof and Enter fail for seconds. Wait briefly, as the
// flip-log reader does; never unbounded under the frame lock.
static bool PairingAuxAcquire(NvAuxLock* lock)
{
    const uint64_t end=g_backend.nowUs()+2000;
    bool held=false;
    while(!(held=NvAuxTryAcquire(lock)) && g_backend.nowUs()<end)__asm__ volatile("pause");
    return held;
}

bool NvGlassWithNeutralFronts(const RtxNeutralFrame (&frames)[2],uint32_t heads,
                             NvGlassNeutralCommit commit,void* context,RtxPairingNvLease* const* cleanup)
{
    NvAuxLock* lock=NvAuxSharedLock();
    if(!PairingAuxAcquire(lock))return false;
    g_driver.Tick(DisplayTickUnavailableLocked());
    const uint64_t owner=DesktopNvRendererCurrentOwner();
    bool complete=heads && !(heads&~3u);
    if(cleanup && (g_glassCopyHead<NvGlassHeads || g_glassCaptureSlot>=0 || g_ceStopPending ||
                   g_glassUncertainHead<NvGlassHeads))complete=false;
    for(unsigned head=0;complete && head<NvGlassHeads;++head) {
        if(!(heads&(1u<<head)))continue;
        auto& f=g_driver.f[head];
        const auto& mark=frames[head];
        const bool connected=NvGlassPairingConnectedLocked(head);
        if(!cleanup) {
            complete=!mark.cleanupEpoch && f.NeutralOnFront(mark,owner,connected);
            continue;
        }
        for(const auto& hold:g_directScanout[head])
            if(hold.prime)complete=false;
        complete=complete && cleanup[head] && !g_presenter[head].ceInflight &&
            g_rtxPairingCaptureFence.Holds(mark.cleanupEpoch,false) &&
            cleanup[head]->CleanRetired(f,owner,connected,&mark);
    }
    const bool consumed=complete && commit && owner==DesktopNvRendererCurrentOwner() && commit(context);
    if(consumed && cleanup) {
        for(unsigned head=0;head<NvGlassHeads;++head) {
            if(!(heads&(1u<<head)))continue;
            auto& p=g_presenter[head];
            const auto front=g_driver.f[head].front;
            for(uint32_t slot=0;slot<p.nbuf;++slot) {
                if(int8_t(slot)==front)continue;
                p.capture.Invalidate(slot);
                p.glassEpoch[slot]=0;
            }
            cleanup[head]->FinishCleanRetirement();
        }
    }
    NvAuxRelease(lock);
    return consumed;
}

uint32_t NvGlassNeutralFrontState(const RtxNeutralFrame (&frames)[2],uint32_t heads)
{
    NvAuxLock* lock=NvAuxSharedLock();
    if(!PairingAuxAcquire(lock))return 0x100u|0xffu;
    g_driver.Tick(DisplayTickUnavailableLocked());
    const uint64_t owner=DesktopNvRendererCurrentOwner();
    uint32_t state=0;
    for(unsigned head=0;head<NvGlassHeads && head<2;++head) {
        const uint32_t code=(heads&(1u<<head))
            ? g_driver.f[head].NeutralFrontState(frames[head],owner,NvGlassPairingConnectedLocked(head))
            : 0xfu;
        state|=(code&0xfu)<<(4*head);
    }
    NvAuxRelease(lock);
    return state;
}

RtxPairingVisiblePrompt NvGlassReadPairingPrompt(const RtxPairingNvLease& lease)
{
    RtxPairingVisiblePrompt receipt{};
    NvAuxLock* lock=NvAuxSharedLock();
    if(!PairingAuxAcquire(lock))return receipt;
    const auto& frame=lease.Frame();
    // An opaque prompt is only shown while its capture generation is
    // visible (closed to exports); Dismiss clears that before cleanup.
    if(frame.head<NvGlassHeads && g_rtxPairingCaptureFence.Holds(frame.generation,true) &&
       NvGlassPairingConnectedLocked(frame.head)) {
        g_driver.Tick(DisplayTickUnavailableLocked());
        receipt=lease.VisiblePrompt(g_driver.f[frame.head],DesktopNvRendererCurrentOwner(),
                                    NvGlassPairingConnectedLocked(frame.head),InputLatestSequence);
    }
    NvAuxRelease(lock);
    return receipt;
}


#endif

// Only a returning, changed regional handoff can provide stall evidence.
// No lock acquisition or disk I/O here. The caller holds AUX. A hard stop,
// unknown provider ownership or a stopped raster needs attended recovery.
static bool NoteExtraRefusalLocked(uint32_t head, const NvGlassDamageUpdate& damage) {
    NvGlassExtraFallback::Sample s{};
    s.owner=damage.owner;s.display=damage.display;s.serial=damage.serial;
    // Handoff only. The attended trial must remain unconfirmed. Never
    // query disk or take the boot-stick mutex from a presentation.
    if(!NvGlassExtraFallback::Admitted(BootStickBootedTrial(),g_glassExtraVram) ||
       !DesktopNvRendererOwnedBy(s.owner) ||
       !g_backend.StaticBar1() || !__atomic_load_n(&g_dpWatchEnabled,__ATOMIC_ACQUIRE) ||
       !TscClockAvailable()){
        g_extraFallback.Cancel(head);return false;
    }
    s.nowUs=g_backend.nowUs();
    const bool busy=g_glassCopyHead<NvGlassHeads || g_glassCaptureSlot>=0 ||
        g_ceStopPending || g_glassUncertainHead<NvGlassHeads || g_softwareUncertainDestination>=0;
    for(unsigned h=0;h<NvGlassHeads;++h) {
        const bool trained=NvGlassReadyLocked(h) && !g_dpReconnect[h].paused &&
            !DpHeadHeld(h) && g_dpWatch[h].state==nvdisp::DpLinkState::Trained;
        s.heads[h]=NvGlassExtraFallback::Observe(g_driver.f[h],g_presenter[h],trained,busy);
    }
    return g_extraFallback.Refused(head,s,[&](){
        return DpRouteAttached(0) && DpHpd(0) && DpRouteAttached(1) && DpHpd(1) &&
               DesktopNvRendererOwnedBy(s.owner);
    });
}

int64_t NvGlassPresent(uint32_t head,void* prime,uint32_t width,uint32_t height,
                       uint32_t stride,const OutputRect& rect,uint64_t epoch,bool fullscreenCopy,
                       const NvGlassDamageUpdate* damage,uint64_t fullscreenModifier,
                       uint64_t policyMarker,uint64_t policyMaterial,
                       uint64_t owner,uint64_t display,uint64_t replacementGeneration
#if defined(BROOK_RTX_PAIRING_RUNTIME)
                       , RtxPairingNvLease* pairingRaster, const RtxNeutralFrame* neutral
#endif
                       ){
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(((pairingRaster || neutral) &&
       (damage || fullscreenCopy || fullscreenModifier || replacementGeneration || policyMarker)) ||
       (pairingRaster && !pairingRaster->IsOpaque() &&
        (!neutral || neutral->cleanupEpoch!=pairingRaster->Frame().generation)) ||
       (neutral && bool(neutral->cleanupEpoch)!=bool(pairingRaster)) ||
       (neutral && pairingRaster && pairingRaster->IsOpaque()))return -22;
#endif
    const auto timing=CursorTimingBeginStall();
    NvGlassCrop crop;
    const OutputRect source=fullscreenCopy?OutputRect{0,0,rect.w,rect.h}:rect;
    if(!epoch || head>=NvGlassHeads || !NvGlassFrameCrop(width,height,stride,source,crop)){
        NvGlassLogRefusal(NvGlassRefusal::Geometry,NvGlassStage::Present,-22,head);
        return -22;
    }
    uint64_t video=0;
    uint32_t blockHeight=0;
    if(fullscreenModifier){
        const uint64_t extent=brook_gpu_window_nv_fullscreen_bytes(width,height,stride,fullscreenModifier);
        const uint32_t heightLog2=brook_gpu_window_nv_effective_height(height,uint32_t(fullscreenModifier&0xfu));
        if(!fullscreenCopy || damage || width!=rect.w || height!=rect.h || !extent ||
           !NvPrimeTuringBlockVram(prime,extent,heightLog2,&video) || !video){
            NvGlassLogRefusal(NvGlassRefusal::SourceModifier,NvGlassStage::Present,-22,head);
            return -22;
        }
        blockHeight=NvCeVideoBlockHeight(true,heightLog2);
    }else{
        const uint64_t extent=uint64_t(height-1)*stride+width*4;
        if(!NvPrimeLinearVram(prime,extent,&video) || !video ||
           video>~uint64_t{0}-crop.end){
            NvGlassLogRefusal(NvGlassRefusal::SourceLinear,NvGlassStage::Present,-22,head);
            return -22;
        }
    }

    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock)){
        __atomic_add_fetch(&g_presenter[head].glassAuxBusy,uint64_t{1},__ATOMIC_RELAXED);
        return -11;
    }
    NvGlassRefusal refusal=NvGlassRefusal::None;
    NvGlassStage stage=NvGlassStage::Present;
    uint32_t detail=0;
    NvGlassSlotEvidence slots;
    bool extraRefused=false;
    const auto refuseHead=[&](NvGlassStage where){
        refusal=NvGlassHeadRefusalLocked(head);
        stage=where;
        if(refusal==NvGlassRefusal::HeadFailed)detail=uint32_t(g_driver.f[head].fail);
        return refusal!=NvGlassRefusal::None;
    };
    const int64_t result=[&]() -> int64_t {
        auto& p=g_presenter[head];
        auto& f=g_driver.f[head];
        if (g_glassCopyHead < NvGlassHeads || (NvGlassUnavailableHeadMask()&(1u<<head))) return -11;
        if(refuseHead(NvGlassStage::Present))return -95;
        if(NvGlassFencedLocked(head)){++p.glassFenceBusy;return -11;}
        const uint64_t second=__atomic_load_n(&g_head1Rect,__ATOMIC_ACQUIRE);
        if(rect.w!=p.width || rect.h!=p.height || rect.y ||
           rect.x!=int32_t(head ? second&0xffff : 0)){
            refusal=NvGlassRefusal::Geometry;
            return -116;
        }
        const uint32_t unavailable=DisplayTickUnavailableLocked();
        if (unavailable & (1u<<head)) return -11;
        g_driver.Tick(unavailable);
        if(refuseHead(NvGlassStage::Tick))return -95;
        // The legacy head-0 presenter shares this CE channel.
        if(g_presenter[0].ceInflight && !CeFinishLocked(true)){++p.glassCeBusy;return -11;}
        if(refuseHead(NvGlassStage::AfterCe))return -95;
        if(NvGlassFencedLocked(head)){++p.glassFenceBusy;return -11;}
        auto& frames=p.glassDamage;
        const uint64_t sourceId=damage?NvPrimeIdentity(prime):0;
        const NvGlassRepairProof candidate{sourceId,policyMarker,policyMaterial,f.policyRoute,stride};
        const bool partial=policyMarker && damage && damage->base;
        const bool continues=partial && frames.ContinuesProof(*damage,candidate);
        if(damage && frames.SameStream(*damage)){
            if(damage->serial<frames.serial){refusal=NvGlassRefusal::Generation;return -116;}
            if(damage->serial==frames.serial)
                return partial && !frames.Repeats(*damage,sourceId,stride)?-116:0;
        }
        const DamageRect change=damage?frames.Changed(*damage,rect):NvGlassDamageFrames::Full(rect);
        if(damage && change.empty()){
            // No destination slot was written. Preserve the actual front;
            // only a qualified predecessor can advance the repair lineage.
            frames.Commit(*damage,-1,change,continues?candidate:NvGlassRepairProof{},sourceId,stride);
            ++p.glassUnchanged;
            return 0;
        }
        // Leave the emergency CPU slot available even if a CE copy is
        // abandoned and its destination is quarantined.
        bool preserveGop=g_backend.StaticBar1();
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        preserveGop=preserveGop || (head==0 && pairingRaster);
#endif
        const int8_t excluded=preserveGop?0:-1;
        const int8_t bb=f.Back(excluded,g_extraFallback.limited);
        if(bb<0||!SlotWritableLocked(head,bb,true)){
            extraRefused=bb==3 || (bb<0 && f.ScanoutOwns(3));
            static uint64_t lastSlotMarker[NvGlassHeads]{};
            uint64_t now;
            if(bb<0 && timing.generation && ReadStableElapsedClockNs(&now) &&
               CursorTimingTakeMarker(lastSlotMarker[head],now)) {
                slots={now,f.nbuf,g_backend.rd(nvdisp::RegLoadvCounter(head)),f.lastLoadv,
                       f.retiredLoadv,f.armLoadv,f.front,f.armed,f.retired,f.queued,excluded,
                       f.armed>=0 && f.ArmMatches(),f.armLoadvSure,
                       f.kickLoadv,f.armLine,f.vtotal,f.vblankStart,f.frameUs,
                       f.st.completes,f.st.lastLatchLine,f.st.lastLatUs,f.armObservation};
            }
            if(bb>=0)frames.Reset(); // Back may have reclaimed the queued frame.
            refusal=NvGlassRefusal::SlotBusy;
            detail=bb<0?255u:uint32_t(bb);
            ++p.glassSlotBusy;return -11;
        }
        const DamageRect copy=p.capture.privateRegions[bb].generation
            ? NvGlassDamageFrames::Full(rect)
            : (damage?frames.Repair(*damage,rect,bb,change):change);
        NvCeJob job{};
        job.width=copy.x1-copy.x0;job.height=copy.y1-copy.y0;
        job.dst_pitch=p.pitchPx*4;job.video_pitch=stride;
        job.dst_vram=p.vram[bb]+uint64_t(copy.y0)*job.dst_pitch+uint32_t(copy.x0)*4;
        job.video_src=blockHeight?video:video+crop.offset+uint64_t(copy.y0)*stride+uint32_t(copy.x0)*4;
        job.video_block_height=uint8_t(blockHeight);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(neutral && (neutral->head!=head || neutral->owner!=owner || neutral->display!=display ||
           neutral->route!=f.policyRoute || neutral->source!=NvPrimeIdentity(prime) ||
           !DesktopNvRendererOwnedBy(owner) || !NvGlassPairingConnectedLocked(head)))return -116;
#endif
        const auto captureSession=SessionLockCaptureEpoch();
        p.capture.Invalidate(bb);
        uint64_t bytes=0;uint32_t ticket=0;
        const NvCeJob* submission=&job;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        RtxPairingCeTarget pairingTarget{};
        const auto previousPrivate=p.capture.privateRegions[bb];
        if(pairingRaster) {
            const auto& frame=pairingRaster->Frame();
            if(frame.owner!=owner || frame.head!=head || frame.route!=f.policyRoute ||
               !DesktopNvRendererOwnedBy(owner) ||
               !g_rtxPairingCaptureFence.Holds(frame.generation,pairingRaster->IsOpaque()))return -116;
            pairingTarget={frame,g_pairingCeGeneration,p.vram[bb],uint32_t(bb),p.pitchPx*4,p.width,p.height};
            NvGlassPrivateRegion region{p.vram[bb],frame.generation,frame.scene,frame.route,
                                        p.width,p.height,job.dst_pitch};
            if(pairingRaster->IsOpaque() && !p.capture.CanReplacePrivate(bb,region))return -11;
            submission=pairingRaster->Reserve(job,pairingTarget,NvGlassPairingConnectedLocked(head));
            if(!submission)return -11;
            if(pairingRaster->IsOpaque()) {
                const auto& bounds=submission->layer_dst;
                region.rect={bounds.x0,bounds.y0,uint32_t(bounds.x1-bounds.x0),
                             uint32_t(bounds.y1-bounds.y0)};
                // From this point even a failed kick can leave private bytes.
                p.capture.privateRegions[bb]=region;
            }
        }
#endif
        const bool cleanCopy=!submission->layer_phys && copy.x0==0 && copy.y0==0 &&
                             uint32_t(copy.x1)==p.width && uint32_t(copy.y1)==p.height;
        const int kicked=g_ceOps->kick(*submission,&bytes,&ticket);
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(pairingRaster && !pairingRaster->NoteKick(kicked,ticket)) {
            if(kicked!=0 || ticket) {
                NvPrimeRef(prime);
                g_glassUncertainSource=prime;
                g_glassUncertainHead=head;
                g_glassUncertainDestination=bb;
                g_ceOps=nullptr;
                return -5;
            }
            p.capture.privateRegions[bb]=previousPrivate;
            return -11;
        }
#endif
        if(kicked<=0){
            frames.Reset();
            if(kicked<0){g_ceOps=nullptr;return -5;}
            // The CE declined this copy (busy, or a destination outside its window)
            // but is still healthy. Keep the Glass lease and let the renderer retry:
            // EOPNOTSUPP here handed the head to the software presenter, which then
            // flipped an older kernel scene between Glass frames (int30e arms b/c/c').
            extraRefused=bb==3 && !ticket;
            if(++p.glassCeRefused<=4)
                KPrintf("nv-display: Glass CE copy declined head=%u slot=%d vram=%lx\n",
                        head,int(bb),(unsigned long)p.vram[bb]);
            return -11;
        }

        // The syscall retains the source until return. Reserve the destination
        // while releasing nv-aux between nonblocking semaphore probes.
        g_glassCopyHead = head;
        g_glassCopySlot = bb;
        const auto* ops = g_ceOps;
        const NvCeFrameDestination destination{p.vram[bb], f.policyRoute, p.linkEpoch};
        ++p.ceKicks;
        const uint64_t w0 = PresentNowNs();
        const int completion = lock->FrameUnlocked() ? NvCeWaitBetweenProbes(
            [&] {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
                if(pairingRaster && pairingTarget.channel!=g_pairingCeGeneration)return -1;
#endif
                return g_ceOps == ops ? ops->wait(ticket, 0) : -1;
            },
            [&] { NvAuxRelease(lock); },
            [&] { ReacquireGlassPresentAux(lock, head, bb, ticket); },
            PauseBetweenCeProbes) : ops->wait(ticket, 100000);
        g_glassCopyHead = NvGlassHeads;
        g_glassCopySlot = -1;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(pairingRaster && completion<0) {
            pairingTarget.channel=g_pairingCeGeneration;
            (void)pairingRaster->CompleteAndQueue(pairingTarget,ticket,completion,false,0,f);
        }
#endif
        if (completion < 0) {
            frames.Reset();
            NvPrimeRef(prime);
            g_glassUncertainSource=prime;
            g_glassUncertainHead=head;
            g_glassUncertainDestination=bb;
            g_ceOps=nullptr;
            p.needFull=true;
            KPrintf("nv-display: Glass CE completion uncertain on head %u; quarantining its BOs\n",head);
            return -5;
        }
        if (!NvGlassReadyLocked(head) || bb >= int8_t(p.nbuf) ||
            !destination.Matches(p.vram[bb], f.policyRoute, p.linkEpoch) ||
            !SlotWritableLocked(head, bb, true)) {
#if defined(BROOK_RTX_PAIRING_RUNTIME)
            if(pairingRaster) {
                pairingTarget.channel=g_pairingCeGeneration;
                (void)pairingRaster->CompleteAndQueue(pairingTarget,ticket,completion,false,0,f);
            }
#endif
            frames.Reset();
            p.age.Stale(bb);
            p.needFull = true;
            return -11;
        }
        p.ceWaitNs+=PresentNowNs()-w0;
        ++p.ceFrames;p.ceBytes+=bytes;

        // Ages describe CPU buffers, so every buffer must be repaired on
        // demand when that producer takes the head back.
        p.age.InvalidateAll();p.shadowValid=false;p.needFull=true;
        p.pending=DamageRects{};p.hole=DamageRect{};p.holeFlipped=false;
        p.glassEpoch[bb]=epoch;
        TraceSlotWrite(head,bb,{uint32_t(copy.y0),uint32_t(copy.y1)},"glass-ce");
        f.tag[bb]=damage?damage->serial:0;   // flip log: the Glass serial this slot shows
        const uint64_t mark=(!partial || continues)?policyMarker:0;
        const bool full=change.x0==0 && change.y0==0 && uint32_t(change.x1)==p.width && uint32_t(change.y1)==p.height;
        const uint64_t replacement=replacementGeneration && !damage && !fullscreenCopy && full &&
            DesktopNvRendererOwnedBy(owner) ?
            g_directAdmission.ReplacementTag(owner,display,head,replacementGeneration) : 0;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        if(pairingRaster) {
            pairingTarget.channel=g_pairingCeGeneration;
            const bool stillProtected=g_rtxPairingCaptureFence.Holds(pairingTarget.raster.generation,
                                                                    pairingRaster->IsOpaque());
            const bool queued=pairingRaster->CompleteAndQueue(pairingTarget,ticket,completion,
                stillProtected && NvGlassPairingConnectedLocked(head),DesktopNvRendererCurrentOwner(),f,neutral);
            if(!queued || !pairingRaster->CleanSubmitted())p.glassEpoch[bb]=0;
            if(!queued){frames.Reset();return -116;}
            if(pairingRaster->IsOpaque())p.capture.privateRegions[bb].completed=true;
        } else if(neutral) {
            if(f.PresentNeutral(bb,*neutral,DesktopNvRendererCurrentOwner(),
                                NvGlassPairingConnectedLocked(head))<0){
                p.glassEpoch[bb]=0;
                frames.Reset();
                return -116;
            }
        } else
#endif
        if(f.Present(bb,mark,policyMaterial,replacement)<0){frames.Reset();return -5;}
        if(cleanCopy)
            p.capture.CleanPrivate(bb,destination.vram,p.width,p.height,job.dst_pitch);
        const bool privatePixels=!cleanCopy && p.capture.privateRegions[bb].completed;
        if(p.glassEpoch[bb] || privatePixels)
            p.capture.Completed(bb,epoch,ApicTickCount(),captureSession,
                                SessionLockCaptureEpoch(),WmCaptureProtectionEpoch(),
                                {f.policyRoute,owner,display},privatePixels);
        if(damage)frames.Commit(*damage,bb,change,mark?candidate:NvGlassRepairProof{},sourceId,stride);
        else frames.Reset();
        if(job.width!=p.width || job.height!=p.height)++p.glassPartial;
        ++p.frames;++p.glassFrames;p.glassBytes+=bytes;
        if(fullscreenCopy)++p.glassFullscreenCopies;
        if(blockHeight)++p.glassFullscreenBlockCopies;
        NoteFrame(p);
        return 0;
    }();
    bool reduced=false;
    if(g_glassExtraVram && !g_extraFallback.limited) {
        if(extraRefused && result==-11 && damage && damage->owner==owner &&
           damage->display==display && !fullscreenCopy && !policyMarker && !replacementGeneration)
            reduced=NoteExtraRefusalLocked(head,*damage);
        else g_extraFallback.Cancel(head);
    }
    NvAuxRelease(lock);
    if(reduced)
        KPrintf("nv-glass: trial fallback head=%u frame=%lu eligible=1,2 slot3=reserved\n",head,epoch);
    if (slots.ns && timing.generation==CursorTimingMode())
        slots.Emit(KPrintf,head,timing.generation,epoch);
    if (timing.generation) CursorTimingEndStall(timing,CursorStallStage::PresentHandoff,int(head),epoch,result);
    if(result<0 && refusal!=NvGlassRefusal::None)NvGlassLogRefusal(refusal,stage,result,head,detail);
    return result;
}

// A private retry sentinel ends the probe loop without retiring a live
// readback ticket. The reusable staging buffer remains pinned on timeout.
constexpr int kCaptureBusy = 2;

// One boot-lifetime staging buffer. The readback state prevents reuse
// while a semaphore is outstanding and retains it if DMA is uncertain.
bool ReadGlassSlotLocked(NvAuxLock* lock, bool unlock, uint32_t* pixels, uint32_t width, uint32_t height,
                         uint32_t dstStride, uint64_t vram, uint32_t pitch,
                         const DirectScanoutHold* direct=nullptr) {
    static PhysicalAddress staging;
    if (!g_ceReadback.Available()) return false;
    if (!staging) {
        if (unlock) NvAuxRelease(lock);
        const auto pages = PmmAllocPagesBelow(nvbar1::kScanoutSlot / 4096, 64ull << 30, MemTag::Device, KernelPid);
        if (unlock) NvAuxAcquire(lock);
        staging = pages;
    }
    if (!staging) return false;
    NvCeJob job{};
    job.width=width;job.height=height;
    job.dst_vram=vram;job.dst_pitch=pitch;
    if (direct) {
        job.video_src=direct->captureAddress;
        job.video_pitch=direct->capturePitch;
        job.video_block_height=direct->captureBlockHeight;
    }
    job.readback_phys=staging.raw();
    uint64_t bytes=0;
    const uint64_t deadline = PresentNowNs() + 20000000;
    const int copied = !unlock ? g_ceReadback.Copy(job, &bytes, 20000) : g_ceReadback.CopyWithWait(job, &bytes, [&](const NvCeOps* ops, uint32_t ticket) {
        const int result = NvCeWaitBetweenProbes(
            [&] {
                const int completed = ops->wait(ticket, 0);
                return completed == 0 && PresentNowNs() >= deadline ? kCaptureBusy : completed;
            },
            [&] { NvAuxRelease(lock); },
            [&] { NvAuxAcquire(lock); },
            PauseBetweenCeProbes);
        return result == kCaptureBusy ? 0 : result;
    });
    if (copied < 0) KPrintf("nv-display: capture CE failed, staging quarantined\n");
    if (copied != 1 || bytes != uint64_t(width)*height*4 || bytes > nvbar1::kScanoutSlot) return false;
    if (unlock) NvAuxRelease(lock);
    const auto* staged = reinterpret_cast<const uint8_t*>(PhysToVirt(staging).raw());
    if (dstStride == width) memcpy(pixels, staged, bytes);
    else {
        // The staging copy is packed: one row at a time into the wider destination.
        const uint64_t row = uint64_t(width) * 4;
        for (uint32_t y = 0; y < height && uint64_t(y + 1) * row <= bytes; ++y)
            memcpy(pixels + uint64_t(y) * dstStride, staged + uint64_t(y) * row, row);
    }
    if (unlock) NvAuxAcquire(lock);
    return true;
}

NvGlassCaptureResult NvGlassReadRetained(uint32_t head,NvGlassCaptureView& view,uint32_t* pixels,bool exactHead)
{
    uint64_t pairingEpoch=0;
    if(head>=NvGlassHeads || !RtxPairingCaptureTryStamp(pairingEpoch))
        return NvGlassCaptureResult::Missing;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return NvGlassCaptureResult::Busy;
    const auto result=[&]{
        auto& p=g_presenter[head];
        const auto link=g_dpWatch[head].state;
        const bool linked=!__atomic_load_n(&g_dpWatchEnabled,__ATOMIC_ACQUIRE) ||
            link==nvdisp::DpLinkState::Trained || link==nvdisp::DpLinkState::Idle;
        const bool live=p.active && g_driver.Live(head) && linked && !g_dpReconnect[head].paused &&
            !(NvGlassBlankedHeadMask()&(1u<<head)) && NvAuxSinkDetect(kDpWatchRoutes[head].aux)!=0;
        ReapGlassCaptureLocked();
        if (exactHead && !live) return NvGlassCaptureResult::Missing;
        if (exactHead && g_driver.f[head].flipLogN <= p.captureAfterFlip && p.captureAfterFlip)
            return NvGlassCaptureResult::Busy;
        if(g_glassCaptureSlot>=0 || g_ceStopPending)return NvGlassCaptureResult::Busy;
        if(!g_ceReadback.Available() || !p.width || p.width>4096 || !p.height || p.height>2160 ||
           p.pitchPx<p.width || SessionLocked())
            return live ? NvGlassCaptureResult::Live : NvGlassCaptureResult::Missing;
        const uint64_t session=SessionLockCaptureEpoch();
        const auto& f=g_driver.f[head];
        const int8_t front=f.front;
        const uint64_t linkEpoch=p.linkEpoch;
        if (LiveFlipper::IsClient(front) && !f.clientUncertain && !f.clientStopped &&
            f.flipLogN > p.captureAfterFlip) {
            const auto& offer=g_directScanout[head][front-LiveFlipper::kFirstClient];
            const auto& flip=f.flipLog[(f.flipLogN-1)%LiveFlipper::kFlipLog];
            if (offer.prime && offer.captureAddress && offer.captureEpoch &&
                offer.captureSession==session && !WmCaptureProtectionEpoch() &&
                f.flipLogN>offer.submittedAtFlip && flip.buf==front) {
                if (!pixels) {
                    const auto nowUs=g_backend.nowUs(),nowTick=ApicTickCount();
                    const auto ageMs=nowUs>=flip.completeUs?(nowUs-flip.completeUs)/1000:0;
                    view={p.width,p.height,f.flipLogN,offer.captureEpoch,
                          ageMs<nowTick?nowTick-ageMs:0,true};
                    return NvGlassCaptureResult::Ready;
                }
                if (!view.direct || view.order!=f.flipLogN || view.width!=p.width || view.height!=p.height)
                    return NvGlassCaptureResult::Busy;
                if (!g_directCaptureHold.Begin(head,front))
                    return NvGlassCaptureResult::Busy;
                g_glassCaptureSlot=front;
                g_glassCaptureHead=head;
                g_glassCaptureCopying=true;
                const bool copied=ReadGlassSlotLocked(lock,true,pixels,p.width,p.height,p.width,0,0,&offer);
                g_glassCaptureCopying=false;
                ReapGlassCaptureLocked();
                if (!copied) {
                    if (g_glassCaptureSlot>=0) return NvGlassCaptureResult::Busy;
                    return live ? NvGlassCaptureResult::Live : NvGlassCaptureResult::Missing;
                }
                if (p.linkEpoch!=linkEpoch || SessionLocked() ||
                    session!=SessionLockCaptureEpoch() || WmCaptureProtectionEpoch())
                    return NvGlassCaptureResult::Busy;
                return NvGlassCaptureResult::Ready;
            }
        }
        const uint64_t protection=WmCaptureProtectionEpoch();
        const int8_t glassFront=
            p.capture.Front(front,p.nbuf,front>=0 && front<int8_t(p.nbuf) ? p.glassEpoch[front] : 0,
                            session,protection);
        // A live head whose front is a stamped Glass slot is read from that
        // slot: it holds exactly what the panel shows, Glass material and
        // rain included. Anything else on a live head (a client, a stale or
        // private slot) still asks for the software composite.
        if (live && !exactHead && glassFront<0) return NvGlassCaptureResult::Live;
        if (pixels && view.direct) return NvGlassCaptureResult::Busy;
        const int8_t slot=exactHead || live ? glassFront : p.capture.Newest(p.nbuf,session,protection);
        if (slot<0) return exactHead && !protection ? NvGlassCaptureResult::Busy : NvGlassCaptureResult::Missing;
        const auto stamp=p.capture.slots[slot];
        NvGlassPrivateRegion region;
        if(!PrivateCaptureSlotLocked(head,slot,region) || region.generation)return NvGlassCaptureResult::Busy;
        if(!pixels) {
            view={p.width,p.height,stamp.order,stamp.epoch,stamp.tick};
            return NvGlassCaptureResult::Ready;
        }
        if(view.order!=stamp.order || view.width!=p.width || view.height!=p.height)
            return NvGlassCaptureResult::Busy;
        g_glassCaptureSlot=slot;
        g_glassCaptureHead=head;
        g_glassCaptureCopying=true;
        const bool copied=ReadGlassSlotLocked(lock,true,pixels,p.width,p.height,p.width,p.vram[slot],p.pitchPx*4);
        g_glassCaptureCopying=false;
        ReapGlassCaptureLocked();
        NvGlassPrivateRegion after;
        if(copied && (!PrivateCaptureSlotLocked(head,slot,after) || !(region==after))) {
            CaptureMaskPixels(pixels,view.width,view.height,view.width,{0,0,view.width,view.height});
            return NvGlassCaptureResult::Busy;
        }
        if(copied)region.Mask(pixels,view.width,view.height,view.width);
        if(!copied || p.linkEpoch!=linkEpoch || p.capture.slots[slot].order!=stamp.order ||
           SessionLocked() || !stamp.Eligible(SessionLockCaptureEpoch(),WmCaptureProtectionEpoch()))
            return NvGlassCaptureResult::Busy;
        return NvGlassCaptureResult::Ready;
    }();
    NvAuxRelease(lock);
    return RtxPairingCaptureCanExport(pairingEpoch)?result:NvGlassCaptureResult::Missing;
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
NvGlassCaptureResult NvGlassReadPairingFront(uint32_t head,const RtxPairingSceneCapture& permit,
                                            NvGlassCaptureView& view,uint32_t* pixels,uint32_t stride)
{
    if(head>=NvGlassHeads || !permit.exact || !RtxPairingCaptureSceneCurrent(permit))
        return NvGlassCaptureResult::Missing;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return NvGlassCaptureResult::Busy;
    const auto result=[&]{
        auto& p=g_presenter[head];
        const auto& f=g_driver.f[head];
        const auto session=SessionLockCaptureEpoch();
        const auto owner=DesktopNvRendererCurrentOwner();
        const auto display=CompositorPublishedDisplayGeneration();
        const auto link=[&] {
            return NvGlassExactFrontLink{p.linkEpoch,f.flipLogN,p.captureAfterFlip};
        };
        const auto valid=[&]{
            return owner && display && DesktopNvRendererOwnedBy(owner) &&
                   CompositorPublishedDisplayGeneration()==display &&
                   !SessionLocked() && SessionLockCaptureEpoch()==session &&
                   !WmCaptureProtectionEpoch() && RtxPairingCaptureSceneCurrent(permit) &&
                   f.loadvLive && !f.clientUncertain && NvGlassPairingConnectedLocked(head);
        };
        const uint32_t unavailable=DisplayTickUnavailableLocked();
        if((unavailable&(1u<<head)) || !valid())return NvGlassCaptureResult::Missing;
        g_driver.Tick(unavailable);
        const auto capturedLink=link();
        const int8_t front=f.front;
        NvGlassPrivateRegion region;
        if(front<0 || front>=int8_t(p.nbuf) || !capturedLink.Fresh() ||
           f.flipLog[(f.flipLogN-1)%LiveFlipper::kFlipLog].buf!=front ||
           !PrivateCaptureSlotLocked(head,front,region) ||
           !p.capture.ExactFront(front,session,WmCaptureProtectionEpoch(),{f.policyRoute,owner,display},
                                 permit.generation,p.glassEpoch[front],region))
            return NvGlassCaptureResult::Busy;
        if(region.generation &&
           (!f.PairingOnFront(f.pairingOpaque[front],DesktopNvRendererCurrentOwner(),true,true) ||
            f.pairingOpaque[front].scene!=region.scene ||
            f.pairingOpaque[front].generation!=region.generation))
            return NvGlassCaptureResult::Busy;
        const auto stamp=p.capture.slots[front];
        if(!pixels) {
            view={p.width,p.height,stamp.order,stamp.epoch,stamp.tick};
            return NvGlassCaptureResult::Ready;
        }
        const auto width=view.width,height=view.height;
        if(view.order!=stamp.order || width!=p.width || height!=p.height || stride<width)
            return NvGlassCaptureResult::Busy;
        ReapGlassCaptureLocked();
        if(g_glassCaptureSlot>=0 || g_ceStopPending)return NvGlassCaptureResult::Busy;
        g_glassCaptureHead=head;
        g_glassCaptureSlot=front;
        g_glassCaptureCopying=true;
        const auto pitch=p.pitchPx;
        const auto vram=p.vram[front];
        const auto* src=p.px[front];
        bool copied;
        if(src) {
            NvAuxRelease(lock);
            for(uint32_t y=0;y<height;++y)
                memcpy(pixels+uint64_t(y)*stride,src+uint64_t(y)*pitch,uint64_t(width)*4);
            NvAuxAcquire(lock);
            copied=true;
        } else {
            copied=ReadGlassSlotLocked(lock,true,pixels,width,height,stride,vram,pitch*4);
        }
        g_glassCaptureCopying=false;
        ReapGlassCaptureLocked();
        if(!copied)return NvGlassCaptureResult::Busy;
        const uint32_t unavailableAfter=DisplayTickUnavailableLocked();
        g_driver.Tick(unavailableAfter);
        NvGlassPrivateRegion after;
        if((unavailableAfter&(1u<<head)) || !valid() || !capturedLink.Unchanged(link()) ||
           f.front!=front || p.vram[front]!=vram || p.pitchPx!=pitch ||
           p.width!=width || p.height!=height ||
           !PrivateCaptureSlotLocked(head,front,after) || !(region==after) ||
           p.capture.slots[front].order!=stamp.order || f.policyRoute!=stamp.route.flip) {
            CaptureMaskPixels(pixels,width,height,stride,{0,0,width,height});
            return NvGlassCaptureResult::Busy;
        }
        region.Mask(pixels,width,height,stride);
        return NvGlassCaptureResult::Ready;
    }();
    NvAuxRelease(lock);
    return result;
}
#endif

bool NvGlassReadFrontHead(uint32_t head,uint32_t* pixels,uint32_t width,uint32_t height,uint32_t stride,uint64_t* epoch){
    if(!epoch || !width || !height || head>=NvGlassHeads || (pixels && stride<width))return false;
    *epoch=0;
    uint64_t pairingEpoch=0;
    if (!RtxPairingCaptureTryStamp(pairingEpoch)) return false;
    NvAuxLock* lock=NvAuxSharedLock();
    if(!NvAuxTryAcquire(lock))return false;
    const bool copied=[&]{
        auto& p=g_presenter[head];
        if(!p.active)return true;
        const uint32_t unavailable=DisplayTickUnavailableLocked();
        if (unavailable & (1u<<head)) return false;
        if(width!=p.width || height!=p.height)return false;
        g_driver.Tick(unavailable);
        const int8_t front=g_driver.f[head].front;
        if(!g_driver.Live(head) || front<0 || front>=int8_t(p.nbuf))return false;
        const uint32_t* src=p.px[front];
        if (!src && !g_backend.StaticBar1()) return false;
        NvGlassPrivateRegion region;
        if(!PrivateCaptureSlotLocked(head,front,region))return false;
        *epoch=p.glassEpoch[front];
        if(!*epoch || !pixels)return true;
        ReapGlassCaptureLocked();
        if (g_glassCaptureSlot >= 0 || g_ceStopPending) return false;
        g_glassCaptureCopying=true;
        g_glassCaptureSlot = front;
        g_glassCaptureHead = head;
        const bool unlock = lock->FrameUnlocked();
        const uint32_t pitch = p.pitchPx;
        const uint64_t linkEpoch = p.linkEpoch;
        bool ok = true;
        if (!src) {
            ok = ReadGlassSlotLocked(lock,unlock,pixels,width,height,stride,p.vram[front],pitch*4);
        } else {
            if (unlock) NvAuxRelease(lock);
            for (uint32_t y=0; y<height; ++y)
                __builtin_memcpy(pixels+uint64_t(y)*stride,src+uint64_t(y)*pitch,uint64_t(width)*4);
            if (unlock) NvAuxAcquire(lock);
        }
        g_glassCaptureCopying=false;
        ReapGlassCaptureLocked();
        NvGlassPrivateRegion after;
        if(ok && (!PrivateCaptureSlotLocked(head,front,after) || !(region==after))) {
            CaptureMaskPixels(pixels,width,height,stride,{0,0,width,height});
            return false;
        }
        if(ok)region.Mask(pixels,width,height,stride);
        return ok && p.linkEpoch == linkEpoch;
    }();
    NvAuxRelease(lock);
    if (!RtxPairingCaptureCanExport(pairingEpoch)) {
        *epoch=0;
        return false;
    }
    return copied;
}

bool NvGlassReadFront(uint32_t* pixels,uint32_t width,uint32_t height,uint64_t* epoch){
    return NvGlassReadFrontHead(0,pixels,width,height,width,epoch);
}

// ---- `nv-disp underflow [red|repeat|watch on|off]` and `nv-disp imp` (nv_disp_underflow.h):
// NV5070 RG-underflow and IMP controls on GSP-RM's display object for the live heads. They run
// under the nv-aux lock, which every modeset, supervisor sequence, flip kick and display RM
// control (DP retrain) of ours takes and runs to completion under, and are refused while a
// bridge step-3 / head-1 run is paused outside the resident driver or a supervisor stage is
// pending. The stats record only prints the totals; the opt-in 1 Hz watch polls from the RM
// event drainer (NvGspSetSecondHook), the periodic context that already issues RM controls.
#if defined(BROOK_NV_GSP)
bool DispRm(uint32_t cmd,void* p,uint32_t n,uint32_t& st){return NvGspDispControlLocked(cmd,p,n,st);}
void SetSecondHook(void(*h)()){NvGspSetSecondHook(h);}
#else
bool DispRm(uint32_t,void*,uint32_t,uint32_t& st){st=nvdisp::kRmStatusNoRm;return false;}
void SetSecondHook(void(*)()){}
#endif
uint32_t LiveHeadsLocked(){uint32_t m=0;if(g_runnersBuilt)for(uint32_t o=0;o<2;++o)if(g_driver.Live(o))m|=1u<<o;return m;}
bool DisplaySequenceOpenLocked(uint32_t live){
    if(g_runnersBuilt&&(((g_runner.st.live||g_runner.st.paused)&&!g_driver.Live(0))||((g_head.st.live||g_head.st.paused)&&!g_driver.Live(1))))return true;
    return live&&g_configured&&(g_backend.rd(nvdisp::kRegCtrlDisp)&0x7);   // supervisor 1-3 pending
}
bool UnderflowGetLocked(uint32_t head){
    nvdisp::RmUnderflowProp p=nvdisp::UnderflowGet(head);uint32_t st=0;
    const bool ok=DispRm(nvdisp::kRmGetRgUnderflowProp,&p,sizeof(p),st);
    g_underflow.h[head].NoteRead(ok,st,p,ApicTickCount(),g_driver.ups[head]);return ok;
}
// RM event drainer (about 1 Hz), nv-aux lock held, RM up: the automatic RED mode and poll (default on;
// /etc/nv-disp-underflow-off disables both, the verbs still work), and `watch on`'s faster poll.
// SET retries every kAutoRetryMs until every live head has it (a head that returns after leaving is
// SET again); each latch read is an RM round trip under the display lock, so the automatic poll is
// every kAutoPollMs. Nothing here runs inside a modeset or supervisor sequence of ours.
void UnderflowPollHook(){
    auto& t=g_underflow;const uint32_t live=LiveHeadsLocked();const uint64_t now=ApicTickCount();
    t.HeadsGone(live);
    if(!live)return;   // no head up: nothing to set or read (not a skipped poll)
    const bool open=DisplaySequenceOpenLocked(live);
    if(!open&&nvdisp::UnderflowSetDue(t.AutoOn(),live,t.EnabledMask(),t.tried,now,t.lastTryMs)){
        t.tried=true;t.lastTryMs=now;
        for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if((live&(1u<<h))&&!t.h[h].enabled){
            nvdisp::RmUnderflowProp p=nvdisp::UnderflowSet(h,nvdisp::kUnderflowModeRed);uint32_t st=0;
            if(DispRm(nvdisp::kRmSetRgUnderflowProp,&p,sizeof(p),st)){t.h[h].NoteSet(nvdisp::kUnderflowModeRed);KPrintf("nv-disp: underflow mode red set on head %u\n",h);}
            else if(++t.setFails==1||t.setFails%12==0)KPrintf("nv-disp: underflow mode set on head %u failed (rm 0x%x, %u so far), retrying\n",h,st,t.setFails);
        }
    }
    if(!nvdisp::UnderflowPollDue(nvdisp::UnderflowPollPeriodMs(t.AutoOn(),t.watch),t.polled,now,t.lastPollMs))return;
    if(open){++t.pollSkips;return;}
    t.polled=true;t.lastPollMs=now;++t.polls;
    for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if(live&(1u<<h)&&UnderflowGetLocked(h)){
        auto& hd=t.h[h];const auto& u=hd.last;
        if(!u.underflow&&!u.epfifoUnderflow)continue;
        hd.NoteFound(now);
        if(nvdisp::UnderflowLogDue(hd.log,now))KPrintf("nv-disp: underflow head=%u rg=%u epfifo=%u total=%lu epfifo_total=%lu at %lu s\n",h,u.underflow,u.epfifoUnderflow,(unsigned long)hd.detected,(unsigned long)hd.epfifo,(unsigned long)(now/1000));
    }
}
// Routine bridge health is a RAM snapshot. Never wait for a CE/RM owner or
// lazily initialize a display controller just to answer a status question.
// Use the gate directly: instrumented AUX acquisition can register a site
// via a CAS loop. This pair leaves AUX owner/timing bookkeeping untouched.
void CachedUnderflowStatus(){
    SpinLock* gate=&NvAuxSharedLock()->gate;
    if(!SpinLockTryAcquire(gate)){
        DebugChannelSend("{\"nv_disp\":\"underflow\",\"cached\":1,\"valid\":0,\"snapshot_ms\":null,"
                         "\"reason\":\"display busy\",\"heads\":[]}\n");
        return;
    }
    const uint64_t now=ApicTickCount();
    const uint32_t live=LiveHeadsLocked();
    const uint32_t up[nvdisp::kUnderflowHeads]={g_driver.ups[0],g_driver.ups[1]};
    const auto underflow=g_underflow;
    SpinLockRelease(gate);

    bool valid=live!=0;
    for(uint32_t head=0;head<nvdisp::kUnderflowHeads;++head)
        if((live&(1u<<head)) && !underflow.h[head].SampleFresh(now,up[head]))valid=false;
    nvdisp::JsonBuf<1024> j;j.raw("{\"nv_disp\":\"underflow\",\"cached\":1");
    j.kd("valid",valid?1:0);j.kd("snapshot_ms",now);
    j.kd("watch",underflow.watch?1:0);j.kd("auto",underflow.AutoOn()?1:0);j.kd("live_heads",live);
    j.raw(",\"heads\":[");
    bool first=true;
    for(uint32_t head=0;head<nvdisp::kUnderflowHeads;++head)if(live&(1u<<head)){
        if(!first)j.raw(",");
        nvdisp::UnderflowHeadJson(j,head,underflow.h[head],true,now,up[head]);
        first=false;
    }
    j.raw("]}\n");DebugChannelSend(j.t);
}
void CachedDriverStatus(){
    SpinLock* gate=&NvAuxSharedLock()->gate;
    if(!SpinLockTryAcquire(gate)){
        DebugChannelSend("{\"nv_driver_status\":1,\"cached\":1,\"valid\":0,\"snapshot_ms\":null,"
                         "\"reason\":\"display busy\"}\n");
        return;
    }
    nvdisp::NvDisplayDriver<LiveBackend>::Line rows[nvdisp::kDriverStatusRows];
    uint32_t count=0;
    g_driver.FormatStatus([&](const char* line){rows[count++].raw(line);},true,ApicTickCount(),g_configured);
    SpinLockRelease(gate);
    for(uint32_t i=0;i<count;++i)DebugChannelSend(rows[i].t);
}
void UnderflowVerb(const char* v){
    while(*v==' ')++v;
    int set=-1,watch=-1;
    if(!*v){CachedUnderflowStatus();return;}
    if(!strcmp(v,"red"))set=int(nvdisp::kUnderflowModeRed);else if(!strcmp(v,"repeat"))set=int(nvdisp::kUnderflowModeRepeat);
    else if(!strcmp(v,"watch on"))watch=1;else if(!strcmp(v,"watch off"))watch=0;
    else if(strcmp(v,"live")){DebugChannelSend("{\"nv_disp\":\"error\",\"msg\":\"Expected underflow [live|red|repeat|watch on|off]\"}\n");return;}
    NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);
    if(watch>=0){g_underflow.watch=watch==1;SetSecondHook(watch==1||g_underflow.AutoOn()?UnderflowPollHook:nullptr);}
    const uint32_t live=LiveHeadsLocked();
    nvdisp::JsonBuf<1024> j;j.raw("{\"nv_disp\":\"underflow\"");
    if(DisplaySequenceOpenLocked(live))j.ks("refused","a display sequence of ours is open");
    else{
        if(set>=0){j.ks("set",nvdisp::UnderflowModeName(uint32_t(set)));j.raw(",\"set_result\":[");bool first=true;
            for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if(live&(1u<<h)){
                nvdisp::RmUnderflowProp p=nvdisp::UnderflowSet(h,uint32_t(set));uint32_t st=0;const bool ok=DispRm(nvdisp::kRmSetRgUnderflowProp,&p,sizeof(p),st);
                if(ok)g_underflow.h[h].NoteSet(uint32_t(set));   // an operator's mode stands: the automatic SET skips this head
                if(!first)j.raw(",");first=false;j.raw("{\"head\":");j.dec(h);j.kd("ok",ok?1:0);j.kh("status",st);j.raw("}");}
            j.raw("]");}
        for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if(live&(1u<<h))(void)UnderflowGetLocked(h);
    }
    j.kd("watch",g_underflow.watch?1:0);j.kd("auto",g_underflow.AutoOn()?1:0);j.kd("live_heads",live);j.raw(",\"heads\":[");
    {bool first=true;for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if(live&(1u<<h)){if(!first)j.raw(",");first=false;nvdisp::UnderflowHeadJson(j,h,g_underflow.h[h]);}}
    j.raw("]}\n");
    NvAuxRelease(lock);DebugChannelSend(j.t);
}
void ImpVerb(){   // read-only: IMP_ENABLE, and MCLK_SWITCH_FEATURE_OUTPUTS per live head
    NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);
    const uint32_t live=LiveHeadsLocked();
    nvdisp::JsonBuf<1024> j;j.raw("{\"nv_disp\":\"imp\"");
    if(DisplaySequenceOpenLocked(live))j.ks("refused","a display sequence of ours is open");
    else{
        nvdisp::RmImpParam e=nvdisp::ImpGet(nvdisp::kImpIndexEnable,0);uint32_t st=0;const bool ok=DispRm(nvdisp::kRmImpSetGetParameter,&e,sizeof(e),st);
        j.raw(",\"imp_enable\":{\"ok\":");j.dec(ok?1:0);j.kh("status",st);if(ok)j.kd("value",e.value);j.raw("}");
        j.raw(",\"mclk_switch\":[");bool first=true;
        for(uint32_t h=0;h<nvdisp::kUnderflowHeads;++h)if(live&(1u<<h)){
            nvdisp::RmImpParam m=nvdisp::ImpGet(nvdisp::kImpIndexMclkSwitch,h);const bool mok=DispRm(nvdisp::kRmImpSetGetParameter,&m,sizeof(m),st);
            if(!first)j.raw(",");first=false;nvdisp::ImpMclkJson(j,h,mok,st,m.value);}
        j.raw("]");
    }
    j.kd("live_heads",live);j.raw("}\n");
    NvAuxRelease(lock);DebugChannelSend(j.t);
}

bool NvDispDpWatchOwnsAux(uint32_t channel)
{
    if (!__atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE) || !g_dpRecoverEnabled) return false;
    for (const auto& route : kDpWatchRoutes)
        if (channel == route.aux) return true;
    return false;
}

bool NvDispRetrainSinkLocked(uint32_t channel, uint32_t sor, uint32_t link,
                             nvdisp::DpTrainResult& result)
{
    if (!NvDispDpWatchOwnsAux(channel)) {
        // The raw SOR diagnostic has no presenter/stream handoff. It may
        // still operate on unmanaged routes, but must not retrain a SOR
        // being driven by the Brook presenter.
        for (unsigned head = 0; head < 2; ++head) {
            const auto route = kDpWatchRoutes[head];
            if ((route.aux == channel || route.sor == sor) && g_presenter[head].active &&
                g_driver.Live(head) && DpRouteAttached(head)) {
                result.err = -95;
                result.stage = "active Brook route requires DP recovery";
                return true;
            }
        }
        return false;
    }
#if defined(BROOK_NV_GSP)
    result.err = -22;
    result.stage = "inactive DP route";
    for (unsigned head = 0; head < 2; ++head) {
        const auto route = kDpWatchRoutes[head];
        if (channel != route.aux || sor != route.sor || link != route.link) continue;
        const auto& sink = g_dpWatch[head];
        auto& recovery = g_dpReconnect[head];
        if (!g_presenter[head].active || !g_driver.Live(head) || !DpRouteAttached(head))
            break;
        if (!recovery.SinkMatches(sink.edidValid, sink.edidHash)) {
            result.stage = "sink EDID changed";
            break;
        }
        RememberDpStream(head);
        if (!recovery.lanes || !g_dpStream[head].tuSize) {
            result.stage = "missing committed SST state";
            break;
        }
        PauseDpPresentLocked(head);
        recovery.RequestManual(ApicTickCount());
        g_dpWatch[head].nextSample = 0;
        result.err = -11;
        result.stage = "queued for DP recovery after scanout drain";
        result.queued = true;
        CompositorMarkDirty();
        break;
    }
    return true;
#else
    (void)link;
    return false;
#endif
}

bool NvDispBar1PoolFits(uint64_t bar1) {
    const auto& config = g_runner.base;
    return g_configured && g_backend.bar1 == bar1 &&
           nvbar1::DisplayFits(config.surf[0].pitch, config.surf[0].height,
                               config.surf[0].vram, config.instVram, g_backend.bar1Size);
}

bool NvDispStaticBar1Fits(uint64_t bar1) {
    const auto& config = g_runner.base;
    if (!NvDispBar1PoolFits(bar1) || !g_ceOps || !g_presenter[0].active ||
        !nvbar1::StaticDisplayFits(config.surf[0].pitch, config.surf[0].height,
                                  config.surf[0].vram, config.instVram, g_backend.bar1Size))
        return false;
    for (const auto& p : g_presenter) {
        for (uint32_t slot = 0; slot < p.nbuf; ++slot) {
            if (p.px[slot] && !nvbar1::StaticDisplayAlias(p.vram[slot], uint64_t(p.pitchPx) * p.height * 4))
                return false;
        }
    }
    return true;
}

bool NvDispAdoptGlassExtraSlots(uint64_t vram, uint64_t bytes)
{
    if (g_glassExtraVram || !g_backend.StaticBar1() || !g_ceOps ||
        g_runner.base.isoLimit != nvbar1::kGlassExtraLimit - 1 ||
        !nvbar1::GlassExtraFits(vram, bytes) ||
        !g_presenter[0].active || !FitsExtraGlassSlot(g_driver.f[0]) ||
        (g_presenter[1].active && !FitsExtraGlassSlot(g_driver.f[1]))) return false;
    g_glassExtraVram=vram;
    for (uint32_t head=0; head<NvGlassHeads; ++head)
        if (g_presenter[head].active)
            AddExtraGlassSlot(g_presenter[head],g_driver.f[head]);
    KPrintf("nv-display: Glass extra scanout slots VRAM %lx..%lx\n",
            (unsigned long)vram,(unsigned long)(vram+bytes));
    return true;
}

namespace {
// `nv-disp dump <head> [front|slot <n>] [rows <y0> <y1>] <path>`: read-only copy of a scanout
// slot through its BAR1 alias or PRAMIN (nv_vram_dump.h has the file format). BAR1 reads are uncached
// PCIe round trips (~1 ms per 3840-pixel row), so the copy runs in nv-aux holds of about
// 1 ms with kDumpGapMs between them; a present that meets a hold returns busy and is redone
// by the next loop, as with any nv-aux holder. Nothing is written to the GPU or the slot.
constexpr uint64_t kDumpHoldNs=1000000;
constexpr uint32_t kDumpGapMs=1;
struct DumpSig{bool ok=false;const uint32_t* px=nullptr;uint64_t vram=0;uint32_t width=0,height=0,pitchPx=0;
    uint32_t written=0;uint64_t glass=0;bool ceTarget=false;
    NvGlassPrivateRegion privateRegion{};bool privacyKnown=false;};
// nv-aux lock held, runners built.
DumpSig DumpSigLocked(uint32_t head,uint32_t slot){
    const auto& p=g_presenter[head];DumpSig s{};
    s.ok=p.active&&g_driver.Live(head)&&slot<p.nbuf&&slot<LiveFlipper::kMaxBuffers&&
         (p.px[slot]||(g_backend.StaticBar1()&&g_snapPramin));
    if(!s.ok)return s;
    s.px=p.px[slot];s.vram=p.vram[slot];s.width=p.width;s.height=p.height;s.pitchPx=p.pitchPx;
    s.written=p.slotWriteFrame[slot];s.glass=p.glassEpoch[slot];
    s.ceTarget=(head==0&&p.ceInflight&&p.ceBb==int8_t(slot)) ||
               (g_glassCopyHead==head&&g_glassCopySlot==int8_t(slot));
    s.privacyKnown=PrivateCaptureSlotLocked(head,slot,s.privateRegion);
    return s;
}
void DumpRefuse(const char* why){
    char b[320];nvdump::Json j(b,sizeof(b),"nv_disp","dump");j.kb("ok",false);j.ks("error",why);j.End();DebugChannelSend(b);
}
// Writes `header` then `data` to a new or truncated file; 0 or a negative VFS error.
int DumpWriteFile(const char* path,const void* header,uint64_t headerBytes,const void* data,uint64_t bytes){
    int error=0;
    Vnode* file=VfsOpenModeChecked(path,VFS_O_WRITE|VFS_O_CREATE|VFS_O_TRUNC,0644,&error);
    if(!file)return error?error:-2;
    uint64_t offset=0;
    auto put=[&](const void* src,uint64_t n){
        const auto* b=static_cast<const uint8_t*>(src);
        while(n){const uint64_t piece=n<(1u<<20)?n:(1u<<20);
            const int w=VfsWrite(file,b,piece,&offset);
            if(w<=0)return w?w:-5;
            b+=w;n-=uint64_t(w);}
        return 0;
    };
    int r=put(header,headerBytes);
    if(!r)r=put(data,bytes);
    VfsClose(file);
    return r;
}
void NvDispDump(const char* args){
    nvdump::ScanoutArgs a{};
    if(const char* e=nvdump::ParseScanoutArgs(args,&a)){DumpRefuse(e);return;}
    const uint64_t t0=PresentNowNs();
    NvAuxLock* lock=NvAuxSharedLock();
    // First hold: resolve the slot and its geometry (the buffer is allocated unlocked).
    NvAuxAcquire(lock);
    if(!g_runnersBuilt||!g_presenter[a.head].active||!g_driver.Live(a.head)){NvAuxRelease(lock);DumpRefuse("presenter not live on this head");return;}
    if(a.front){const int8_t front=g_driver.f[a.head].front;a.slot=front>=0?uint32_t(front):~0u;}
    const DumpSig sig=DumpSigLocked(a.head,a.slot);
    NvAuxRelease(lock);
    if(!sig.ok){DumpRefuse(a.front?"no front slot":"slot out of range or not mapped");return;}
    if(!sig.privacyKnown){DumpRefuse("slot capture protection is unresolved");return;}
    nvdump::ScanoutHeader h{};
    if(const char* e=nvdump::ResolveRows(a,sig.height,&h.y0,&h.y1)){DumpRefuse(e);return;}
    h.head=a.head;h.slot=a.slot;h.vram=sig.vram;h.width=sig.width;h.height=sig.height;h.pitch=sig.pitchPx*4;
    const uint64_t bytes=h.DataBytes(),pages=(bytes+4095)/4096;
    const VirtualAddress va=VmmAllocPages(pages,VMM_WRITABLE|VMM_NO_EXEC,MemTag::KernelData,KernelPid);
    if(!va){DumpRefuse("cannot allocate the copy buffer");return;}
    uint32_t* buf=reinterpret_cast<uint32_t*>(va.raw());
    // Copy in bounded holds. The slot must keep its mapping and geometry; a write to it
    // between or during holds (CPU, Glass or CE present) marks the copy torn.
    uint32_t y=h.y0,chunks=0;uint64_t holdMaxNs=0,copyNs=0;bool frontMoved=false;const char* lost=nullptr;
    while(y<h.y1){
        if(chunks)SchedulerSleepMs(kDumpGapMs);
        NvAuxAcquire(lock);
        const uint64_t c0=PresentNowNs();
        const DumpSig now=DumpSigLocked(a.head,a.slot);
        if(!now.ok||now.px!=sig.px||now.vram!=sig.vram||now.width!=sig.width||now.height!=sig.height||now.pitchPx!=sig.pitchPx){
            NvAuxRelease(lock);lost="the slot was unmapped or reconfigured during the copy";break;}
        if(!now.privacyKnown || !(now.privateRegion==sig.privateRegion)){
            NvAuxRelease(lock);lost="slot capture protection changed during the copy";break;}
        const auto& f=g_driver.f[a.head];
        if(!chunks){h.ns=c0;h.front=f.front;h.armed=f.armed;h.retired=f.retired;}
        if(f.front!=int8_t(a.slot))frontMoved=true;
        if(now.written!=sig.written||now.glass!=sig.glass||now.ceTarget)h.torn=true;
        do {
            auto* row=buf+uint64_t(y-h.y0)*h.width;
            if (sig.px) nvdump::PackRows(row,sig.px,sig.pitchPx,h.width,y,y+1);
            else for (uint32_t x=0;x<h.width;++x)
                row[x]=g_snapPramin(sig.vram+(uint64_t(y)*sig.pitchPx+x)*4);
            sig.privateRegion.Mask(row,h.width,1,h.width,0,y);
            ++y;
        }
        while(y<h.y1&&PresentNowNs()-c0<kDumpHoldNs);
        if(DumpSigLocked(a.head,a.slot).ceTarget)h.torn=true;   // a CE copy kicked into it is still landing
        const uint64_t d=PresentNowNs()-c0;
        NvAuxRelease(lock);
        copyNs+=d;if(d>holdMaxNs)holdMaxNs=d;++chunks;
    }
    if(lost){VmmFreePages(va,pages);DumpRefuse(lost);return;}
    const uint64_t c1=PresentNowNs();
    const uint64_t hash=nvdump::Fnv1a(buf,bytes);
    char header[nvdump::kHeaderMax];
    const uint32_t headerBytes=nvdump::FormatHeader(header,sizeof(header),h);
    const int w=headerBytes?DumpWriteFile(a.path,header,headerBytes,buf,bytes):-75;
    VmmFreePages(va,pages);
    const uint64_t t1=PresentNowNs();
    char b[1024];nvdump::Json j(b,sizeof(b),"nv_disp","dump");
    j.kb("ok",w==0);
    if(w){j.ks("error","cannot write the file");j.ki("vfs_error",w);}
    j.ks("path",a.path);j.kd("head",h.head);j.kd("slot",h.slot);j.kh("vram",h.vram);
    j.kd("width",h.width);j.kd("height",h.height);j.kd("pitch",h.pitch);j.kd("y0",h.y0);j.kd("y1",h.y1);
    j.ks("format","XRGB8888");j.kd("ns",h.ns);j.ki("front",h.front);j.ki("armed",h.armed);j.ki("retired",h.retired);
    j.kb("torn",h.torn);j.kb("front_moved",frontMoved);
    j.kd("bytes",bytes);j.kd("header_bytes",headerBytes);j.kd("file_bytes",w?0:bytes+headerBytes);j.kh("fnv1a64",hash);
    j.kd("chunks",chunks);j.kd("hold_max_us",holdMaxNs/1000);j.kd("copy_us",copyNs/1000);
    j.kd("hash_write_us",(t1-c1)/1000);j.kd("total_us",(t1-t0)/1000);j.End();
    DebugChannelSend(b);
}
} // namespace

// ---- `nv-disp rm ...`: RM-owned display phase-0 spike verbs (nv_disp_rm.h). One reversible RM
// step each, one JSON object: the RM status of every call and a register snapshot around it.
// status is register reads only (any boot); discover is read-only (any boot, direct driver
// down); the rest need the /etc/nv-disp-rm boot. Serialised: one verb at a time, every RM call
// under the nv-aux lock as the other display RM controls; never beside a live direct driver.
#if defined(BROOK_NV_GSP)
namespace {
namespace rmd=nvdisp::rmd;
using RmJson=nvdisp::JsonBuf<8192>;
rmd::State g_rmSpike{};
volatile uint32_t g_rmSpikeBusy=0;
alignas(8) uint8_t g_rmJsonStorage[sizeof(RmJson)];
rmd::EdidV2 g_rmEdid;                        // 2 KiB EDID reply (verbs are serialised)
bool RmDirectLive(){return g_runnersBuilt&&(g_driver.AnyLive()||g_runner.st.live||g_runner.st.paused||g_head.st.live||g_head.st.paused);}
uint32_t RmRd(uint32_t r){return g_backend.rd(r);}
// BAR1 writes reach VRAM before RM or the display reads them (nouveau nv50_dmac_kick).
bool RmBar1Flush(){g_backend.wr(nvdisp::kRegBar1Flush,1);const uint64_t end=g_backend.nowUs()+2000;
    while(g_backend.rd(nvdisp::kRegBar1Flush)&2){if(g_backend.nowUs()>end)return false;g_backend.relax();}return true;}
// Zero [vram, vram+bytes) through the BAR1 identity map, flush, and check sample words through
// PRAMIN (independent of BAR1). False when a write did not land.
bool RmZeroVram(uint64_t vram,uint32_t bytes,uint32_t& checked){
    checked=0;for(uint32_t o=0;o<bytes;o+=4)g_backend.vwr(vram+o,0);
    if(!RmBar1Flush()||!g_snapPramin)return false;
    const uint32_t probe[]={0,4,0x1ffc,0x2000,bytes/2,bytes-4};
    for(uint32_t o:probe){if(o>=bytes)continue;if(g_snapPramin(vram+o)!=0)return false;++checked;}
    return true;}
struct RmCalls{
    RmJson& j;bool first=true;uint32_t n=0,failed=0;
    bool call(rmd::Kind k,const char* what,uint32_t client,uint32_t parent,uint32_t handle,uint32_t code,void* p,uint32_t size){
        if(first)j.raw(",\"calls\":[");
        uint32_t st=0;const bool ok=NvGspDispRmCallLocked(uint32_t(k),client,parent,handle,code,p,size,st);
        rmd::CallJson(j,first,k,what,k==rmd::Kind::Free?0:code,handle,st);first=false;++n;if(!ok)++failed;return ok;}
    void close(){if(first)j.raw(",\"calls\":[");j.raw("]");first=false;}
};
void RmDiscover(RmJson& j,RmCalls& c,const NvGspDispRmInfo& info){
    uint32_t client=rmd::kClient,common=rmd::kCommon;const char* who="own";
    if(!g_rmSpike.common){
        client=info.internalClient;common=0x00730000;who="internal";
        bool allocated=false;uint32_t st=0;const bool ok=NvGspDispInternalCommonLocked(allocated,st);
        if(allocated){if(c.first)j.raw(",\"calls\":[");rmd::CallJson(j,c.first,rmd::Kind::Alloc,"NV04_DISPLAY_COMMON (internal)",rmd::kClassCommon,common,st);
            c.first=false;++c.n;if(!ok)++c.failed;}
        if(!ok){c.close();j.ks("client",who);return;}
    }
    // nouveau's per-output order (r535 outp_new / detect / inherit / edid_get): one display id at a time.
    rmd::Supported sup{};const bool supOk=c.call(rmd::Kind::Control,"GET_SUPPORTED",client,0,common,rmd::kCmdGetSupported,&sup,sizeof(sup));
    uint32_t active[4]{},ids=supOk?sup.displayMask:0;bool activeOk[4]{};
    for(uint32_t h=0;h<4;++h){rmd::Active a{0,h,0,0};
        activeOk[h]=c.call(rmd::Kind::Control,"GET_ACTIVE",client,0,common,rmd::kCmdGetActive,&a,sizeof(a));
        if(activeOk[h]){active[h]=a.displayId;ids|=a.displayId;}}
    struct Out{uint32_t id,edidBytes,edidFnv;rmd::OrInfo o;bool orOk,csOk,connected,edidOk;} outs[8]{};uint32_t nOut=0;
    for(uint32_t b=0;b<32&&nOut<8;++b){const uint32_t id=1u<<b;if(!(ids&id))continue;Out& o=outs[nOut++];o.id=id;
        o.o=rmd::OrInfo{};o.o.displayId=id;o.orOk=c.call(rmd::Kind::Control,"OR_GET_INFO",client,0,common,rmd::kCmdOrGetInfo,&o.o,sizeof(o.o));
        rmd::ConnectState cs{};cs.displayMask=id;
        o.csOk=c.call(rmd::Kind::Control,"GET_CONNECT_STATE",client,0,common,rmd::kCmdGetConnectState,&cs,sizeof(cs));
        o.connected=o.csOk&&(cs.displayMask&id);
        if(o.connected){
            __builtin_memset(&g_rmEdid,0,sizeof(g_rmEdid));g_rmEdid.displayId=id;
            o.edidOk=c.call(rmd::Kind::Control,"GET_EDID_V2",client,0,common,rmd::kCmdGetEdidV2,&g_rmEdid,sizeof(g_rmEdid));
            if(o.edidOk&&g_rmEdid.bufferSize<=rmd::kEdidMax){o.edidBytes=g_rmEdid.bufferSize;o.edidFnv=rmd::Fnv1a(g_rmEdid.edidBuffer,g_rmEdid.bufferSize);}
            else o.edidOk=false;
        }
    }
    c.close();
    j.ks("client",who);j.kh("supported",sup.displayMask);j.kh("supported_ddc",sup.displayMaskDDC);
    j.raw(",\"heads\":[");for(uint32_t h=0;h<4;++h){if(h)j.raw(",");j.raw("{\"head\":");j.dec(h);j.kd("ok",activeOk[h]);j.kh("display",active[h]);j.raw("}");}j.raw("]");
    j.raw(",\"outputs\":[");
    for(uint32_t i=0;i<nOut;++i){const Out& o=outs[i];if(i)j.raw(",");j.raw("{\"id\":");j.hex(o.id);j.kd("or_ok",o.orOk);
        if(o.orOk){j.kd("type",o.o.type);j.kd("sor",o.o.index);j.kd("protocol",o.o.protocol);j.kd("location",o.o.location);
            j.kd("dcb",o.o.dcbIndex);j.kd("lit_by_vbios",o.o.bIsLitByVbios);j.kd("dynamic",o.o.bIsDispDynamic);}
        j.kd("connect_ok",o.csOk);j.kd("connected",o.connected);j.kd("edid_ok",o.edidOk);
        if(o.edidOk){j.kd("edid_bytes",o.edidBytes);j.kh("edid_fnv",o.edidFnv);}j.raw("}");}
    j.raw("]");
}
void RmVerb(const char* args){
    const rmd::Verb v=rmd::ParseVerb(args);
    if(v==rmd::Verb::Unknown){
        DebugChannelSend("{\"nv_disp_rm\":\"?\",\"error\":\"verbs: status client instmem common root static manual-dp discover core alloc|free|update free\"}\n");return;}
    if(__atomic_exchange_n(&g_rmSpikeBusy,1u,__ATOMIC_ACQUIRE)){DebugChannelSend("{\"nv_disp_rm\":\"busy\"}\n");return;}
    RmJson& j=*new(g_rmJsonStorage) RmJson{};   // one buffer, owned while g_rmSpikeBusy is held
    j.raw("{\"nv_disp_rm\":\"");j.raw(rmd::VerbName(v));j.raw("\"");
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
    if (g_glassCopyHead < NvGlassHeads || g_glassCaptureSlot >= 0) {
        NvAuxRelease(lock);
        __atomic_store_n(&g_rmSpikeBusy, 0u, __ATOMIC_RELEASE);
        DebugChannelSend("{\"nv_disp_rm\":\"busy\",\"msg\":\"display copy in flight\"}\n");
        return;
    }
    EnsureRunners();
    if(!g_configured&&!Configure()){NvAuxRelease(lock);
        DebugChannelSend("{\"nv_disp_rm\":\"error\",\"error\":\"display BARs not configured\"}\n");
        __atomic_store_n(&g_rmSpikeBusy,0u,__ATOMIC_RELEASE);return;}
    const NvGspDispRmInfo info=NvGspDispRmInfoGet();
    rmd::Gate g;g.markerBoot=g_dispRmBoot;g.rmUp=info.rmUp;g.directLive=RmDirectLive();g.bar1Identity=info.bar1Identity&&g_snapPramin;
    j.ks("boot",g_dispRmBoot?"rm":"direct");
    rmd::State& s=g_rmSpike;
    const rmd::Check chk=rmd::Prereq(v,s,g);
    if(!chk.ok()){if(chk.error)j.ks("error",chk.error);if(chk.need)j.ks("need",chk.need);
        rmd::StateJson(j,s);NvAuxRelease(lock);j.raw("}\n");DebugChannelSend(j.t);__atomic_store_n(&g_rmSpikeBusy,0u,__ATOMIC_RELEASE);return;}
    const rmd::Layout L=rmd::LayoutFor(g_backend.bar1Size);
    const rmd::Snap before=rmd::TakeSnap(RmRd);
    RmCalls c{j};
    const uint32_t ic=info.internalClient,isub=info.internalSubdevice;
    rmd::UpdateWatch watch;bool watched=false;
    switch(v){
    case rmd::Verb::Status:{
        j.kd("rm_up",info.rmUp);j.kd("bar1_identity",g.bar1Identity);j.kd("direct_live",g.directLive);
        j.raw(",\"objects\":{\"client\":");if(s.client&rmd::kHaveClient)j.hex(rmd::kClient);else j.raw("null");
        j.raw(",\"device\":");if(s.client&rmd::kHaveDevice)j.hex(rmd::kDevice);else j.raw("null");
        j.raw(",\"subdevice\":");if(s.client&rmd::kHaveSubdevice)j.hex(rmd::kSubdevice);else j.raw("null");
        j.raw(",\"common\":");if(s.common)j.hex(rmd::kCommon);else j.raw("null");
        j.raw(",\"root\":");if(s.root)j.hex(rmd::kRoot);else j.raw("null");
        j.raw(",\"core\":");if(s.core)j.hex(rmd::kCore);else j.raw("null");
        j.raw(",\"instmem\":");if(s.instmem)j.hex(s.inst);else j.raw("null");
        j.raw(",\"core_push\":");if(s.corePush)j.hex(s.corePushVram);else j.raw("null");
        j.raw(",\"internal\":{\"client\":");j.hex(info.internalClient);j.kd("nvc570",info.internalRoot);j.kd("common",info.internalCommon);j.raw("}}");
        const rmd::InstRegs ir=rmd::DecodeInst(before.v[0],before.v[1]);
        j.raw(",\"inst\":{\"valid\":");j.dec(ir.valid);j.kd("target",ir.target);j.kh("addr",ir.addr);j.raw("}");
        j.kh("layout_inst",L.inst);j.kh("layout_core_push",L.corePush);
        j.ks("core_state",rmd::CoreStateName(before.v[3]));
        rmd::SnapJson1(j,before);
        j.raw(",\"heads\":[");rmd::HeadJson(j,0,RmRd);j.raw(",");rmd::HeadJson(j,1,RmRd);j.raw("]");
        rmd::StateJson(j,s);NvAuxRelease(lock);j.raw("}\n");DebugChannelSend(j.t);
        __atomic_store_n(&g_rmSpikeBusy,0u,__ATOMIC_RELEASE);return;}
    case rmd::Verb::Client:{
        if(!(s.client&rmd::kHaveClient)){rmd::ClientAlloc a{};a.hClient=rmd::kClient;a.processID=~0u;
            const char nm[]="brook-disp";__builtin_memcpy(a.processName,nm,sizeof(nm));
            if(c.call(rmd::Kind::Alloc,"NV01_ROOT",rmd::kClient,0,rmd::kClient,rmd::kClassRoot,&a,sizeof(a)))s.client|=rmd::kHaveClient;}
        if((s.client&rmd::kHaveClient)&&!(s.client&rmd::kHaveDevice)){rmd::DeviceAlloc d{};d.hClientShare=rmd::kClient;
            if(c.call(rmd::Kind::Alloc,"NV01_DEVICE_0",rmd::kClient,rmd::kClient,rmd::kDevice,rmd::kClassDevice,&d,sizeof(d)))s.client|=rmd::kHaveDevice;}
        if((s.client&rmd::kHaveDevice)&&!(s.client&rmd::kHaveSubdevice)){rmd::SubdeviceAlloc sd{0};
            if(c.call(rmd::Kind::Alloc,"NV20_SUBDEVICE_0",rmd::kClient,rmd::kDevice,rmd::kSubdevice,rmd::kClassSubdevice,&sd,sizeof(sd)))s.client|=rmd::kHaveSubdevice;}
        c.close();j.ks("client","own");break;}
    case rmd::Verb::Instmem:{
        const rmd::InstRegs fw=rmd::DecodeInst(before.v[0],before.v[1]);
        if(fw.valid&&fw.addr<L.inst+nvdisp::kInstBytes&&L.inst<fw.addr+nvdisp::kInstBytes){c.close();j.ks("error","the firmware's instance memory is in this block");break;}
        uint32_t checked=0;
        if(!RmZeroVram(L.inst,nvdisp::kInstBytes,checked)){c.close();j.ks("error","zeroing the block through BAR1 did not reach VRAM");j.kd("checked",checked);break;}
        rmd::WriteInstMem p=rmd::InstMemParams(L.inst);
        if(c.call(rmd::Kind::Control,"WRITE_INST_MEM",ic,0,isub,rmd::kCmdWriteInstMem,&p,sizeof(p))){s.instmem=true;s.inst=L.inst;}
        c.close();j.kh("inst",L.inst);j.kd("bytes",nvdisp::kInstBytes);j.kd("ramht_bytes",nvdisp::kHashBytes);j.kd("zero_checked",checked);break;}
    case rmd::Verb::Common:
        if(c.call(rmd::Kind::Alloc,"NV04_DISPLAY_COMMON",rmd::kClient,rmd::kDevice,rmd::kCommon,rmd::kClassCommon,nullptr,0))s.common=true;
        c.close();j.ks("client","own");break;
    case rmd::Verb::Root:
        if(c.call(rmd::Kind::Alloc,"NVC570_DISPLAY",rmd::kClient,rmd::kDevice,rmd::kRoot,rmd::kClassDisp,nullptr,0))s.root=true;
        c.close();j.ks("client","own");break;
    case rmd::Verb::Static:{
        rmd::StaticInfo si{};rmd::NumHeads nh{};rmd::AllHeadMask hm{};rmd::Supported sp{};
        const bool a=c.call(rmd::Kind::Control,"GET_STATIC_INFO",ic,0,isub,rmd::kCmdGetStaticInfo,&si,sizeof(si));
        const bool b=c.call(rmd::Kind::Control,"GET_NUM_HEADS",rmd::kClient,0,rmd::kCommon,rmd::kCmdGetNumHeads,&nh,sizeof(nh));
        const bool d=c.call(rmd::Kind::Control,"GET_ALL_HEAD_MASK",rmd::kClient,0,rmd::kCommon,rmd::kCmdGetAllHeadMask,&hm,sizeof(hm));
        const bool e=c.call(rmd::Kind::Control,"GET_SUPPORTED",rmd::kClient,0,rmd::kCommon,rmd::kCmdGetSupported,&sp,sizeof(sp));
        c.close();
        if(a){j.raw(",\"static\":{\"fe_hw_sys_cap\":");j.hex(si.feHwSysCap);j.kh("window_present_mask",si.windowPresentMask);
            j.kd("fb_remapper",si.bFbRemapperEnabled);j.kd("num_heads",si.numHeads);j.kd("i2c_port",si.i2cPort);
            j.kh("internal_active_mask",si.internalDispActiveMask);j.kh("edp_mask",si.embeddedDisplayPortMask);
            j.kd("ext_mux",si.bExternalMuxSupported);j.kd("int_mux",si.bInternalMuxSupported);j.kd("num_disp_channels",si.numDispChannels);j.raw("}");}
        if(b)j.kd("num_heads",nh.numHeads);if(d)j.kh("head_mask",hm.headMask);
        if(e){j.kh("supported",sp.displayMask);j.kh("supported_ddc",sp.displayMaskDDC);}
        break;}
    case rmd::Verb::ManualDp:{
        rmd::ManualDp m{0};
        if(c.call(rmd::Kind::Control,"DP_SET_MANUAL_DISPLAYPORT",rmd::kClient,0,rmd::kCommon,rmd::kCmdSetManualDp,&m,sizeof(m)))s.manualDp=true;
        c.close();break;}
    case rmd::Verb::Discover: RmDiscover(j,c,info);break;
    case rmd::Verb::CoreAlloc:{
        uint32_t checked=0;
        if(!RmZeroVram(L.corePush,nvdisp::kPushBytes,checked)){c.close();j.ks("error","zeroing the pushbuffer page through BAR1 did not reach VRAM");break;}
        rmd::ChannelPushbuffer pb=rmd::CorePushbufferParams(L.corePush);
        if(c.call(rmd::Kind::Control,"CHANNEL_PUSHBUFFER",ic,0,isub,rmd::kCmdChannelPushbuffer,&pb,sizeof(pb))){
            s.corePush=true;s.corePushVram=L.corePush;
            rmd::ChannelDmaAlloc a=rmd::CoreAllocParams(s.corePut);
            if(c.call(rmd::Kind::Alloc,"NVC57D_CORE_CHANNEL_DMA",rmd::kClient,rmd::kRoot,rmd::kCore,rmd::kClassCore,&a,sizeof(a)))s.core=true;
        }
        c.close();j.kh("push",L.corePush);j.kh("put_start",s.corePut);j.ks("core_state",rmd::CoreStateName(RmRd(nvdisp::RegChnStatus(nvdisp::kChidCore))));break;}
    case rmd::Verb::CoreFree:{
        const uint32_t put=RmRd(nvdisp::RegPut(nvdisp::kChidCore));   // nouveau r535_core_fini keeps PUT for the next alloc
        if(c.call(rmd::Kind::Free,"NVC57D_CORE_CHANNEL_DMA",rmd::kClient,rmd::kRoot,rmd::kCore,0,nullptr,0)){s.core=false;s.corePut=put&0xffc;}
        c.close();j.kh("suspend_put",put);break;}
    case rmd::Verb::CoreUpdate:{
        c.close();
        rmd::CorePush p;
        if(!rmd::PackCoreUpdate(s.corePut,p)){j.ks("error","the 4 KiB ring would wrap (core free, core alloc)");break;}
        for(uint32_t i=0;i<p.n;++i)g_backend.vwr(s.corePushVram+p.start+i*4,p.w[i]);
        bool landed=RmBar1Flush()&&g_snapPramin;
        for(uint32_t i=0;landed&&i<p.n;++i)landed=g_snapPramin(s.corePushVram+p.start+i*4)==p.w[i];
        if(!landed){j.ks("error","the pushbuffer words did not reach VRAM; PUT not written");break;}
        g_backend.wr(nvdisp::RegPut(nvdisp::kChidCore),p.put);s.corePut=p.put;++s.updates;
        j.kh("start",p.start);j.kd("words",p.n);
        watch.put=p.put;watched=true;
        // up to 500 ms, one sample a millisecond, each under the lock (BAR0 page cache)
        const uint64_t t0=g_backend.nowUs();
        for(uint64_t now=t0;now-t0<500000;now=g_backend.nowUs()){
            watch.Feed(uint32_t(now-t0),RmRd(nvdisp::RegGet(nvdisp::kChidCore)),RmRd(nvdisp::RegChnStatus(nvdisp::kChidCore)),
                       RmRd(nvdisp::kRegCtrlDisp),RmRd(nvdisp::kRegExcOther),RmRd(nvdisp::RegExcept(nvdisp::kChidCore)),
                       RmRd(rmd::kRegSuperStat),RmRd(nvdisp::kRegIntrDispatch));
            NvAuxRelease(lock);SchedulerSleepMs(1);NvAuxAcquire(lock);
        }
        break;}
    case rmd::Verb::Free:{
        rmd::FreeStep steps[6];const uint32_t n=rmd::FreePlan(s,steps);
        if(s.core)s.corePut=RmRd(nvdisp::RegPut(nvdisp::kChidCore))&0xffc;
        for(uint32_t i=0;i<n;++i)if(c.call(rmd::Kind::Free,steps[i].what,rmd::kClient,steps[i].parent,steps[i].handle,0,nullptr,0))rmd::FreeApply(s,steps[i]);
        c.close();j.raw(",\"kept\":[");bool f=true;
        if(s.instmem){j.raw("\"instmem\"");f=false;}if(s.manualDp){if(!f)j.raw(",");j.raw("\"manual_dp\"");}j.raw("]");
        break;}
    default: c.close();break;
    }
    const rmd::Snap after=rmd::TakeSnap(RmRd);
    NvAuxRelease(lock);
    if(watched)watch.Json(j);
    j.kd("failed",c.failed);
    rmd::SnapJson(j,before,after);rmd::StateJson(j,s);
    j.raw("}\n");DebugChannelSend(j.t);
    __atomic_store_n(&g_rmSpikeBusy,0u,__ATOMIC_RELEASE);
}
} // namespace
#else
namespace { void RmVerb(const char*){DebugChannelSend("{\"nv_disp_rm\":\"error\",\"error\":\"built without BROOK_NV_GSP\"}\n");} }
#endif

void DpRelinkVerb(const char* arg)
{
    while (*arg == ' ') ++arg;
    if (strcmp(arg, "0") && strcmp(arg, "1")) {
        DebugChannelSend("{\"nv_dp_relink\":0,\"error\":\"usage: nv-disp relink <0|1>\"}\n");
        return;
    }
    const unsigned head = unsigned(*arg - '0');
    const auto route = kDpWatchRoutes[head];
    nvdisp::DpTrainResult result{};
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool handled = NvDispRetrainSinkLocked(route.aux, route.sor, route.link, result);
    NvAuxRelease(lock);
    BridgeReplyBuffer<DebugChannelSend> reply;
    reply.text("{\"nv_dp_relink\":1,");
    reply.field("head", head);
    reply.text(",");
    reply.field("ok", handled && result.eq);
    reply.text(",");
    reply.field("queued", handled && result.queued);
    reply.text(",");
    reply.field("rc", handled ? -result.err : 19);
    reply.text(",\"stage\":");
    reply.quoted(handled ? result.stage : "DP recovery unavailable or disabled");
    reply.text("}\n");
    reply.send();
}

void DpTraceVerb(const char* arg)
{
#if defined(BROOK_NV_GSP)
    const bool on = strcmp(arg, "on") == 0;
    const bool off = strcmp(arg, "off") == 0;
    if (!on && !off && strcmp(arg, "status") != 0) {
        DebugChannelSend("{\"nv_dp_trace\":\"usage: nv-disp dp trace on|off|status\"}\n");
        return;
    }
    NvAuxLock* lock = NvAuxSharedLock();
    if (!NvAuxTryAcquire(lock)) {
        DebugChannelSend("{\"nv_dp_trace\":\"busy\"}\n");
        return;
    }
    if (on || off) {
        g_dpTrace.Enable(on);
        if (g_runnersBuilt) g_driver.onRetire = on ? DpTraceRetired : nullptr;
    }
    const auto trace = g_dpTrace;
    const bool watched = __atomic_load_n(&g_dpWatchEnabled, __ATOMIC_ACQUIRE);
    NvAuxRelease(lock);
    BridgeReplyBuffer<DebugChannelSend> reply;
    reply.text("{");
    reply.field("enabled", trace.enabled);
    reply.text(",");
    reply.field("boot_armed", g_dpTraceBoot);
    reply.text(",");
    reply.field("watch", watched);
    reply.text(",");
    reply.field("generation", trace.generation);
    reply.text(",");
    reply.field("requests", trace.requests);
    reply.text(",");
    reply.field("request_cap", nvdisp::DpRecoveryTrace::MaxRequests);
    reply.text(",");
    reply.field("head0_frames", trace.heads[0].frames);
    reply.text(",");
    reply.field("head1_frames", trace.heads[1].frames);
    reply.text("}\n");
    reply.send();
#else
    (void)arg;
    DebugChannelSend("{\"nv_dp_trace\":\"GSP-RM build required\"}\n");
#endif
}

bool NvDispHandle(const char* command){
    static const char prefix[]="bridge hardware nv-disp";
    const uint32_t n=sizeof(prefix)-1;
    if(strncmp(command,prefix,n)!=0||(command[n]&&command[n]!=' '))return false;
    const char* rest=command+n;while(*rest==' ')++rest;
    const auto status=nvdisp::ParseDriverStatusRequest(rest);
    if(status==nvdisp::DriverStatusRequest::Cached){CachedDriverStatus();return true;}
    if(status==nvdisp::DriverStatusRequest::Invalid){
        DebugChannelSend("{\"nv_disp\":\"error\",\"msg\":\"Expected driver status [live]\"}\n");
        return true;
    }
    if(DesktopVblankClockCommand(rest))return true;
    if(strcmp(rest,"link-watch")==0){DpWatchStatus();return true;}
    if(strncmp(rest,"dp trace",8)==0&&(rest[8]==0||rest[8]==' ')){
        rest+=8;while(*rest==' ')++rest;DpTraceVerb(rest);return true;}
    if(strncmp(rest,"relink",6)==0&&(rest[6]==0||rest[6]==' ')){DpRelinkVerb(rest+6);return true;}
    // Read-only and self-locking: before the lazy Configure below.
    if(strncmp(rest,"dump",4)==0&&(rest[4]==0||rest[4]==' ')){NvDispDump(rest+4);return true;}
    if(strncmp(rest,"underflow",9)==0&&(rest[9]==0||rest[9]==' ')){UnderflowVerb(rest+9);return true;}
    if(strcmp(rest,"imp")==0){ImpVerb();return true;}
    if(strncmp(rest,"rm",2)==0&&(rest[2]==0||rest[2]==' ')){RmVerb(rest+2);return true;}   // self-locking
    // RM display boot: the direct path never touches the display; read-only verbs only.
    if(g_dispRmBoot&&!(strncmp(rest,"status",6)==0||strcmp(rest,"snap")==0||strncmp(rest,"plan",4)==0||strcmp(rest,"head1 status")==0)){
        DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"RM boot policy: the display belongs to GSP-RM (nv-disp rm ...)\"}\n");
        return true;}
    NvAuxLock* lock=NvAuxSharedLock();
    NvAuxAcquire(lock);
    if (g_backend.coldBoot && strcmp(rest,"status") && strcmp(rest,"snap") &&
        strcmp(rest,"head1 status") && strcmp(rest,"driver desktop status") &&
        status!=nvdisp::DriverStatusRequest::Live) {
        NvAuxRelease(lock);
        DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"cold desktop owns display channels\"}\n");
        return true;
    }
    if ((g_glassCopyHead < NvGlassHeads || g_glassCaptureSlot >= 0) &&
        strcmp(rest, "status") != 0 && strcmp(rest, "driver desktop status") != 0 &&
        strcmp(rest, "driver desktop stats") != 0) {
        NvAuxRelease(lock);
        DebugChannelSend("{\"nv_disp\":\"busy\",\"msg\":\"display copy in flight\"}\n");
        return true;
    }
    EnsureRunners();
    // Configure lazily (PCI config reads + a few window-state reads) unless a run is live.
    const bool headLive=g_head.st.live||g_head.st.paused;
    if(!g_configured||(!g_backend.coldBoot&&!g_runner.st.live&&!g_runner.st.paused&&!headLive)){if(!Configure()){NvAuxRelease(lock);return true;}}
    if(strncmp(rest,"driver",6)==0&&(rest[6]==0||rest[6]==' ')){
        g_driver.b=&g_backend;g_driver.r0=&g_runner;g_driver.r1=&g_head;
        const char* v=rest+6;while(*v==' ')++v;
        // `driver desktop on|off|on1|off1|status|stats [reset]|anim on|off`: the compositor presents into
        // head 0's flips (D2) and head 1's as a second output (D3). `off` takes both down.
        if(strncmp(v,"desktop",7)==0){v+=7;while(*v==' ')++v;
            if(strncmp(v,"on1",3)==0){g_dpDesiredHeads|=2u;const bool ok=Presenter1OnLocked();NvAuxRelease(lock);if(ok)Head1Publish();PresenterStatus();return true;}
            if(strncmp(v,"off1",4)==0){g_dpDesiredHeads&=~2u;Presenter1OffLocked();NvAuxRelease(lock);Head1Unpublish();PresenterStatus();return true;}
            if(strncmp(v,"on",2)==0){g_dpDesiredHeads|=1u;const bool ok=PresenterOnLocked();NvAuxRelease(lock);if(ok){NvLayerSetRetireHook(NvLayerRetireLocked);CompositorSetPrimaryPresenter(&g_presenterOps);}PresenterStatus();return true;}
            if(strncmp(v,"off",3)==0){
                g_dpDesiredHeads=0;
                if(g_presenter[1].active)Presenter1OffLocked();
                g_presenter[0].active=false;NvAuxRelease(lock);Head1Unpublish();CompositorSetPrimaryPresenter(nullptr);
                NvAuxAcquire(lock);g_driver.out0External=false;(void)g_driver.Down0();NvAuxRelease(lock);PresenterStatus();return true;}
            // `anim on|off`: the compositor's pacing probe (a moving square on every output).
            if(strncmp(v,"anim",4)==0){v+=4;while(*v==' ')++v;NvAuxRelease(lock);CompositorSetPacingProbe(strncmp(v,"on",2)==0);
                DebugChannelSend(CompositorPacingProbe()?"{\"nv_display\":\"anim\",\"on\":1}\n":"{\"nv_display\":\"anim\",\"on\":0}\n");return true;}
            // `drag <slot> on|off`: the compositor's drag probe (window slot from `bridge ui windows`, id-1).
            if(strncmp(v,"drag",4)==0){v+=4;while(*v==' ')++v;uint32_t slot=0;bool num=false;while(*v>='0'&&*v<='9'){slot=slot*10+uint32_t(*v-'0');++v;num=true;}
                while(*v==' ')++v;const bool on=strncmp(v,"on",2)==0;NvAuxRelease(lock);
                const bool ok=num&&slot<64&&CompositorSetDragProbe(int(slot),on);
                DebugChannelSend(ok?"{\"nv_display\":\"drag\",\"ok\":1}\n":"{\"nv_display\":\"drag\",\"ok\":0}\n");return true;}
            if(strncmp(v,"stats",5)==0){v+=5;while(*v==' ')++v;PresenterStats(strncmp(v,"reset",5)==0);NvAuxRelease(lock);return true;}
            PresenterStatus();NvAuxRelease(lock);return true;}
        // The diagnostics can reinitialize or flip fixed scanout slots.
        // Leave them unavailable while a Glass copy still owns one.
        if((g_glassUncertainSource||g_softwareUncertainDestination>=0) && strncmp(v,"status",6)!=0) {
            DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"Glass destination quarantined\"}\n");
            NvAuxRelease(lock);return true;
        }
        if(!headLive&&!g_driver.Live(1)&&!ConfigureHead()){NvAuxRelease(lock);return true;}
        g_driver.Command(rest+6);
        NvAuxRelease(lock);return true;
    }
    if(strncmp(rest,"direct",6)==0&&(rest[6]==0||rest[6]==' ')){   // zero-copy step 2 A/B: direct on|off
        const char* v=rest+6;while(*v==' ')++v;
        if(!strncmp(v,"off",3))g_directOff=true;else if(!strncmp(v,"on",2))g_directOff=false;
        NvAuxRelease(lock);
        DebugChannelSend(g_directOff?"{\"nv_disp\":\"direct\",\"enabled\":false}\n":"{\"nv_disp\":\"direct\",\"enabled\":true}\n");
        return true;}
    if(strncmp(rest,"snap",4)==0){NvDispSnapLocked("bridge");NvAuxRelease(lock);DebugChannelSend("{\"nv_disp\":\"snap\",\"msg\":\"see the kernel log (nv_snap lines)\"}\n");return true;}
    if((g_driver.AnyLive()||g_glassUncertainSource||g_softwareUncertainDestination>=0)&&
       strncmp(rest,"status",6)!=0&&strncmp(rest,"head1 status",12)!=0){
        DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"the resident driver owns the display (nv-disp driver down)\"}\n");
        NvAuxRelease(lock);return true;
    }
    if(g_backend.StaticBar1() && strcmp(rest,"head1 status") &&
       strncmp(rest,"status",6) && strncmp(rest,"plan",4)){
        DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"standalone display runs unavailable with static BAR1 pool\"}\n");
        NvAuxRelease(lock);return true;
    }
    if(strncmp(rest,"head1",5)==0&&(rest[5]==0||rest[5]==' ')){
        if(!headLive&&!ConfigureHead()){NvAuxRelease(lock);return true;}
        g_head.Command(rest+5);
    }else if(headLive&&strncmp(rest,"status",6)!=0){
        DebugChannelSend("{\"nv_disp\":\"refused\",\"msg\":\"a head-1 run is live\"}\n");
    }else g_runner.Command(rest);
    NvAuxRelease(lock);
    return true;
}
// Desktop start (kernel.cpp, after the compositor thread): with /etc/nv-display = "1\n",
// bring head-0 flips up in a short-lived thread and hand the compositor the presenter.
NvHead0Arm NvDispHead0Arm(){
    NvHead0Arm a{};
    NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);
    a.live=g_driver.Live(0);a.state=uint32_t(g_driver.f[0].state);
    if(g_configured){
        const uint32_t ch=nvdisp::ChidWndw(nvdisp::kDriverWindow[0]);
        a.iso=g_backend.rd(nvdisp::RegArm(ch,nvdisp::c57e::SET_CONTEXT_DMA_ISO0));
        a.offset=g_backend.rd(nvdisp::RegArm(ch,nvdisp::c57e::SET_OFFSET0));
    }
    NvAuxRelease(lock);
    return a;
}
NvHead0Arm NvDispHead0Fence(bool on,const char* why){
    if(on){
        __atomic_store_n(&g_head0Fence,true,__ATOMIC_RELEASE);
        {
            NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);
            g_driver.f[0].InvalidatePolicyRoute();
            NvAuxRelease(lock);
        }
        // let an armed flip land (the presenter's Tick moves it to Idle) before RM work starts
        for(int i=0;i<100;++i){
            NvAuxLock* lock=NvAuxSharedLock();NvAuxAcquire(lock);
            if(g_driver.Live(0))g_driver.Tick(DisplayTickUnavailableLocked());
            const bool armed=(g_driver.Live(0)&&g_driver.f[0].state==nvdisp::FlipState::Armed) ||
                             g_glassCopyHead == 0 || g_glassCaptureSlot >= 0;
            NvAuxRelease(lock);
            if(!armed)break;
            SchedulerSleepMs(2);
        }
    }
    const NvHead0Arm a=NvDispHead0Arm();
    KPrintf("{\"nv_driver\":\"fence\",\"on\":%d,\"why\":\"%s\",\"live\":%d,\"flip\":%u,\"arm_iso\":\"%x\",\"arm_offset\":\"%x\"}\n",
            on?1:0,why,a.live?1:0,a.state,a.iso,a.offset);
    if(!on)__atomic_store_n(&g_head0Fence,false,__ATOMIC_RELEASE);
    return a;
}
void NvDisplayHeadlessStart(){
#if defined(BROOK_NV_GSP)
    const auto flag = BootFeatureOverride("nv-dp-reconnect",features::Platform::Nvidia);
    if (g_coldStartImage && (!flag.data || features::Matches(flag,"on")) && MarkerSet("/etc/nv-display") &&
        !NvDispRmRequested() && MarkerSet("/etc/nv-gsp") &&
        !FileExists("/etc/nv-gsp-no-autostart") && !FileExists("/etc/nv-gsp-headless-p4") &&
        !FileExists("/etc/nv-gsp-no-ce-present")) {
        if (auto* t=KernelThreadCreate("nv_dp_cold",ColdStartThread,nullptr,3)) {
            KPrintf("nv-dp-cold: armed gop=absent\n");
            SchedulerAddProcess(t);
            return;
        }
        KPrintf("nv-dp-cold: thread start failed\n");
    }
    if (g_dpTraceBoot) KPrintf("nv-dp-trace: boot gop=absent discovery=0 reason=no-firmware-mode\n");
    NvGspAutostartHeadless();
#endif
}
void NvDisplayDesktopStart(){
    // No /etc/nv-display (builder without --nv-display): Brook leaves the display engine alone
    // (GOP framebuffer stays as the firmware set it), but GSP-RM still comes up headless (plain
    // p4, no keep-display, no CE present) - the 27 Nov "hands-off display" A/B.
    if(!MarkerSet("/etc/nv-display")){
#if defined(BROOK_NV_GSP)
        if (g_dpTraceBoot) KPrintf("nv-dp-trace: boot discovery=0 reason=resident-display-disabled\n");
        NvGspAutostartHeadless();
#endif
        return;
    }
    // RM boot policy: no direct bring-up (no channel connect, modeset, presenter, supervisor or
    // DP trainer). The firmware picture stays as found and the desktop stays on the GOP software
    // path; GSP-RM boots keep-display (BAR1 identity map) without waiting for lit heads.
    if(NvDispRmRequested()){
        g_dispRmBoot=true;
        KPrintf("nv-display: RM boot policy: direct bring-up skipped, firmware picture kept, desktop on the GOP framebuffer\n");
#if defined(BROOK_NV_GSP)
        if (g_dpTraceBoot) KPrintf("nv-dp-trace: boot discovery=0 reason=RM-display-policy\n");
        NvGspAutostartDispRm();
#else
        KPrintf("nv-display: built without BROOK_NV_GSP; GSP-RM does not boot\n");
#endif
        return;
    }
    g_underflow.markerOff=MarkerSet("/etc/nv-disp-underflow-off");
    if(g_underflow.AutoOn())SetSecondHook(UnderflowPollHook);   // inert until GSP-RM runs and a head is live
    else KPrintf("nv-disp: automatic underflow mode/poll off (/etc/nv-disp-underflow-off)\n");
    Process* t=KernelThreadCreate("nv_display",DesktopStartThread,nullptr,3);
    if(t)SchedulerAddProcess(t);else KPrintf("nv-display: thread start failed\n");
}
// Telemetry (nv_gpu_telemetry.h): the totals the poll keeps, no RM control. Caller holds the nv-aux lock.
void NvDispUnderflowSnapshotLocked(nvdisp::UnderflowSnap& out){out=nvdisp::UnderflowTake(g_underflow,ApicTickCount());}
} // namespace brook
