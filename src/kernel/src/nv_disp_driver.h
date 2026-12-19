#pragma once
// RTX 2080 resident display driver (D1; design: notes rtx2080-dual-monitor-design.md §3).
// Output 0 = head 0 / window 0 (the GOP head), output 1 = head 1 / window 2 (conn2).
//
// Bring-up and teardown reuse the hardware-proven, host-tested step-3 Runner and
// step-4 HeadRunner plans in quiet mode (only failures are emitted). Presents use
// NvWindowFlipper (nv_disp_flipper.h), with no Plan executor or JSON on the hot path.
// Both outputs share one instmem image (Config bindCore/extraWindowChid make the step-3
// image byte-identical to the head plan's), and each teardown keeps instmem valid while
// the other output is live.
//
// Safety, as in the runners: preflight before every bring-up, the head-1 MMIO allow-list,
// abort/quiesce lists, the instmem guard. Added here: a head-0 invariant check while
// live, and every failure ends with head 0 back on the GOP surface ("DAVE"), so the
// GOP software path keeps working.
#include "nv_disp_runner.h"
#include "nv_disp_head_runner.h"
#include "nv_disp_flipper.h"
#include <string.h>

namespace brook::nvdisp {

enum class OutState:uint8_t{Off,Live,Failed};
constexpr uint32_t kDriverOutputs=2;
constexpr uint32_t kDriverWindow[kDriverOutputs]={0,2};
constexpr uint32_t kDriverStatusRows=1+2*kDriverOutputs;

enum class DriverStatusRequest { Other, Cached, Live, Invalid };
inline DriverStatusRequest ParseDriverStatusRequest(const char* text){
    if(strncmp(text,"driver",6) || text[6]!=' ')return DriverStatusRequest::Other;
    const char* arg=text+6;while(*arg==' ')++arg;
    if(strncmp(arg,"status",6) || (arg[6] && arg[6]!=' '))return DriverStatusRequest::Other;
    arg+=6;while(*arg==' ')++arg;
    if(!*arg)return DriverStatusRequest::Cached;
    if(strncmp(arg,"live",4))return DriverStatusRequest::Invalid;
    arg+=4;while(*arg==' ')++arg;
    return *arg?DriverStatusRequest::Invalid:DriverStatusRequest::Live;
}
constexpr uint32_t kFillD=0xffe07010,kFillDMarker=0xff000000;

template<typename B> struct NvDisplayDriver{
    B* b=nullptr;Runner<B>* r0=nullptr;HeadRunner<B>* r1=nullptr;
    NvWindowFlipper<B> f[kDriverOutputs]{};
    OutState out[kDriverOutputs]{};
    uint32_t ups[kDriverOutputs]{},downs[kDriverOutputs]{},failures[kDriverOutputs]{};
    uint64_t lastCheckUs=0;uint32_t invariantFails=0;
    bool out0External=false;   // the compositor presents on output 0 (D2): no bridge flips/bench there
    bool out1External=false;   // ... and on output 1 (D3)
    bool External(uint32_t o)const{return o==0?out0External:out1External;}

    struct Line{char t[320];uint32_t n=0;
        void raw(const char* x){while(*x&&n+2<sizeof(t))t[n++]=*x++;t[n]=0;}
        void s(const char* x){while(*x&&n+2<sizeof(t)){char ch=*x++;t[n++]=ch=='"'||ch=='\\'?'\'':ch;}t[n]=0;}
        void hex(uint64_t v){char d[17];int k=0;do{d[k++]="0123456789abcdef"[v&15];v>>=4;}while(v&&k<16);while(k)t[n<sizeof(t)-2?n++:n]=d[--k];t[n]=0;}
        void dec(uint64_t v){char d[21];int k=0;do{d[k++]=char('0'+v%10);v/=10;}while(v);while(k)t[n<sizeof(t)-2?n++:n]=d[--k];t[n]=0;}
    };
    void Msg(const char* kind,const char* text){Line l;l.raw("{\"nv_driver\":\"");l.s(kind);l.raw("\",\"msg\":\"");l.s(text);l.raw("\"}\n");b->emit(l.t);}
    bool Live(uint32_t o)const{return o<kDriverOutputs&&out[o]==OutState::Live;}
    bool AnyLive()const{return Live(0)||Live(1);}

    // Shared-instmem configuration for both plans (identical images).
    void ShareConfig(){
        r0->base.bindCore=true;r0->base.extraWindowChid=ChidWndw(kDriverWindow[1]);r0->base.allowSharedInstmem=true;
        r1->cfg.base.allowSharedInstmem=true;r1->cfg.base.bindCore=true;r1->cfg.window=kDriverWindow[1];
    }
    // Head 0's third buffer (desktop triple buffering): after head 1's C/D, i.e. A + 4 slots
    // (0x8800000 for 4K); refused when it would reach the instmem region.
    Surface HeadZeroThird()const{const Surface& a=r0->cfg.surf[0];const uint64_t bytes=uint64_t(a.pitch)*a.height,two=2ull<<20;
        Surface t=a;t.vram=a.vram+4*((bytes+two-1)&~(two-1));if(t.vram+bytes>r0->cfg.instVram)t.vram=0;return t;}
    // Head 1's third buffer: the slot after head 0's third (A + 5 slots, 0xaa00000 for 4K),
    // with head 1's surface geometry; refused when it would reach the instmem region.
    Surface HeadOneThird(const Surface& c)const{const Surface& a=r0->cfg.surf[0];const uint64_t bytes=uint64_t(c.pitch)*c.height,two=2ull<<20;
        const uint64_t slot=(uint64_t(a.pitch)*a.height+two-1)&~(two-1);
        Surface t=c;t.vram=a.vram+5*slot;if(((bytes+two-1)&~(two-1))>slot||t.vram+bytes>r0->cfg.instVram)t.vram=0;return t;}
    static Surface Second(const Surface& s){const uint64_t bytes=uint64_t(s.pitch)*s.height,two=2ull<<20;
        Surface t=s;t.vram=s.vram+((bytes+two-1)&~(two-1));return t;}

    // ---- output 0: step 3 stage A up to the restore phase, then the flipper owns window 0
    bool Up0(){
        if(Live(0))return true;
        ShareConfig();r0->quiet=true;r0->externalRing=false;
        if(!r0->Preflight()){Msg("up0","preflight refused (state not as the GOP or a head-1 run left it)");out[0]=OutState::Failed;return false;}
        if(!r0->Build(Stage::A,0,0,false)){out[0]=OutState::Failed;return false;}
        const uint32_t stop=r0->plan.phaseBegin[uint32_t(Phase::Restore)];
        r0->Start(Stage::A,0,0,false,stop);
        if(!(r0->st.paused&&r0->st.cursor==stop&&r0->st.firstFlipOk)){
            Msg("up0","bring-up failed (the runner aborted to the GOP state)");out[0]=OutState::Failed;++failures[0];return false;}
        r0->externalRing=true;
        f[0].Init(b,kDriverWindow[0],0,r0->cfg.wndwPushVram,r0->pushes.end[0],r0->cfg.surf[0],r0->cfg.surf[1],0);
        out[0]=OutState::Live;++ups[0];Msg("up0","head 0 flips live (window 0, buffers A=GOP surface, B)");return true;
    }
    // The GOP's window state (BuildRestore: notifier off, present control, "DAVE"), then
    // the runner's teardown phase (fini, pushbuffer restore, instmem guard).
    bool RestoreHead0(){
        Push ring;Ring rr;(void)BuildRestore(ring,rr,r0->cfg);
        if(f[0].state==FlipState::Failed){f[0].state=FlipState::Idle;f[0].armed=-1;} // best effort: try anyway
        return f[0].SubmitWait(ring.words,rr.put/4,RestoreHandle(r0->cfg),uint32_t(r0->cfg.surf[0].vram>>8),1000000);
    }
    bool Down0(){
        if(out[0]==OutState::Off)return true;
        if(out[0]==OutState::Failed&&!r0->st.live&&!r0->st.paused){out[0]=OutState::Off;return true;}
        // A failed arm may already have reached the device. Remember it
        // before the best-effort restore discards the software arm index.
        const bool clientArmed=f[0].IsClient(f[0].armed);
        const bool restored=RestoreHead0();
        f[0].state=FlipState::Off;
        if(restored&&r0->st.paused){
            r0->st.cursor=r0->plan.phaseBegin[uint32_t(Phase::Teardown)];r0->Continue();
        }
        if(r0->st.live||r0->st.paused)r0->Abort(false); // teardown failed or restore failed: abort list
        const bool clean=restored&&!r0->st.live;
        if (!clean && clientArmed) f[0].clientUncertain=true;
        f[0].ClientStopped(clean);
        out[0]=OutState::Off;++downs[0];
        Msg("down0",clean?"head 0 back on the GOP surface; window 0 restored":"head 0 abort list ran (restore did not land; instmem kept valid if referenced)");
        return clean;
    }

    // ---- output 1: head-1 enable + window 2 attach, then the flipper owns window 2
    // blank (the desktop's head 1): C and D are black before the window shows C or
    // anything flips to D, so the monitor never scans out the test patterns or
    // uninitialised VRAM. Without it (`driver up 1`) they keep the visible patterns.
    bool Up1(bool blank=false){
        if(Live(1))return true;
        ShareConfig();r1->quiet=true;r1->coexist=true;r1->winExternal=false;
        r1->win.fill=blank?kHeadBlank:kHeadFill;r1->win.marker=blank?kHeadBlank:kHeadMarker;
        r1->win.markerLines=blank?0:kHeadMarkerLines;
        r1->Preflight();
        if(!r1->st.preflightOk){Msg("up1","head1 preflight refused");out[1]=OutState::Failed;return false;}
        r1->Enable(true,~0u,false,0);
        if(!r1->st.enabled){Msg("up1","head 1 enable failed (head abort ran)");out[1]=OutState::Failed;++failures[1];return false;}
        r1->Show();
        if(!r1->st.windowLive){Msg("up1","window 2 attach failed; disabling head 1");r1->Disable();out[1]=OutState::Failed;++failures[1];return false;}
        r1->winExternal=true;
        const Surface c=r1->win.surf,dd=Second(c);
        // D gets a different pattern from C (orange, black bar) so head-1 flips are visible.
        b->fill(dd.vram,uint32_t(uint64_t(dd.pitch)*dd.height),dd.pitch,blank?kHeadBlank:kFillD,
                blank?kHeadBlank:kFillDMarker,blank?0:kHeadMarkerLines);
        f[1].Init(b,kDriverWindow[1],1,r1->win.pushVram,r1->win.showEnd,c,dd,0);
        out[1]=OutState::Live;++ups[1];Msg("up1","head 1 flips live (window 2, buffers C, D)");return true;
    }
    bool Down1(){
        if(out[1]==OutState::Off)return true;
        if(out[1]==OutState::Failed&&!r1->st.live&&!r1->st.paused){out[1]=OutState::Off;return true;}
        const bool clientArmed=f[1].IsClient(f[1].armed);
        bool hidden=false;
        if(r1->st.windowLive){
            Push p;p.Mthd(c57e::SET_PRESENT_CONTROL,0u);p.Mthd(c57e::SET_CONTEXT_DMA_ISO0,0u);PushWindowUpdate(p,kDriverWindow[1]);
            if(f[1].state==FlipState::Failed){f[1].state=FlipState::Idle;f[1].armed=-1;}
            // Drop a queued frame and let an armed one land first: SubmitWait would otherwise
            // arm the queued frame while waiting, and the hide below would wait for the old
            // ARM offset forever (live aabe56ba: timeout, then the head-1 abort list).
            f[1].queued=-1;
            {const uint64_t t0=b->nowUs();while(f[1].state==FlipState::Armed&&b->nowUs()-t0<500000){(void)f[1].Poll();b->relax();}}
            const uint32_t off=b->rd(RegArm(ChidWndw(kDriverWindow[1]),c57e::SET_OFFSET0));
            hidden=f[1].SubmitWait(p.words,p.count,0,off,1000000)&&r1->WindowFini();
        }else hidden=true;
        if (!hidden && clientArmed) f[1].clientUncertain=true;
        f[1].ClientStopped(hidden);
        f[1].state=FlipState::Off;
        if(hidden&&r1->st.enabled)r1->Disable();
        if(r1->st.live||r1->st.paused)r1->Abort(false);  // window abort (no kick: winExternal) + head abort
        out[1]=OutState::Off;++downs[1];
        Msg("down1",hidden?"window 2 off, head 1 disabled":"head 1 abort list ran");
        return hidden;
    }

    // ---- presentation
    int Present(uint32_t o,int8_t buf){return Live(o)?f[o].Present(buf):-1;}
    int8_t Back(uint32_t o){return Live(o)?f[o].Back():-1;}
    // Non-blocking tick: vblank count, flip completion, failure handling, invariants.
    void Tick(uint32_t pausedHeads=0){
        for(uint32_t o=0;o<kDriverOutputs;++o){
            if(!Live(o))continue;
            const bool paused=pausedHeads&(1u<<o);
            if(paused)f[o].DropQueuedPresent();
            else f[o].TickVblank();
            const auto retire = f[o].armed >= 0 ? onRetire : nullptr;
            const uint64_t before = retire ? f[o].flipLogN : 0;
            if(f[o].Poll(paused)==FlipState::Failed)OnFailure(o);
            else if(retire && f[o].flipLogN!=before)retire(o,f[o].flipLogN);
            if(f[o].latchGraces!=loggedLatchGraces[o]&&loggedLatchGraces[o]<4){
                loggedLatchGraces[o]=f[o].latchGraces;
                Line l;l.raw("{\"nv_driver\":\"flip-latch-grace\",\"output\":");l.dec(o);
                l.raw(",\"n\":");l.dec(f[o].latchGraces);
                l.raw(",\"poll_gap_us\":");l.dec(f[o].latchGracePollGapUs);
                l.raw("}\n");b->emit(l.t);
            }
            if(f[o].rekicks!=loggedRekicks[o]&&loggedRekicks[o]<64){loggedRekicks[o]=f[o].rekicks;
                Line l;l.raw("{\"nv_driver\":\"flip-rekick\",\"output\":");l.dec(o);l.raw(",\"n\":");l.dec(f[o].rekicks);
                l.raw(",\"ok\":");l.dec(f[o].rekickOk);l.raw(",\"kick\":\"");l.hex(f[o].lastKickOff);l.raw("\",\"want\":\"");l.hex(f[o].armedTarget);
                l.raw("\",\"mode\":");l.dec(f[o].kickMode);l.raw("}\n");b->emit(l.t);}
        }
        const uint64_t now=b->nowUs();
        if(!(pausedHeads&1u)&&Live(0)&&now-lastCheckUs>1000000){lastCheckUs=now;if(!Head0Intact()){++invariantFails;
            Msg("WARNING","head-0 invariant changed (raster/pclk/SOR1/window-0 owner): taking all outputs down");Quiesce();}}
    }
    bool Head0Intact(){
        const auto& g=r0->base.gop;
        return b->rd(RegArm(kChidCore,c57d::HeadRasterSize(0)))==g.headRaster&&b->rd(RegArm(kChidCore,c57d::HeadPixelClock(0)))==g.headPclk&&
               b->rd(RegArm(kChidCore,c57d::SorSetControl(g.sor)))==g.sorCtl&&(b->rd(RegArm(kChidCore,c57d::WindowSetControl(0)))&0xf)==0;}
    // Failure diagnostics hook (live: nv_disp_live.cpp NvDispSnapLocked, BAR1 vs PRAMIN ring check).
    void (*onFailDiag)(uint32_t o)=nullptr;
    void (*onRetire)(uint32_t o,uint64_t flip)=nullptr;
    // Three lines: the kernel log keeps 160 characters of a line (27 Nov records ended at arm_notifier).
    void Rekicks(){for(uint32_t o=0;o<kDriverOutputs;++o){Line l;l.raw("{\"nv_driver\":\"rekicks\",\"output\":");l.dec(o);
        l.raw(",\"kickmode\":");l.dec(f[o].kickMode);l.raw(",\"rekicks\":");l.dec(f[o].rekicks);l.raw(",\"ok\":");l.dec(f[o].rekickOk);
        l.raw(",\"comp\":");l.dec(f[o].st.completes);l.raw("}\n");b->emit(l.t);}}
    uint32_t loggedRekicks[kDriverOutputs]{};
    uint32_t loggedLatchGraces[kDriverOutputs]{};
    void OnFailure(uint32_t o){
        ++failures[o];
        const uint32_t ch=ChidWndw(kDriverWindow[o]);
        {Line l;l.raw("{\"nv_driver\":\"flip-failed\",\"output\":");l.dec(o);l.raw(",\"code\":");l.dec(uint32_t(f[o].fail));
        l.raw(",\"get\":\"");l.hex(b->rd(RegGet(ch)));l.raw("\",\"put\":\"");l.hex(f[o].put);
        l.raw("\",\"status\":\"");l.hex(b->rd(RegChnStatus(ch)));l.raw("\",\"exc\":\"");l.hex(b->rd(RegExcept(ch)));
        l.raw("\",\"exc_win\":\"");l.hex(b->rd(kRegExcWin));l.raw("\",\"exc_other\":\"");l.hex(b->rd(kRegExcOther));l.raw("\"}\n");b->emit(l.t);}
        {Line l;l.raw("{\"nv_driver\":\"flip-failed-arm\",\"output\":");l.dec(o);
        l.raw(",\"off\":\"");l.hex(b->rd(RegArm(ch,c57e::SET_OFFSET0)));l.raw("\",\"want\":\"");l.hex(f[o].armedTarget);
        l.raw("\",\"iso\":\"");l.hex(b->rd(RegArm(ch,c57e::SET_CONTEXT_DMA_ISO0)));
        l.raw("\",\"ntfy\":\"");l.hex(b->rd(RegArm(ch,c57e::SET_CONTEXT_DMA_NOTIFIER)));
        l.raw("\",\"front\":");l.dec(uint32_t(f[o].front));l.raw(",\"armed\":");l.dec(uint32_t(uint8_t(f[o].armed)));
        l.raw(",\"pres\":");l.dec(f[o].st.presents);l.raw(",\"comp\":");l.dec(f[o].st.completes);l.raw("}\n");b->emit(l.t);}
        {Line l;l.raw("{\"nv_driver\":\"flip-failed-time\",\"output\":");l.dec(o);
        l.raw(",\"age_us\":");l.dec(b->nowUs()-f[o].armedAtUs);l.raw(",\"lv\":\"");l.hex(b->rd(RegLoadvCounter(f[o].head)));
        l.raw("\",\"lv_arm\":\"");l.hex(f[o].armLoadv);l.raw("\",\"lv_live\":");l.dec(f[o].loadvLive?1:0);
        l.raw(",\"rg\":\"");l.hex(b->rd(RegRgPos(f[o].head)));l.raw("\",\"arm_line\":\"");l.hex(f[o].armLine);
        l.raw("\",\"kick\":\"");l.hex(f[o].lastKickOff);l.raw("/");l.dec(f[o].lastKickN);l.raw("\"}\n");b->emit(l.t);}
        if(onFailDiag)onFailDiag(o);
        if(o==0)(void)Down0();else(void)Down1();
        out[o]=OutState::Failed;
    }
    // Pre-reset / shutdown: head 1 first (its teardown keeps instmem while window 0 is live).
    void Quiesce(){
        if(out[1]!=OutState::Off)(void)Down1();
        if(out[0]!=OutState::Off)(void)Down0();
    }

    // ---- bridge verbs (debug / manual control on top of the same driver)
    // One line per output: a single line overflowed the 320-byte Line (live a087416d).
    // Format only driver-owned RAM; callers choose where to send the fixed-size records.
    template<typename Emit>
    void FormatStatus(Emit emit, bool cached=false, uint64_t snapshotMs=0, bool valid=true) const {
        Line h;h.raw("{\"nv_driver_status\":1");
        if(valid){
            h.raw(",\"outputs\":");h.dec(kDriverOutputs);
            h.raw(",\"invariant_fails\":");h.dec(invariantFails);
        }
        if(cached){
            h.raw(",\"cached\":1,\"valid\":");h.dec(valid?1:0);
            h.raw(",\"snapshot_ms\":");h.dec(snapshotMs);
            h.raw(",\"live_heads\":");h.dec((Live(0)?1:0)|(Live(1)?2:0));
        }
        h.raw("}\n");emit(h.t);
        if(!valid)return;
        for(uint32_t o=0;o<kDriverOutputs;++o){
            Line l;l.raw("{\"nv_driver_out\":");l.dec(o);l.raw(",\"state\":");l.dec(uint32_t(out[o]));l.raw(",\"flip\":");l.dec(uint32_t(f[o].state));
            l.raw(",\"front\":");l.dec(uint32_t(f[o].front));l.raw(",\"presents\":");l.dec(f[o].st.presents);l.raw(",\"completes\":");l.dec(f[o].st.completes);
            l.raw(",\"replaced\":");l.dec(f[o].st.replaced);l.raw(",\"wraps\":");l.dec(f[o].st.wraps);l.raw(",\"lat_us\":");l.dec(f[o].st.lastLatUs);
            l.raw(",\"max_lat_us\":");l.dec(f[o].st.maxLatUs);l.raw(",\"vblanks\":");l.dec(f[o].st.vblanks);l.raw(",\"frames\":");l.dec(f[o].st.frames);
            l.raw(",\"latch_blank\":");l.dec(f[o].st.latchBlank);l.raw(",\"latch_active\":");l.dec(f[o].st.latchActive);
            l.raw(",\"paced\":");l.dec(f[o].st.paced);l.raw(",\"interval\":");l.dec(f[o].interval);l.raw(",\"loadv\":");l.dec(f[o].loadvLive?1:0);l.raw(",\"fail\":");l.dec(uint32_t(f[o].fail));
            l.raw(",\"ups\":");l.dec(ups[o]);l.raw(",\"downs\":");l.dec(downs[o]);l.raw(",\"failures\":");l.dec(failures[o]);l.raw("}\n");emit(l.t);
            Line v;v.raw("{\"nv_driver_latch\":");v.dec(o);
            v.raw(",\"arm_pending_at_kick\":");v.dec(f[o].armLoadvUnsure);
            v.raw(",\"loadv_stalls\":");v.dec(f[o].loadvStuck);v.raw("}\n");emit(v.t);
        }
    }
    void Status(){FormatStatus([&](const char* line){b->emit(line);});}
    // n flips alternating the back buffer, each waited for (paced: one per frame unless
    // `pace <o> 0`); reports latency, frames and where completions landed (tear test).
    void Bench(uint32_t o,uint32_t n){
        if(!Live(o)){Msg("refused","output not live");return;}
        uint32_t done=0;const uint64_t tb=b->nowUs();
        for(uint32_t i=0;i<n&&Live(o);++i){
            const uint64_t ready=b->nowUs();
            int8_t bb=f[o].Back();
            while(bb<0&&Live(o)&&b->nowUs()-ready<500000){Tick();b->relax();bb=f[o].Back();}
            if(bb<0||Present(o,bb)<0)break;
            const uint64_t t0=b->nowUs();
            while(Live(o)&&(f[o].state==FlipState::Armed||f[o].queued>=0)&&b->nowUs()-t0<500000){Tick();b->relax();}
            if(Live(o)&&f[o].state==FlipState::Idle)++done;else break;
        }
        Line l;l.raw("{\"nv_driver\":\"bench\",\"output\":");l.dec(o);l.raw(",\"requested\":");l.dec(n);l.raw(",\"completed\":");l.dec(done);
        l.raw(",\"ms\":");l.dec(uint32_t((b->nowUs()-tb)/1000));
        l.raw(",\"last_lat_us\":");l.dec(f[o].st.lastLatUs);l.raw(",\"max_lat_us\":");l.dec(f[o].st.maxLatUs);l.raw(",\"frames\":");l.dec(f[o].st.frames);
        l.raw(",\"latch_blank\":");l.dec(f[o].st.latchBlank);l.raw(",\"latch_active\":");l.dec(f[o].st.latchActive);l.raw("}\n");b->emit(l.t);
        Hist(o);Status();
    }
    void Hist(uint32_t o){
        const auto& s=f[o].st;Line l;l.raw("{\"nv_driver_hist\":");l.dec(o);
        l.raw(",\"vtotal\":");l.dec(f[o].vtotal);l.raw(",\"vblank_end\":");l.dec(f[o].vblankEnd);l.raw(",\"vblank_start\":");l.dec(f[o].vblankStart);
        l.raw(",\"lat_avg_us\":");l.dec(s.completes?uint32_t(s.latSumUs/s.completes):0);
        l.raw(",\"lat\":[");for(uint32_t i=0;i<7;++i){if(i)l.raw(",");l.dec(s.latHist[i]);}
        l.raw("],\"line\":[");for(uint32_t i=0;i<8;++i){if(i)l.raw(",");l.dec(s.lineHist[i]);}l.raw("]}\n");b->emit(l.t);
    }
    // n flips (<= 32) with raw samples: scanline at arm and at completion, latency, and the
    // head-timing event bits at completion (LOADV/LAST_DATA bits 0-1, VBLANK bit 2).
    void Probe(uint32_t o,uint32_t n){
        if(!Live(o)){Msg("refused","output not live");return;}
        auto& fl=f[o];fl.probeCount=0;fl.probeWant=n>fl.kProbeMax?fl.kProbeMax:n;
        Bench(o,fl.probeWant);
        for(uint32_t i=0;i<fl.probeCount;++i){const auto& s=fl.probe[i];
            Line l;l.raw("{\"nv_driver_probe\":");l.dec(o);l.raw(",\"i\":");l.dec(i);l.raw(",\"arm_line\":");l.dec(s.armLine);
            l.raw(",\"done_line\":");l.dec(s.doneLine);l.raw(",\"lat_us\":");l.dec(s.latUs);l.raw(",\"evt\":\"");l.hex(s.evtAfter);l.raw("\"}\n");b->emit(l.t);}
        fl.probeWant=0;
    }
    static bool Word(const char*& p,const char* w){
        while(*p==' ')++p;const char* q=p;while(*w){if(*q!=*w)return false;++q;++w;}
        if(*q&&*q!=' ')return false;p=q;return true;}
    static bool Num(const char*& p,uint32_t& v){
        while(*p==' ')++p;if(*p<'0'||*p>'9')return false;v=0;
        while(*p>='0'&&*p<='9'){v=v*10+uint32_t(*p-'0');++p;if(v>100000)return false;}return true;}
    // nv-disp driver up [0|1|both] | down [0|1|all] | flip <o> <0|1> | bench <o> <n> | tick | status
    void Command(const char* p){
        uint32_t o=0,v=0;
        if(Word(p,"status")){Status();return;}
        if(Word(p,"up")){
            if(Word(p,"1")){(void)Up1();}else if(Word(p,"both")){if(Up0())(void)Up1();}else{(void)Word(p,"0");(void)Up0();}
            Status();return;}
        if(Word(p,"down")){
            if(Word(p,"0"))(void)Down0();else if(Word(p,"1"))(void)Down1();else{(void)Word(p,"all");Quiesce();}
            Status();return;}
        if(Word(p,"flip")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||v>1){Msg("usage","flip <0|1> <0|1>");return;}
            if(External(o)){Msg("refused","the desktop presents on this output");return;}
            Msg("flip",Present(o,int8_t(v))<0?"refused (not live)":"presented");return;}
        if(Word(p,"bench")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||!v||v>3600){Msg("usage","bench <0|1> <1..3600>");return;}
            if(External(o)){Msg("refused","the desktop presents on this output");return;}
            Bench(o,v);return;}
        if(Word(p,"tick")){Tick();Status();return;}
        if(Word(p,"kickmode")){if(!Num(p,v)||v>2){Msg("usage","kickmode <0|1|2>");return;}for(auto& x:f)x.kickMode=uint8_t(v);Rekicks();return;}
        if(Word(p,"rekicks")){Rekicks();return;}
        if(Word(p,"probe")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||!v){Msg("usage","probe <o> <1..32>");return;}
            if(External(o)){Msg("refused","the desktop presents on this output");return;}
            Probe(o,v);return;}
        if(Word(p,"hist")){if(!Num(p,o)||o>=kDriverOutputs){Msg("usage","hist <o>");return;}Hist(o);return;}
        // Experiments (design §7): pacing on/off, MIN_PRESENT_INTERVAL, acking all head-timing
        // event bits. Try `interval 1 1` on head 1 first: a hung MPI wait only loses head 1.
        if(Word(p,"pace")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||v>1){Msg("usage","pace <o> <0|1>");return;}f[o].paced=v;Status();return;}
        if(Word(p,"interval")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||v>1){Msg("usage","interval <o> <0|1>");return;}f[o].interval=v;Status();return;}
        if(Word(p,"ackevt")){if(!Num(p,o)||!Num(p,v)||o>=kDriverOutputs||v>1){Msg("usage","ackevt <o> <0|1>");return;}f[o].ackAllEvt=v;Status();return;}
        Msg("usage","nv-disp driver up [0|1|both]|down [0|1|all]|flip <o> <buf>|bench <o> <n>|pace|interval|ackevt <o> <0|1>|tick|status");
    }
};
} // namespace brook::nvdisp
