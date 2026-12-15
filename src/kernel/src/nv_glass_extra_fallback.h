#pragma once
#include <stdint.h>

namespace brook {

// One-way back-buffer admission limit. No slot, transfer, or display
// ownership lives here. All accesses are serialized by the existing AUX lock.
struct NvGlassExtraFallback {
    static constexpr bool Admitted(bool bootedTrial, uint64_t extraVram) {
        return bootedTrial && extraVram!=0;
    }
    struct Head {
        uint64_t link, route, rasterWraps;
        bool trained, reserved;
    };
    template<class Flipper,class Presenter>
    static Head Observe(const Flipper& f,const Presenter& p,bool trained,bool busy) {
        const bool valid=p.active && f.Live() && f.loadvLive && !f.clientUncertain &&
            f.nbuf==4 && p.nbuf==4 && p.vram[3] && p.vram[3]==f.surf[3].vram &&
            f.front>=0 && f.front<4 && f.armed>=-1 && f.armed<4 && f.retired>=-1 && f.retired<4 &&
            f.queued>=-1 && f.queued<4;
        return {p.linkEpoch,f.policyRoute,f.st.frames,trained && valid,busy || p.ceInflight};
    }
    struct Sample {
        Head heads[2];
        uint64_t owner, display, serial, nowUs;
    };
    struct Window {
        Sample start{};
        uint64_t lastUs=0, lastSerial=0;
        unsigned count=0;
        uint64_t wraps[2]{}, wrapUs[2]{};
    } windows[2]{};
    bool limited=false;

    // Require continuing attempts beyond the normal 100 ms renderer retry
    // budget, and fresh raster evidence on both heads. A long gap is idle
    // or an unobserved stall, never sufficient to change admission.
    static constexpr uint64_t StallUs=125000, MaxGapUs=50000;
    void Cancel(unsigned head) { windows[head].count=0; }

    template<class Connected>
    bool Refused(unsigned head,const Sample& s,Connected connected) {
        if(limited || head>=2)return false;
        for(const auto& h:s.heads)
            if(!h.trained || h.reserved) { windows[0]=windows[1]={};return false; }
        auto& w=windows[head];
        if(!s.owner || !s.display || !s.serial || !s.nowUs) { Cancel(head);return false; }
        bool restart=!w.count || s.nowUs<=w.lastUs || s.nowUs-w.lastUs>MaxGapUs ||
            w.start.owner!=s.owner || w.start.display!=s.display || s.serial<w.lastSerial;
        for(unsigned i=0;i<2;++i){
            const auto& a=w.start.heads[i];const auto& b=s.heads[i];
            if(a.link!=b.link || a.route!=b.route || b.rasterWraps<w.wraps[i])restart=true;
        }
        if(restart)w={s,s.nowUs,s.serial,1};
        else { w.lastUs=s.nowUs;w.lastSerial=s.serial;++w.count; }
        for(unsigned i=0;i<2;++i) {
            if(restart || s.heads[i].rasterWraps>w.wraps[i])w.wrapUs[i]=s.nowUs;
            w.wraps[i]=s.heads[i].rasterWraps;
        }
        if(w.count<4 || s.nowUs-w.start.nowUs<StallUs)return false;
        for(unsigned i=0;i<2;++i)
            if(s.heads[i].rasterWraps-w.start.heads[i].rasterWraps<2 || s.nowUs-w.wrapUs[i]>MaxGapUs){
                Cancel(head);return false;
            }
        if(!connected()){Cancel(head);return false;}
        limited=true;
        return true;
    }
};

} // namespace brook
