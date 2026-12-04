#pragma once
#include <stdint.h>

namespace brook::nvdisp {

enum class GlassPolicyPhase : uint32_t { Idle, Pending, Observed, Reverting, Restored, Failed };
enum GlassPolicyBit : uint32_t { GlassPolicyBlur = 1, GlassPolicyLatch = 2 };

struct GlassPolicyEpoch {
    uint64_t owner=0, display=0;
    bool Valid() const { return owner && display; }
    bool operator==(const GlassPolicyEpoch& other) const {
        return owner==other.owner && display==other.display;
    }
};

struct GlassPolicyTransaction {
    static constexpr uint64_t kTimeoutMs=3500;
    GlassPolicyEpoch epoch{};
    GlassPolicyPhase phase=GlassPolicyPhase::Idle;
    uint64_t revision=0, started=0, reserved=0, observedMaterial=0;
    uint32_t registered=0, overrides=0, values=0, active=0, previous=0, heads=0;
    bool sealed=false, settled=false;

    bool Waiting() const {
        return phase==GlassPolicyPhase::Pending || phase==GlassPolicyPhase::Reverting;
    }
    bool Current(const GlassPolicyEpoch& observed,uint64_t request,uint32_t bit) const {
        return Waiting() && epoch==observed && revision==request && active==bit;
    }
    void Bind(const GlassPolicyEpoch& observed) {
        if(epoch==observed)return;
        if(phase!=GlassPolicyPhase::Idle)phase=GlassPolicyPhase::Failed;
        epoch=observed;
        registered=overrides=values=active=previous=heads=0;
        observedMaterial=0;
    }
    void Register(const GlassPolicyEpoch& observed,uint32_t configured) {
        Bind(observed);
        if(!observed.Valid())return;
        registered=GlassPolicyBlur|GlassPolicyLatch;
        values=(values&overrides)|(configured&registered&~overrides);
    }
    bool Start(const GlassPolicyEpoch& observed,uint32_t bit,bool enable,uint32_t affected,uint64_t now) {
        Bind(observed);
        if(!observed.Valid() || (bit!=GlassPolicyBlur && bit!=GlassPolicyLatch) ||
           !(registered&bit) || !affected || reserved || Waiting() || (phase==GlassPolicyPhase::Observed && !settled) || revision==~uint64_t{0} ||
           (phase==GlassPolicyPhase::Failed && overrides))return false;
        sealed=settled=false;
        observedMaterial=0;
        previous=values&bit;
        values=(values&~bit)|(enable?bit:0u);
        overrides|=bit;
        active=bit;
        heads=affected;
        ++revision;
        started=now;
        phase=GlassPolicyPhase::Pending;
        return true;
    }
    bool BeginRestore(uint64_t now) {
        if((phase!=GlassPolicyPhase::Pending && phase!=GlassPolicyPhase::Observed) ||
           sealed || settled || revision==~uint64_t{0})return false;
        observedMaterial=0;
        values=(values&~active)|previous;
        ++revision;
        started=now;
        phase=GlassPolicyPhase::Reverting;
        return true;
    }
    bool FullFrame(const GlassPolicyEpoch& observed,uint64_t request,uint32_t affected,
                   uint64_t material,bool blur) const {
        if(!request || !affected || affected!=heads || active!=GlassPolicyBlur ||
           !(epoch==observed) || request!=revision || blur!=bool(values&GlassPolicyBlur))return false;
        // Pending/Reverting still require initial proof. Observed full frames
        // can only continue the already witnessed presentation incarnation.
        return Waiting() || (phase==GlassPolicyPhase::Observed &&
               observedMaterial && observedMaterial==material);
    }
    bool PartialFrame(const GlassPolicyEpoch& observed,uint64_t request,uint32_t affected,
                      uint64_t material,bool blur) const {
        return phase==GlassPolicyPhase::Observed && FullFrame(observed,request,affected,material,blur);
    }
    bool Reserve() {
        if(reserved || phase!=GlassPolicyPhase::Pending || !revision)return false;
        reserved=revision;
        return true;
    }
    bool Seal(uint64_t token,const GlassPolicyEpoch& observed,uint32_t affected,uint32_t confirmed,uint64_t material=1) {
        if(sealed || !token || reserved!=token || revision!=token || phase!=GlassPolicyPhase::Observed ||
           !(epoch==observed) || !heads || heads!=affected ||
           (active==GlassPolicyBlur && (heads!=confirmed || !observedMaterial || observedMaterial!=material)))return false;
        sealed=true;
        return true;
    }
    bool Finish(uint64_t token,bool kept,uint64_t now) {
        if(!token || reserved!=token)return false;
        reserved=0;
        const bool wasSealed=sealed;
        sealed=false;
        if(kept && !wasSealed)return false;
        if(revision!=token || phase==GlassPolicyPhase::Failed)return false;
        if(!kept)return BeginRestore(now);
        if(phase!=GlassPolicyPhase::Observed)return false;
        settled=true;
        return true;
    }
    void Refresh(const GlassPolicyEpoch& observed,uint32_t affected,uint32_t loadv,uint64_t now,uint64_t material=1) {
        Bind(observed);
        if(phase==GlassPolicyPhase::Observed && heads!=affected){
            if(!BeginRestore(now))phase=GlassPolicyPhase::Failed;
            return;
        }
        if(!Waiting())return;
        if(heads!=affected || now-started>=kTimeoutMs) {
            if(phase==GlassPolicyPhase::Reverting || !BeginRestore(now))
                phase=GlassPolicyPhase::Failed;
            return;
        }
        if(active==GlassPolicyBlur && material && loadv==heads){
            observedMaterial=material;
            phase=phase==GlassPolicyPhase::Reverting?GlassPolicyPhase::Restored:GlassPolicyPhase::Observed;
        }
    }
    bool ReportLatch(const GlassPolicyEpoch& observed,uint64_t request,bool enabled) {
        if(!Current(observed,request,GlassPolicyLatch) || enabled!=bool(values&GlassPolicyLatch))
            return false;
        phase=phase==GlassPolicyPhase::Reverting?GlassPolicyPhase::Restored:GlassPolicyPhase::Observed;
        return true;
    }
};

} // namespace brook::nvdisp
