#pragma once
// RTX 2080 resident display driver, hot path: page flips on one window channel
// without the Plan executor or per-step logging (design: notes
// rtx2080-dual-monitor-design.md §3). Proven on hardware by the step-3 runs:
// SET_PRESENT_CONTROL 0 (no MPI wait under the GOP head), NON_TEARING, image
// state + window-only UPDATE; completion = GET == PUT, ARM offset/ISO == the
// submission, METHOD_EXEC idle and UPD_STATE IDLE, then a subsequent LOADV
// (window notifiers only reach BEGUN).
//
// Guard by construction: the flipper writes only its channel's PUT, the BAR1 flush
// register and its head's EVT_STAT_HEAD_TIMING (W1C of VBLANK), and VRAM inside its
// own ring. Anything else is refused and fails the flipper.
#include "nv_disp_plan.h"
#include "nv_arm_observation.h"
#include "display_output.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME)
#include "rtx_pairing_ce_present.h"
#include "rtx_neutral_refresh.h"
#endif

namespace brook::nvdisp {

enum class FlipState:uint8_t{Off,Idle,Armed,Failed};
enum class FlipFail:uint8_t{None,Guard,Exception,Timeout,Flush,Bounds};
// frames: RG scanline wraps seen by Tick (vline decreased); vblanks: EVT_STAT VBLANK bits
// seen (live a087416d: only 5 over 300 flips, so it does not latch every frame unserviced).
// latchBlank/latchActive: the scanline when a completion was first seen, inside the
// vertical blank (>= active height) or in the active area (tear test).
// latHist: completion latency (arm -> ARM shows the submission), bins <100us, <1ms, <4ms,
// <8ms, <12ms, <17ms, >=17ms. "ARM" is the armed state; whether the scanout swaps then or
// at the next LOADV is what the latency and line histograms show. lineHist: the scanline
// at completion in 8 bins of the vertical total. Blank = outside [blank end, blank start]
// (HEAD_SET_RASTER_BLANK_END/START, ARM), as drm/nouveau classify scanout position.
struct FlipStats{uint32_t presents=0,completes=0,replaced=0,wraps=0,lastLatUs=0,maxLatUs=0,latchBlank=0,latchActive=0,lastLatchLine=0,paced=0;
                 uint64_t vblanks=0,frames=0,latSumUs=0;uint32_t latHist[7]{},lineHist[8]{};};

constexpr uint32_t RegHeadTimingEvt(uint32_t h){return 0x611800+h*4;} // EVT_STAT_HEAD_TIMING, bit 2 VBLANK (W1C)
constexpr uint32_t kEvtVblank=0x4;
constexpr uint32_t RegRgPos(uint32_t h){return 0x616330+h*0x800;} // vline 15:0 (gv100_head_rgpos)
// NV_PDISP_POSTCOMP_HEAD_LOADV_COUNTER (dev_disp.h v03_00): counts LOADV, the vblank-time
// load of the ARMED state (0x690800+ is ARMED_BASEADR, not active) into the active state.
// Live 11b0ec05: ARM matched the submission in microseconds (latch_active 120/120), which
// is the armed state; the scanout switches at the next LOADV. Completion therefore waits
// for this counter to move past its value at arm time.
constexpr uint32_t RegLoadvCounter(uint32_t h){return 0x61611c+h*0x800;}

// NV_UFLUSH_L2_FLUSH_DIRTY: write 1, poll bits 1:0 clear (nouveau gf100_ltc_flush). Write-back only.
constexpr uint32_t kRegL2FlushDirty=0x070010;
// Kick ordering (27 Nov NVK head freeze): 0 = BAR1 flush then PUT (the D1 path); 1 = also read the
// last word back through BAR1 before the flush; 2 = 1 + L2 flush-dirty before PUT. Default 1: with
// GSP-RM up BAR1 is virtual (our identity tables in VRAM), so a posted ring write can wait on a
// BAR1 page walk while the PUT (BAR0) overtakes it and the window fetches stale words. A BAR read
// is how nouveau flushes BAR writes under GSP-RM (r535_bar_flush reads its BAR2 flush page).
// Backend: rd, wr, vrd, vwr, fence, nowUs, relax (as the runners' backends).
template<typename B> struct NvWindowFlipper{
    static constexpr uint32_t kMaxBuffers=4;    // CPU fallback plus three Glass slots in static BAR1 mode
    static constexpr int8_t kFirstClient=kMaxBuffers;
    static constexpr int8_t kClientSlots=4;
    uint32_t nbuf=2;
    static constexpr uint32_t kWatchdogUs=250000;   // >> 3 frames at 60 Hz
    static constexpr uint32_t kRingBytes=kPushBytes;
    B* b=nullptr;
    uint32_t chid=0,window=0,head=0,handle=kHandleIsoPitch;
    uint64_t ring=0;uint32_t put=0;
    Surface surf[kMaxBuffers]{};
    ClientSurface client[kClientSlots]{};
    bool clientStopped=false, clientUncertain=false;
    FlipState state=FlipState::Off;FlipFail fail=FlipFail::None;
    int8_t front=0,armed=-1,queued=-1;
    // LOADV makes the new slot the logical front. Retain the previous
    // scanout for one more LOADV before any producer can overwrite it.
    int8_t retired=-1;
    uint32_t retiredLoadv=0,lastLoadv=0;
    uint64_t policyMarker[kMaxBuffers]{},policyMaterial[kMaxBuffers]{};
    uint64_t policyRoute=1;
    uint64_t replacementTag[kMaxBuffers]{}, confirmedReplacement=0;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    PairingCleanRaster pairingClean[kMaxBuffers]{}, pairingOpaque[kMaxBuffers]{};
    RtxNeutralFrame neutralFrame[kMaxBuffers]{};
#endif
    uint64_t armedAtUs=0;uint32_t armedTarget=0,armedIso=0;
    FlipStats st{};
    uint32_t interval=0;     // MIN_PRESENT_INTERVAL (0 = GOP value; 1 waits on MPI, see design §7)
    bool paced=true;         // at most one completed flip per scanned frame
    bool ackAllEvt=false;    // experiment: also W1C LOADV / LAST_DATA (bits 0-1) when polling
    uint32_t lastVline=0;uint64_t latchFrame=~0ull;
    uint32_t vtotal=0,vblankEnd=0,vblankStart=0;     // from the head's ARM raster (Init)
    uint32_t frameUs=16667;                          // htotal*vtotal/pclk from ARM (Init), else 60 Hz
    // probe: per-flip raw samples for the latch question (driver `probe`).
    struct Sample{uint32_t armLine,doneLine,latUs,evtAfter;};
    static constexpr uint32_t kProbeMax=32;Sample probe[kProbeMax]{};uint32_t probeCount=0,probeWant=0;
    // Flip log (int30o frame stamps): one record per completed flip, written where the
    // completion is detected. tag[buf] is the producer's frame identity for a slot (Glass:
    // its regional serial), set by the presenter before Present(buf); readers copy records
    // newer than their cursor (flipLogN counts every record ever written, wraps at 2^64).
    struct FlipRecord{uint64_t completeUs,armUs,tag;uint32_t line,completes;int8_t buf;};
    static constexpr uint32_t kFlipLog=256;
    FlipRecord flipLog[kFlipLog]{};uint64_t flipLogN=0,flipRasterUs=0;uint64_t tag[kMaxBuffers]{};
    bool sampleVblankPhase=false;
    uint32_t (*armObservationMode)() = nullptr;
    NvArmObservation armObservation{};

    void SetThird(const Surface& c){surf[2]=c;nbuf=3;}
    void SetFourth(const Surface& d){surf[3]=d;nbuf=4;}
    void Init(B* backend,uint32_t window_,uint32_t head_,uint64_t ringVram,uint32_t putBytes,const Surface& a,const Surface& bb,int8_t frontBuf){
        b=backend;window=window_;chid=ChidWndw(window_);head=head_;ring=ringVram;put=putBytes;
        surf[0]=a;surf[1]=bb;surf[2]=surf[3]=Surface{};nbuf=2;front=frontBuf;armed=queued=retired=-1;state=FlipState::Idle;fail=FlipFail::None;st=FlipStats{};
        InvalidatePolicyRoute();
        for (auto& surface : client) surface = {};
        for (auto& marker : replacementTag) marker=0;
        confirmedReplacement=0;
        clientStopped=false;
        armObservation.generation=0;
        kickLoadv=armLoadv=0;armLoadvSure=false;loadvLive=true;
        lastVline=0;latchFrame=~0ull;probeCount=probeWant=0;flipRasterUs=0;
        vtotal=b->rd(RegArm(kChidCore,0x2064+head_*0x400))>>16;
        vblankEnd=b->rd(RegArm(kChidCore,0x206c+head_*0x400))>>16;vblankStart=b->rd(RegArm(kChidCore,0x2070+head_*0x400))>>16;
        const uint32_t htotal=b->rd(RegArm(kChidCore,0x2064+head_*0x400))&0xffff,pclk=b->rd(RegArm(kChidCore,0x200c+head_*0x400))&0x7fffffff;
        frameUs=16667;
        if(htotal&&vtotal&&pclk>=25000000u){const uint64_t us=uint64_t(htotal)*vtotal*1000000ull/pclk;if(us>=4000&&us<=50000)frameUs=uint32_t(us);}}
    // Microseconds from scanline `v` until the frame wraps. The LOADV that puts an armed
    // flip on screen lands at the end of the vertical blank (live a27588f7: done_line
    // 2219-2221 of vtotal 2222), so this is the time until the armed frame shows.
    uint32_t UsToWrap(uint32_t v)const{
        if(!vtotal||v>=vtotal)return 0;
        return uint32_t(uint64_t(vtotal-v)*frameUs/vtotal);}
    bool InBlank(uint32_t v)const{return vblankStart>vblankEnd?(v<vblankEnd||v>vblankStart):v>=surf[0].height;}
    // Whole milliseconds (1..frame) until the next vblank start from scanline `v`, at
    // `frameUs` per frame, plus 1 so the waiter wakes just after the LOADV.
    uint32_t MsToVblank(uint32_t v,uint32_t periodUs=16667)const{
        if(!vtotal||v>=vtotal)return 1;
        const uint32_t start=vblankStart&&vblankStart<vtotal?vblankStart:surf[0].height;
        const uint32_t lines=v<start?start-v:vtotal-v+start;
        const uint32_t ms=uint32_t(uint64_t(lines)*periodUs/vtotal/1000)+1;
        const uint32_t cap=periodUs/1000+1;
        return ms>cap?cap:ms;}
    bool Live()const{return state==FlipState::Idle||state==FlipState::Armed;}
    bool Allowed(uint32_t a)const{return a==RegPut(chid)||a==kRegBar1Flush||a==kRegL2FlushDirty||a==RegHeadTimingEvt(head);}
    void Fail(FlipFail f){if(state!=FlipState::Failed){fail=f;state=FlipState::Failed;}}
    void Wr(uint32_t a,uint32_t v){if(!Allowed(a)){Fail(FlipFail::Guard);return;}b->wr(a,v);}

    // Drop only the software mailbox entry. The armed/front/retired slots
    // retain their existing ownership until the hardware proves retirement.
    void DropQueuedPresent()
    {
        if (queued < 0) return;
        queued = -1;
        ++st.replaced;
    }

    // Vblank counter from the latched event bit (polled; the IRQ path comes later).
    void TickVblank(){
        const uint32_t e=b->rd(RegHeadTimingEvt(head));
        const uint32_t ack=e&(ackAllEvt?0x7u:kEvtVblank);
        if(e&kEvtVblank)++st.vblanks;
        if(ack)Wr(RegHeadTimingEvt(head),ack);
        const uint32_t v=b->rd(RegRgPos(head))&0xffff;
        if(v<lastVline)++st.frames;
        lastVline=v;
        if (IsClient(retired)) ReleaseRetired(b->rd(RegLoadvCounter(head)));
        // A paced present waiting for the next frame goes out now.
        if(state==FlipState::Idle&&queued>=0&&(!paced||st.frames!=latchFrame)){const int8_t q=queued;queued=-1;Arm(q);}
    }

    // Copy n words into the ring at PUT (JUMP 0 first if they do not fit), flush, kick.
    // Only called with nothing in flight (GET == PUT), so the JUMP is safe.
    bool Kick(const uint32_t* w,uint32_t n){
        const uint32_t bytes=n*4;
        if(bytes+8>kRingBytes){Fail(FlipFail::Bounds);return false;}
        if(put+bytes+4>kRingBytes){b->vwr(ring+put,PushJump(0));put=0;++st.wraps;}
        lastKickOff=put;lastKickN=n;
        if(w!=lastW)for(uint32_t i=0;i<n&&i<kWordsMax;++i)lastW[i]=w[i];
        for(uint32_t i=0;i<n;++i)b->vwr(ring+put+i*4,w[i]);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);b->fence();
        if(kickMode>=1&&n)(void)b->vrd(ring+put+(n-1)*4);   // non-posted read: the posted ring writes landed
        Wr(kRegBar1Flush,1);
        bool flushed=false;for(uint32_t t=0;t<20000;++t)if(!(b->rd(kRegBar1Flush)&0x2)){flushed=true;break;}
        if(!flushed){Fail(FlipFail::Flush);return false;}
        if(kickMode>=2){Wr(kRegL2FlushDirty,1);flushed=false;for(uint32_t t=0;t<20000;++t)if(!(b->rd(kRegL2FlushDirty)&0x3)){flushed=true;break;}
            if(!flushed){Fail(FlipFail::Flush);return false;}}
        // Only the existing cursor diagnostic requests a pre-PUT timestamp.
        // No clock read while off. No register reads added in either mode.
        if (armObservation.generation) armObservation.putUs = b->nowUs();
        put+=bytes;Wr(RegPut(chid),put);
        return state!=FlipState::Failed;
    }
    uint32_t armLine=0,kickLoadv=0,armLoadv=0;
    uint64_t lastPollUs=0,latchGraceUntilUs=0,latchGracePollGapUs=0;
    uint32_t latchGraces=0;
    bool armLoadvSure=false;
    uint32_t armLoadvUnsure=0;
    uint32_t lastKickOff=0,lastKickN=0;   // ring offset and word count of the last kick (failure diagnostics)
    uint8_t kickMode=1;
    // Stale-fetch recovery (27 Nov): the window fetched the kick (GET == PUT, idle, no exception)
    // but ARM kept the previous surface while LOADV moved on. The same words are kicked again
    // (at most kMaxRekicks per flip); rekicks/rekickOk count it.
    static constexpr uint32_t kMaxRekicks=3,kWordsMax=32;
    uint32_t lastW[kWordsMax]{};uint32_t rekicksThis=0,rekicks=0,rekickOk=0;bool rekicked=false;
    bool loadvLive=true;   // diagnostic only: loss of LOADV confirmation never frees a front slot
    uint32_t loadvStuck=0;
    bool FetchedIdle() const {
        return b->rd(RegGet(chid))==put &&
               (b->rd(RegChnStatus(chid))&(kWinMethodExecBusy|0xf00))==0x100;
    }
    bool PresentDrained() const {
        return state == FlipState::Idle && armed < 0 && queued < 0 && FetchedIdle();
    }
    // The RM retrain preserves the presentation window. If the window
    // fetched the armed update, training can restore LOADV without recycling
    // either buffer or pretending that the flip has retired.
    bool ReadyForLinkRestore() const {
        return PresentDrained() ||
            (state == FlipState::Armed && armed >= 0 && queued < 0 && ArmMatches());
    }
    // Preserve the short-circuit register order. Never read later fields
    // after a mismatch. Status packs METHOD_EXEC (bit 4) and UPD_STATE (3:0)
    // from the same read, with bit 5 marking a channel-status failure.
    uint8_t ArmMismatch() const {
        if (b->rd(RegGet(chid))!=put) return 1;
        if (b->rd(RegArm(chid,c57e::SET_OFFSET0))!=armedTarget) return 2;
        if (b->rd(RegArm(chid,c57e::SET_CONTEXT_DMA_ISO0))!=armedIso) return 3;
        const uint32_t status=b->rd(RegChnStatus(chid));
        if ((status&(kWinMethodExecBusy|0xf00))==0x100) return 0;
        return uint8_t(0x20 | ((status&kWinMethodExecBusy)?0x10:0) | ((status>>8)&0xf));
    }
    bool ArmMatches() const {return ArmMismatch()==0;}
    bool ArmWords(const uint32_t* w,uint32_t n,uint32_t iso,uint32_t offset){
        const uint32_t generation = armObservationMode ? armObservationMode() : 0;
        if (generation) armObservation = {0,generation,st.completes+1};
        else armObservation.generation = 0;
        kickLoadv=b->rd(RegLoadvCounter(head));
        if(!Kick(w,n))return false;
        armedIso=iso;armedTarget=offset;
        armLoadvSure=false;
        uint8_t miss=0;
        for(uint32_t i=0;i<64;++i){
            miss=ArmMismatch();
            if(!miss){
                armLoadv=b->rd(RegLoadvCounter(head));armLoadvSure=true;break;}
        }
        if(!armLoadvSure)++armLoadvUnsure;
        armLine=b->rd(RegRgPos(head))&0xffff;
        armedAtUs=b->nowUs();
        if (armObservation.generation) {
            armObservation.probeMiss=miss;
            armObservation.Probed(armedAtUs,armLoadvSure,armLoadv);
        }
        lastPollUs=armedAtUs;latchGraceUntilUs=0;
        state=FlipState::Armed;return true;}
    void Arm(int8_t buf){
        Push p;
        uint32_t iso=handle;
        uint64_t address;
        if (IsClient(buf)) {
            const auto& image=client[buf-kFirstClient];
            PushClientFlip(p,image,interval);
            iso=image.handle;
            address=image.surface.vram;
        } else {
            PushWindowFlip(p,surf[buf],handle,interval);
            address=surf[buf].vram;
        }
        PushWindowUpdate(p,window);
        rekicksThis=0;rekicked=false;
        if(ArmWords(p.words,p.count,iso,uint32_t(address>>8)))armed=buf;
    }
    static bool IsClient(int8_t buf) { return buf>=kFirstClient && buf<kFirstClient+kClientSlots; }
    uint64_t Address(int8_t buf) const {
        if (IsClient(buf)) return client[buf-kFirstClient].surface.vram;
        return buf>=0 && buf<int8_t(nbuf) ? surf[buf].vram : 0;
    }
    void ClientStopped(bool verified) {
        clientStopped=verified;
        clientUncertain|=!verified && (IsClient(front) || IsClient(armed) || IsClient(retired));
    }
    bool ScanoutOwns(int8_t buf) const {
        return buf>=0&&(buf==front||buf==armed||buf==retired);
    }
    void ClearPolicy(int8_t slot) {
        if(slot<0 || slot>=int8_t(kMaxBuffers))return;
        policyMarker[slot]=policyMaterial[slot]=0;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        pairingClean[slot]={};
        pairingOpaque[slot]={};
        neutralFrame[slot]={};
#endif
    }
    void InvalidatePolicyRoute() {
        ++policyRoute;
        for(int8_t slot=0;slot<int8_t(kMaxBuffers);++slot)ClearPolicy(slot);
    }
    bool PolicyOnFront(uint64_t revision,uint64_t material=1) const {
        const auto matches=[&](int8_t slot){
            return slot>=0 && slot<int8_t(nbuf) && policyMarker[slot]==revision &&
                   policyMaterial[slot]==material;
        };
        if(!revision || !material || !Live() || !matches(front))return false;
        // A conflicting ARM may already be scanned before the normal poll
        // promotes it to front. Matching ARM/older front are interchangeable.
        return armed<0 || matches(armed);
    }
    bool ClientOwned(int8_t buf) const {
        return IsClient(buf) && (ScanoutOwns(buf) || buf==queued);
    }
    bool HardwareArmed(int8_t buf) const {
        return buf>=0&&buf<int8_t(nbuf)&&
               b->rd(RegArm(chid,c57e::SET_CONTEXT_DMA_ISO0))==handle&&
               b->rd(RegArm(chid,c57e::SET_OFFSET0))==uint32_t(surf[buf].vram>>8);
    }
    void ReleaseRetired(uint32_t loadv) {
        const uint32_t delta=loadv-retiredLoadv;
        if(retired>=0&&delta&&delta<0x80000000u)retired=-1;
    }
    // Present buffer `buf` at the next vblank. 0 = armed now, 1 = queued (mailbox:
    // replaces an older queued frame), -1 = not live.
    int Present(int8_t buf,uint64_t mark=0,uint64_t material=1,uint64_t replacement=0){
        if(buf<0||buf>=int8_t(nbuf)||ScanoutOwns(buf)||!Live())return -1;
        policyMarker[buf]=mark;
        policyMaterial[buf]=mark?material:0;
        replacementTag[buf]=replacement;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
        pairingClean[buf]={};
        pairingOpaque[buf]={};
        neutralFrame[buf]={};
#endif
        return PresentReady(buf);
    }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    int PresentNeutral(int8_t buf,const RtxNeutralFrame& frame,uint64_t owner,bool connected) {
        if(!connected || !loadvLive || clientUncertain || !owner || frame.owner!=owner ||
           !frame.generation || !frame.display || !frame.source || frame.head!=head ||
           frame.route!=policyRoute)return -1;
        const int result=Present(buf);
        if(result>=0)neutralFrame[buf]=frame;
        return result;
    }
    // Why a neutral frame is or is not the latched scanout front (0: it is).
    // NeutralOnFront is exactly NeutralFrontState()==Ok; the codes are logged.
    enum NeutralFront : uint8_t {
        NeutralOk=0, NeutralDisconnected=1, NeutralNotLive=2, NeutralLoadvLost=3, NeutralUncertain=4,
        NeutralIdentity=5, NeutralNotLatched=6, NeutralFrontOther=7, NeutralNoFlipRecord=8,
        NeutralArmedOther=9, NeutralQueuedOther=10
    };
    uint8_t NeutralFrontState(const RtxNeutralFrame& frame,uint64_t owner,bool connected) const {
        const auto matches=[&](int8_t slot) {
            return slot>=0 && slot<int8_t(nbuf) && neutralFrame[slot]==frame;
        };
        if(!connected)return NeutralDisconnected;
        if(!Live())return NeutralNotLive;
        if(!loadvLive)return NeutralLoadvLost;
        if(clientUncertain)return NeutralUncertain;
        if(!owner || frame.owner!=owner || frame.head!=head || frame.route!=policyRoute)return NeutralIdentity;
        if(!matches(front))return matches(armed) || matches(queued) ? NeutralNotLatched : NeutralFrontOther;
        if(!flipLogN || flipLog[(flipLogN-1)%kFlipLog].buf!=front)return NeutralNoFlipRecord;
        if(armed>=0 && !matches(armed))return NeutralArmedOther;
        if(queued>=0 && !matches(queued))return NeutralQueuedOther;
        return NeutralOk;
    }
    bool NeutralOnFront(const RtxNeutralFrame& frame,uint64_t owner,bool connected) const {
        return NeutralFrontState(frame,owner,connected)==NeutralOk;
    }
    int PresentPairingRaster(int8_t buf,const PairingCleanRaster& frame,uint64_t currentOwner,bool opaque) {
        if (!frame.owner || frame.owner!=currentOwner || !frame.generation || !frame.scene ||
            frame.head!=head || frame.route!=policyRoute || !loadvLive || clientUncertain) return -1;
        const int result=Present(buf);
        if (result>=0)(opaque?pairingOpaque:pairingClean)[buf]=frame;
        return result;
    }
    int PresentPairingClean(int8_t buf,const PairingCleanRaster& frame,uint64_t currentOwner,
                            const RtxNeutralFrame* neutral=nullptr) {
        if(neutral && (!neutral->generation || !neutral->source || !neutral->display ||
           neutral->cleanupEpoch!=frame.generation || neutral->owner!=frame.owner ||
           neutral->route!=frame.route || neutral->head!=frame.head))return -1;
        const int result=PresentPairingRaster(buf,frame,currentOwner,false);
        if(result>=0 && neutral)neutralFrame[buf]=*neutral;
        return result;
    }
    bool PairingOnFront(const PairingCleanRaster& frame,uint64_t currentOwner,bool connected,bool opaque) const {
        const auto& marks=opaque?pairingOpaque:pairingClean;
        const auto matches=[&](int8_t slot) {
            return slot>=0 && slot<int8_t(nbuf) && marks[slot]==frame;
        };
        return connected && Live() && loadvLive && !clientUncertain && frame.owner &&
            frame.owner==currentOwner && frame.generation && frame.scene &&
            frame.head==head && frame.route==policyRoute && matches(front) && flipLogN &&
            flipLog[(flipLogN-1)%kFlipLog].buf==front && (armed<0 || matches(armed));
    }
    bool PairingRetired(const PairingCleanRaster& clean,uint64_t currentOwner,bool connected) {
        const auto matches=[&](int8_t slot) {
            return slot>=0 && slot<int8_t(nbuf) && pairingClean[slot]==clean;
        };
        if(!PairingOnFront(clean,currentOwner,connected,false))return false;
        // The latest observed LOADV promoted precisely this front. The prior
        // front remains held until one more LOADV, even after promotion.
        if (retired>=0) ReleaseRetired(b->rd(RegLoadvCounter(head)));
        return (queued<0 || matches(queued)) &&
               (retired<0 || matches(retired));
    }
#endif
    int PresentClient(int8_t buf,const ClientSurface& image){
        if(!Live()||clientUncertain||!IsClient(buf)||ClientOwned(buf)||!image.handle)return -1;
        client[buf-kFirstClient]=image;
        return PresentReady(buf);
    }
    int PresentReady(int8_t buf){
        if(!Live())return -1;
        if(state==FlipState::Idle){++st.presents;
            if(queued>=0){queued=-1;++st.replaced;}
            // With LOADV completion an armed flip shows at the next vblank anyway, so only
            // the scanline fallback needs the one-per-frame gate.
            if(paced&&!loadvLive&&st.frames==latchFrame){queued=buf;++st.paced;return 1;}
            Arm(buf);return state==FlipState::Armed?0:-1;}
        if(state==FlipState::Armed){++st.presents;if(queued>=0)++st.replaced;queued=buf;return 1;}
        return -1;
    }
    bool Armed()const{return true;}
    bool Complete(){
        const uint8_t miss=ArmMismatch();
        if (miss) {
            if (armObservation.generation) armObservation.pollMiss=miss;
            armLoadvSure=false;return false;
        }
        const uint32_t loadv=b->rd(RegLoadvCounter(head));
        ReleaseRetired(loadv);
        if(!armLoadvSure){
            // LOADVs before the channel took UPDATE belong to the previous
            // frame. Start counting only after the full armed state matches.
            armLoadv=loadv;armLoadvSure=true;return false;
        }
        const uint32_t delta=loadv-armLoadv;
        if(!delta||delta>=0x80000000u)return false;
        lastLoadv=loadv;loadvLive=true;return true;}
    // Non-blocking; call every compositor loop / driver tick.
    FlipState Poll(bool linkPaused=false){
        if(state!=FlipState::Armed)return state;
        if(b->rd(kRegExcWin)&(1u<<window)){Fail(FlipFail::Exception);return state;}
        const uint64_t now=b->nowUs();
        const uint64_t pollGap=now-lastPollUs;
        lastPollUs=now;
        const bool hadArmMatch=armLoadvSure;
        if(Complete()){
            const uint64_t rasterStart=sampleVblankPhase?b->nowUs():0;
            const uint32_t line=b->rd(RegRgPos(head))&0xffff;     // first, closest to the detection
            if(sampleVblankPhase){
                // Discard delayed samples rather than using scheduler or slow MMIO stalls as phase.
                const uint64_t rasterSpan=b->nowUs()-rasterStart;
                flipRasterUs=rasterSpan<=250?rasterStart+rasterSpan/2:0;
            }
            const uint32_t evt=b->rd(RegHeadTimingEvt(head));
            const uint32_t lat=uint32_t(now-armedAtUs);st.lastLatUs=lat;if(lat>st.maxLatUs)st.maxLatUs=lat;++st.completes;st.latSumUs+=lat;
            ++st.latHist[lat<100?0:lat<1000?1:lat<4000?2:lat<8000?3:lat<12000?4:lat<17000?5:6];
            if(vtotal)++st.lineHist[(uint64_t(line)*8/vtotal)>7?7:(uint64_t(line)*8/vtotal)];
            if(probeCount<probeWant&&probeCount<kProbeMax)probe[probeCount++]=Sample{armLine,line,lat,evt};
            if(rekicked){++rekickOk;rekicked=false;}
            if(armed>=0){
                retired=front;
                retiredLoadv=lastLoadv;
                front=armed;
                if (!IsClient(front) && replacementTag[front]) confirmedReplacement=replacementTag[front];
            }
            {FlipRecord& r=flipLog[flipLogN%kFlipLog];
             r=FlipRecord{now,armedAtUs,front>=0&&front<int8_t(kMaxBuffers)?tag[front]:0,line,st.completes,front};++flipLogN;}
            armed=-1;state=FlipState::Idle;
            if (armObservation.generation)
                armObservation.Polled(now,armLoadvSure,armLoadv,true,pollGap);
            st.lastLatchLine=line;
            if(InBlank(line))++st.latchBlank;else ++st.latchActive;
            latchFrame=st.frames;
            if(queued>=0&&(!paced||loadvLive)){const int8_t q=queued;queued=-1;Arm(q);} // newest frame -> next vblank
            return state;}
        if (armObservation.generation)
            armObservation.Polled(now,armLoadvSure,armLoadv,false,pollGap);
        // A paused link may be the reason LOADV stopped. Preserve ARM
        // ownership so that a real LOADV can finish the update after relink.
        if(linkPaused)return state;
        // Stale fetch: fetched and idle, ARM still not the submission, >= 2 LOADVs since the kick.
        if(rekicksThis<kMaxRekicks&&lastKickN&&lastKickN<=kWordsMax&&now-armedAtUs>2*uint64_t(frameUs)&&
           b->rd(RegLoadvCounter(head))-kickLoadv>=2&&b->rd(RegGet(chid))==put&&
           (b->rd(RegChnStatus(chid))&(kWinMethodExecBusy|0xf00))==0x100&&b->rd(RegArm(chid,c57e::SET_OFFSET0))!=armedTarget){
            ++rekicksThis;++rekicks;rekicked=true;
            const uint32_t n=lastKickN;
            if(!ArmWords(lastW,n,armedIso,armedTarget))return state;
            return state;
        }
        if(now-armedAtUs>kWatchdogUs){
            // Under load, the first matching ARM sample can arrive after the
            // submission watchdog has elapsed. A late poll with an unchanged
            // counter likewise has no fresh evidence that LOADV is stuck.
            // Give a matching update one bounded observation window per kick.
            // Complete still requires a real subsequent LOADV to retire it.
            const uint64_t observeUs=2*uint64_t(frameUs);
            if(!latchGraceUntilUs&&armLoadvSure&&(!hadArmMatch||pollGap>=observeUs)){
                latchGraceUntilUs=now+observeUs;
                latchGracePollGapUs=pollGap;
                ++latchGraces;
            }
            if(latchGraceUntilUs&&armLoadvSure&&now<latchGraceUntilUs)return state;
            if(armLoadvSure){loadvLive=false;++loadvStuck;}
            Fail(FlipFail::Timeout);
        }
        return state;
    }
    // Back buffer for the compositor: the one neither on screen nor armed.
    // Mailbox: a buffer neither on screen nor armed nor queued; with all taken, the queued
    // (not yet kicked) one is reclaimed for the newer frame.
    int8_t Back(int8_t excluded=-1,bool limitExtra=false){
        if(!Live())return -1;
        if(retired>=0)ReleaseRetired(b->rd(RegLoadvCounter(head)));
        // An admitted extra-slot trial can stop writing the extra
        // surface. Keep any pre-existing queued flip until normal Poll.
        if(limitExtra && queued>=0)return -1;
        const int8_t end=limitExtra && nbuf==4 ? 3 : int8_t(nbuf);
        for(int8_t i=0;i<end;++i)
            if(!ScanoutOwns(i)&&i!=queued&&i!=excluded)return i;
        if(queued>=0&&queued<end&&queued!=excluded&&!ScanoutOwns(queued)){
            const int8_t q=queued;queued=-1;++st.replaced;return q;
        }
        return -1;}
    // Synchronous submission for teardown (restore / hide): waits for anything in
    // flight, kicks the words, waits until ARM shows (iso, offset). Bounded.
    bool SubmitWait(const uint32_t* w,uint32_t n,uint32_t iso,uint32_t offset,uint32_t timeoutUs){
        InvalidatePolicyRoute();
        const uint64_t t0=b->nowUs();
        while(state==FlipState::Armed&&b->nowUs()-t0<timeoutUs){(void)Poll();b->relax();}
        if(state!=FlipState::Idle)return false;
        queued=-1;
        if(!ArmWords(w,n,iso,offset))return false;
        while(state==FlipState::Armed&&b->nowUs()-t0<timeoutUs){(void)Poll();b->relax();}
        armed=-1;
        return state==FlipState::Idle;
    }
};
// Buffer-age repair (D2/D3). Each buffer accumulates the damage of every frame presented
// since it was last written (merged rects; an overflow widens to their bounds, never
// loses damage), so rendering into it copies exactly what it lacks plus this frame's
// damage. A never-written buffer (B and the third at bring-up) or `full` damage gets the
// whole area. The D2 version kept the last 4 frames only: the third buffer, used only
// when a flip was still armed at present time, was nearly always older than that and
// got a full 4K copy (22 ms over the gen1 x8 link: 2-3 missed frames, live de398730).
struct AgeRepair{
    static constexpr uint32_t kBufs=4;
    brook::DamageRects missing[kBufs]{};
    void Reset(){InvalidateAll();missing[0]={};} // buffer 0 (A) holds the last GOP frame
    void InvalidateAll(){for(auto& m:missing){m={};m.full=true;}}
    void Stale(int8_t bb){if(bb>=0&&bb<int8_t(kBufs)){missing[bb]=brook::DamageRects{};missing[bb].full=true;}}
    template<typename F> uint32_t Apply(int8_t bb,const brook::DamageRects& d,uint32_t w,uint32_t h,F copy){
        if(bb<0||bb>=int8_t(kBufs))return 0;
        brook::DamageRects& m=missing[bb];
        uint32_t n=0;
        if(m.full||d.full){copy(brook::DamageRect{0,0,int32_t(w),int32_t(h)});n=1;}
        else{for(uint32_t i=0;i<d.count;++i)m.Add(d.rects[i]);
             for(uint32_t i=0;i<m.count;++i){copy(m.rects[i]);++n;}}
        m=brook::DamageRects{};
        for(int8_t i=0;i<int8_t(kBufs);++i){
            if(i==bb||missing[i].full)continue;
            if(d.full){missing[i]=brook::DamageRects{};missing[i].full=true;continue;}
            for(uint32_t k=0;k<d.count;++k)missing[i].Add(d.rects[k]);
        }
        return n;
    }
};
// D3 frame cost: the compositor's damage is conservative (a cursor or taskbar redrawn
// with the same pixels, a whole window for every client commit, both windows of a
// move). Before anything crosses the GPU's gen1 x8 link, each damaged rect is compared
// with a RAM shadow of what the head shows; only the bounding box of pixels that really
// changed is copied (and stored into the shadow). No change on a head: no flip at all.
// Returns the pixels compared.
// 4 pixels equal (two 64-bit loads each side; the kernel has no memcmp).
inline bool Same4(const uint32_t* a,const uint32_t* b){
    uint64_t a0,a1,b0,b1;__builtin_memcpy(&a0,a,8);__builtin_memcpy(&a1,a+2,8);__builtin_memcpy(&b0,b,8);__builtin_memcpy(&b1,b+2,8);
    return ((a0^b0)|(a1^b1))==0;}
inline uint64_t ShadowDiff(const uint32_t* src,uint32_t srcStride,uint32_t* shadow,uint32_t shadowStride,
                           uint32_t width,uint32_t height,const brook::DamageRect& rIn,brook::DamageRects& out){
    const int32_t x0=rIn.x0<0?0:rIn.x0,y0=rIn.y0<0?0:rIn.y0;
    const int32_t x1=rIn.x1>int32_t(width)?int32_t(width):rIn.x1,y1=rIn.y1>int32_t(height)?int32_t(height):rIn.y1;
    if(x1<=x0||y1<=y0)return 0;
    int32_t bx0=x1,bx1=x0,by0=y1,by1=y0;
    const uint32_t n=uint32_t(x1-x0);
    for(int32_t y=y0;y<y1;++y){
        const uint32_t* a=src+uint64_t(y)*srcStride+x0;uint32_t* b=shadow+uint64_t(y)*shadowStride+x0;
        uint32_t i=0;
        while(i+4<=n&&Same4(a+i,b+i))i+=4;
        while(i<n&&a[i]==b[i])++i;
        if(i==n)continue;
        uint32_t j=n;
        while(j>=i+4&&Same4(a+j-4,b+j-4))j-=4;
        while(j>i&&a[j-1]==b[j-1])--j;
        __builtin_memcpy(b+i,a+i,uint64_t(j-i)*4);
        if(int32_t(x0+i)<bx0)bx0=x0+int32_t(i);
        if(int32_t(x0+j)>bx1)bx1=x0+int32_t(j);
        if(y<by0)by0=y;
        by1=y+1;
    }
    if(bx0<bx1&&by0<by1)out.Add({bx0,by0,bx1,by1});
    return uint64_t(n)*uint32_t(y1-y0);
}
} // namespace brook::nvdisp
