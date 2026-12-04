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

    bool Admit(uint64_t current,uint64_t layout) const {
        return phase==DirectAdmissionPhase::On && current && current==owner && layout==display;
    }
    void Observe(uint64_t current,uint64_t layout) { observer=current; observerDisplay=layout; }
    bool Enable(uint64_t current,uint64_t layout,uint32_t usable,uint32_t held,uint32_t uncertain) {
        if(Admit(current,layout))return true;
        if(phase!=DirectAdmissionPhase::Off || !current || !layout || current!=observer ||
           layout!=observerDisplay || !usable || held || uncertain)return false;
        allowBootOn=false;
        ++generation;owner=current;display=layout;affected=confirmed=0;
        phase=DirectAdmissionPhase::On;
        return true;
    }
    void NoteClient(uint32_t head) { affected|=1u<<head; }
    void Disable(uint64_t now) {
        allowBootOn=false;
        if(phase!=DirectAdmissionPhase::On)return;
        ++generation;confirmed=0;started=now;
        phase=affected?DirectAdmissionPhase::Draining:DirectAdmissionPhase::Off;
    }
    uint64_t ReplacementTag(uint64_t current,uint64_t layout,uint32_t head,uint64_t observed) const {
        return phase==DirectAdmissionPhase::Draining && observed==generation &&
               current==owner && layout==display &&
               (affected&(1u<<head)) ? generation : 0;
    }
    void Refresh(uint64_t current,uint64_t layout,uint32_t usable,uint32_t held,
                 uint32_t uncertain,uint32_t replacements,uint64_t now) {
        if(phase!=DirectAdmissionPhase::On && phase!=DirectAdmissionPhase::Draining)return;
        if(current!=owner || layout!=display || !usable || (affected&~usable) || (uncertain&affected)) {
            allowBootOn=false;
            phase=DirectAdmissionPhase::Uncertain;
            return;
        }
        if(phase!=DirectAdmissionPhase::Draining)return;
        confirmed=affected&replacements&~held;
        if(now-started>=2000)phase=DirectAdmissionPhase::Uncertain;
        else if(confirmed==affected)phase=DirectAdmissionPhase::Off;
    }
};

} // namespace brook::nvdisp
