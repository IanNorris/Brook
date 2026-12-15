#pragma once
#include <stdint.h>

namespace brook::nvdisp {

enum class DirectAdmissionPhase : uint32_t { Off, On, Draining, Uncertain };

struct DirectAdmission {
    DirectAdmissionPhase phase=DirectAdmissionPhase::Off;
    uint64_t generation=0, owner=0, display=0, started=0;
    uint64_t observer=0, observerDisplay=0;
    uint32_t affected=0, confirmed=0;
    bool allowBootOn=true;
    bool everUsed=false, standbyPending=false;

    bool Admit(uint64_t current,uint64_t layout) const {
        return phase==DirectAdmissionPhase::On && !standbyPending && current && current==owner && layout==display;
    }
    void Observe(uint64_t current,uint64_t layout) { observer=current; observerDisplay=layout; }
    bool Enable(uint64_t current,uint64_t layout,uint32_t usable,uint32_t held,uint32_t uncertain) {
        if(Admit(current,layout))return true;
        if(phase!=DirectAdmissionPhase::Off || !current || !layout || current!=observer ||
           layout!=observerDisplay || !usable || held || uncertain)return false;
        allowBootOn=false;
        ++generation;owner=current;display=layout;affected=confirmed=0;
        standbyPending=false;
        phase=DirectAdmissionPhase::On;
        return true;
    }
    void NoteClient(uint32_t head) { everUsed=true; affected|=1u<<head; }
    void Disable(uint64_t now) {
        allowBootOn=false;
        if(phase!=DirectAdmissionPhase::On)return;
        standbyPending=false;
        ++generation;confirmed=0;started=now;
        phase=affected?DirectAdmissionPhase::Draining:DirectAdmissionPhase::Off;
    }
    uint64_t ReplacementTag(uint64_t current,uint64_t layout,uint32_t head,uint64_t observed) const {
        return phase==DirectAdmissionPhase::Draining && observed==generation &&
               current==owner && layout==display &&
               (affected&(1u<<head)) ? generation : 0;
    }
    void Refresh(uint64_t current,uint64_t layout,uint32_t usable,uint32_t held,
                 uint32_t uncertain,uint32_t replacements,uint64_t now,bool standbyOnly=false) {
        if(phase!=DirectAdmissionPhase::On && phase!=DirectAdmissionPhase::Draining)return;
        // An unused policy has no client buffer to retire. Keep its identity
        // across a verified sink power cycle, but admit nothing until the
        // display owner confirms both routes again. Never revive Uncertain.
        if(phase==DirectAdmissionPhase::On && !everUsed && !affected && !held && !uncertain &&
           current==owner && layout==display && standbyOnly) {
            standbyPending=true;
            return;
        }
        if(current!=owner || layout!=display || !usable ||
           (standbyPending && (held || uncertain)) || (affected&~usable) || (uncertain&affected)) {
            allowBootOn=false;
            phase=DirectAdmissionPhase::Uncertain;
            return;
        }
        standbyPending=false;
        if(phase!=DirectAdmissionPhase::Draining)return;
        confirmed=affected&replacements&~held;
        if(now-started>=2000)phase=DirectAdmissionPhase::Uncertain;
        else if(confirmed==affected)phase=DirectAdmissionPhase::Off;
    }
};

} // namespace brook::nvdisp
