#pragma once
// Geometry of the modal restart countdown (5 Dec: a prompt pinned to output 0
// was invisible while that monitor was dark). Every enabled output shows the
// same prompt, centred, over a scrim that covers the rest of the output.
//
// The shell service publishes one display list per surface kind, built for
// one view size, so every output draws the prompt in a view of the common
// size (the smallest enabled output's width and height) centred in it. The
// shell surfaces share one pixel layer whose rectangles must stay disjoint,
// so the scrim is the output minus the prompt: up to four bands.
// Freestanding: host tests include it.
#include <stdint.h>
#include "display_output.h"

namespace brook {

struct RestartModalView {
    uint32_t output;
    int32_t x, y;   // desktop pixels: the view's origin
    uint32_t w, h;  // the common size
};

// One view per enabled output (at most `capacity`), in output order. With no
// enabled output, the fallback rectangle (the single-output desktop) is used.
inline uint32_t RestartModalViews(const OutputLayout& layout, const OutputRect& fallback,
                                  RestartModalView* out, uint32_t capacity)
{
    uint32_t w = 0, h = 0, n = 0;
    for (uint32_t i = 0; i < layout.count; ++i) {
        if (!layout.enabled(i)) continue;
        const OutputRect r = layout.rect(i);
        if (!n || r.w < w) w = r.w;
        if (!n || r.h < h) h = r.h;
        ++n;
    }
    if (!n) {
        if (fallback.empty() || !capacity) return 0;
        out[0] = {0, fallback.x, fallback.y, fallback.w, fallback.h};
        return 1;
    }
    uint32_t count = 0;
    for (uint32_t i = 0; i < layout.count && count < capacity; ++i) {
        if (!layout.enabled(i)) continue;
        const OutputRect r = layout.rect(i);
        out[count++] = {i, int32_t(r.x + int64_t(r.w - w) / 2), int32_t(r.y + int64_t(r.h - h) / 2), w, h};
    }
    return count;
}

// The view containing the point, or -1.
inline int RestartModalViewAt(const RestartModalView* views, uint32_t count, const OutputLayout& layout,
                              int64_t px, int64_t py)
{
    for (uint32_t i = 0; i < count; ++i) {
        const OutputRect r = layout.enabled(views[i].output) ? layout.rect(views[i].output)
                                                              : OutputRect{views[i].x, views[i].y, views[i].w, views[i].h};
        if (r.contains(px, py)) return int(i);
    }
    return -1;
}

// `out` minus `hole` (both desktop pixels) as up to four disjoint bands: the
// full-width rows above and below the hole, then its left and right sides.
inline uint32_t RestartScrimBands(const OutputRect& out, const OutputRect& hole, OutputRect (&bands)[4])
{
    if (out.empty()) return 0;
    const int64_t x0 = hole.x > out.x ? hole.x : out.x, y0 = hole.y > out.y ? hole.y : out.y;
    const int64_t x1 = hole.right() < out.right() ? hole.right() : out.right();
    const int64_t y1 = hole.bottom() < out.bottom() ? hole.bottom() : out.bottom();
    if (hole.empty() || x0 >= x1 || y0 >= y1) { bands[0] = out; return 1; }
    uint32_t n = 0;
    auto add = [&](int64_t l, int64_t t, int64_t r, int64_t b) {
        if (r > l && b > t) bands[n++] = {int32_t(l), int32_t(t), uint32_t(r - l), uint32_t(b - t)};
    };
    add(out.x, out.y, out.right(), y0);
    add(out.x, y1, out.right(), out.bottom());
    add(out.x, y0, x0, y1);
    add(x1, y0, out.right(), y1);
    return n;
}

} // namespace brook
