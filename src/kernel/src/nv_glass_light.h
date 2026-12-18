#pragma once
// Light present (T34): which heads currently show a fullscreen copy-engine
// copy of a game window, so the sibling head can be composed alone.
//
// Why: the int30s FR2 trial admitted the fullscreen copy for only 6.6% of
// frames; damage on the sibling 4K head (taskbar meters, clock) blocked 97.5%
// of the rest, and every blocked frame paid Glass's full ~4 ms composite of
// the game surface on the graphics engine (T32c overnight). Composing just the
// sibling head is safe only while the skipped head still shows this window's
// copy from this owner on this display generation; anything else that lands
// on the head (an ordinary present, a release, a repair) forgets it, so a
// later sibling-only frame can never leave stale composition there.
//
// Guarded by the compositor's scanout mapping lock. Pure logic (host tests).
#include <stdint.h>
#include "nv_glass_layout.h"

namespace brook {

struct NvGlassLightHead {
    uint64_t owner = 0, display = 0, incarnation = 0;
    uint32_t window = 0;
    bool valid = false;
};

struct NvGlassLightHeads {
    NvGlassLightHead heads[NvGlassHeads]{};

    void Copied(uint32_t head, uint64_t owner, uint64_t display, uint32_t window, uint64_t incarnation) {
        if (head < NvGlassHeads) heads[head] = {owner, display, incarnation, window, true};
    }
    void Forget(uint32_t head) { if (head < NvGlassHeads) heads[head] = {}; }
    void ForgetAll() { for (auto& h : heads) h = {}; }
    bool Shows(uint32_t head, uint64_t owner, uint64_t display, uint32_t window, uint64_t incarnation) const {
        if (head >= NvGlassHeads || !owner || !window || !incarnation) return false;
        const auto& h = heads[head];
        return h.valid && h.owner == owner && h.display == display && h.window == window &&
               h.incarnation == incarnation;
    }
    // After a present: heads that took the fullscreen copy remember it; any
    // other head that accepted pixels now shows something else.
    void NotePresented(uint32_t presentedMask, bool fullscreenCopy, uint64_t owner, uint64_t display,
                       uint32_t window, uint64_t incarnation) {
        for (uint32_t head = 0; head < NvGlassHeads; ++head) {
            if (!(presentedMask & (1u << head))) continue;
            if (fullscreenCopy) Copied(head, owner, display, window, incarnation);
            else Forget(head);
        }
    }
};

}  // namespace brook
