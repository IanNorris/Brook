#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Renderer-local policy. Handoff is proof of completed drawing and accepted
 * handoff. Physical visibility still needs a kernel flip receipt for each head. */
struct DesktopGlassPolicy {
    uint64_t blur_revision;
    uint64_t blur_handoff_ns;
    bool blur_requested;
    bool latch_requested;
    bool repaint_owed;
    bool composed_known;
    bool composed_blur;
};

static inline void desktop_glass_policy_request(struct DesktopGlassPolicy *p, bool blur, bool latch)
{
    p->latch_requested = latch;
    if (p->blur_revision && p->blur_requested == blur) return;
    p->blur_requested = blur;
    p->blur_handoff_ns = 0;
    p->repaint_owed = p->blur_revision != 0;
    ++p->blur_revision;
}

static inline bool desktop_glass_policy_provable(const struct DesktopGlassPolicy *p,
                                                  bool caps_known, bool blur, bool material)
{
    return p->blur_revision && caps_known && p->blur_requested == blur && (blur == material);
}

static inline uint64_t desktop_glass_policy_frame_marker(const struct DesktopGlassPolicy *p,
                                                         uint64_t marker, bool full, bool caps_known,
                                                         bool blur, bool material)
{
    return full && desktop_glass_policy_provable(p,caps_known,blur,material)?marker:0;
}

static inline bool desktop_glass_policy_partial_material(bool blur,bool drew_blur,bool backdrop_complete)
{
    return blur?backdrop_complete:!drew_blur;
}

static inline bool desktop_glass_policy_full_draw(const struct DesktopGlassPolicy *p, bool blur)
{
    return p->repaint_owed || (p->composed_known && p->composed_blur != blur);
}

static inline void desktop_glass_policy_blur_unavailable(struct DesktopGlassPolicy *p)
{
    if (p->blur_requested) p->blur_handoff_ns = 0;
}

static inline void desktop_glass_policy_handoff(struct DesktopGlassPolicy *p, uint64_t revision,
                                                 bool full, bool caps_known, bool blur, bool material,
                                                 uint64_t now)
{
    if (!revision || revision != p->blur_revision || !full) return;
    p->repaint_owed = false;
    p->composed_known = true;
    p->composed_blur = blur;
    p->blur_handoff_ns = desktop_glass_policy_provable(p, caps_known, blur, material) ? now : 0;
}
