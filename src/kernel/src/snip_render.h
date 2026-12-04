#pragma once
// Draws the screenshot overlay over the frozen frame on the CPU: the dim, the
// undimmed selection with its accent outline and corner handles, the capture
// flash, and the toolbar and size label as frosted panels (the backdrop is
// blurred here, so the overlay looks the same on every compositor path).
// Integer only and freestanding: the kernel and host tests share it.
#include <stdint.h>
#include "chrome_snip.h"
#include "chrome_raster.h"
#include "chrome_material.h"

namespace brook {

struct SnipImage {
    uint32_t* pixels;
    uint32_t stride, width, height;
};

// Everything one overlay frame shows.
struct SnipView {
    const ChromeStyle* style;
    const ChromeFontSet* fonts;
    ChromeSnipToolbarLayout toolbar;
    SnipMode mode;
    SnipButton hover;
    DesktopRect clear;        // undimmed: the selection, the hovered window, or the captured rect
    bool outline;             // accent outline and handles around clear
    bool label;               // the size label (a region drag)
    ChromeSnipLabel labelBox;
    bool chrome;              // the toolbar
    uint32_t overlayAlpha;    // 0..255: the dim and chrome fade out together
    uint32_t flashAlpha;      // 0..255 white over clear
};

struct SnipRenderScratch {
    uint32_t* layer;    // an element's chrome, cleared per draw
    uint32_t* blur;     // its frosted backdrop
    uint32_t* temp;     // blur pass buffer
    uint32_t capacity;  // pixels in each
};

namespace snip_detail {
inline uint32_t Dim(uint32_t p, uint32_t keep256) {
    const uint32_t rb = ((p & 0xff00ffu) * keep256 >> 8) & 0xff00ffu;
    const uint32_t g = ((p & 0x00ff00u) * keep256 >> 8) & 0x00ff00u;
    return 0xff000000u | rb | g;
}
inline uint32_t Mix(uint32_t under, uint32_t over, uint32_t a) { // a: 0..255 of over
    if (a >= 255) return over | 0xff000000u;
    if (!a) return under | 0xff000000u;
    const uint32_t ia = 255 - a;
    uint32_t out = 0xff000000u;
    for (unsigned shift = 0; shift < 24; shift += 8)
        out |= ((((over >> shift) & 255) * a + ((under >> shift) & 255) * ia + 127) / 255) << shift;
    return out;
}
inline bool Inside(const DesktopRect& r, int x, int y) { return r.w > 0 && r.h > 0 && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

// The dimmed frozen pixel at (x, y): undimmed inside clear.
inline uint32_t Base(const SnipImage& frozen, const SnipView& v, int x, int y) {
    if (x < 0 || y < 0 || uint32_t(x) >= frozen.width || uint32_t(y) >= frozen.height) return 0xff000000u;
    const uint32_t p = frozen.pixels[uint64_t(y) * frozen.stride + uint32_t(x)];
    if (Inside(v.clear, x, y)) return p | 0xff000000u;
    const uint32_t dim = SnipMotion::DimAlpha * v.overlayAlpha / 255;
    return Dim(p, 256 - dim * 256 / 255);
}

// Coverage (0..255) of pixel (x, y) by a rectangle with rounded corners.
inline uint32_t Shape(const DesktopRect& r, int radius, int x, int y) {
    if (!Inside(r, x, y)) return 0;
    if (radius <= 0) return 255;
    const int lx = x - r.x, ly = y - r.y, rx = r.x + r.w - 1 - x, ry = r.y + r.h - 1 - y;
    const int cx = lx < radius ? lx : rx < radius ? rx : -1;
    const int cy = ly < radius ? ly : ry < radius ? ry : -1;
    if (cx < 0 || cy < 0) return 255;
    return ChromeCornerMask::Sample(unsigned(radius), cx, cy);
}

inline uint32_t Isqrt(uint32_t n) {
    uint32_t r = 0, bit = 1u << 30;
    while (bit > n) bit >>= 2;
    while (bit) {
        if (n >= r + bit) { n -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
        bit >>= 2;
    }
    return r;
}
// Distance in 1/16 px from (x, y) to a rounded rectangle (0 inside).
inline uint32_t Distance16(const DesktopRect& r, int radius, int x, int y) {
    const int px = x * 16 + 8, py = y * 16 + 8;
    const int x0 = (r.x + radius) * 16, x1 = (r.x + r.w - radius) * 16;
    const int y0 = (r.y + radius) * 16, y1 = (r.y + r.h - radius) * 16;
    const int dx = px < x0 ? x0 - px : px > x1 ? px - x1 : 0;
    const int dy = py < y0 ? y0 - py : py > y1 ? py - y1 : 0;
    const uint32_t d = Isqrt(uint32_t(dx * dx + dy * dy));
    return d > uint32_t(radius * 16) ? d - uint32_t(radius * 16) : 0;
}

// Three box passes (an approximate Gaussian) over w x h in place.
inline void BoxBlur(uint32_t* p, uint32_t* t, int w, int h, int radius) {
    if (radius <= 0 || w <= 0 || h <= 0) return;
    for (int pass = 0; pass < 3; ++pass) {
        // Horizontal into t, vertical back into p. Edges clamp.
        const int span = 2 * radius + 1;
        for (int y = 0; y < h; ++y) {
            const uint32_t* row = p + y * w;
            uint32_t* out = t + y * w;
            uint32_t r = 0, g = 0, b = 0;
            for (int i = -radius; i <= radius; ++i) {
                const uint32_t c = row[i < 0 ? 0 : i >= w ? w - 1 : i];
                r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
            }
            for (int x = 0; x < w; ++x) {
                out[x] = 0xff000000u | (r / span) << 16 | (g / span) << 8 | (b / span);
                const uint32_t add = row[x + radius + 1 >= w ? w - 1 : x + radius + 1];
                const uint32_t sub = row[x - radius < 0 ? 0 : x - radius];
                r += ((add >> 16) & 255) - ((sub >> 16) & 255);
                g += ((add >> 8) & 255) - ((sub >> 8) & 255);
                b += (add & 255) - (sub & 255);
            }
        }
        for (int x = 0; x < w; ++x) {
            uint32_t r = 0, g = 0, b = 0;
            for (int i = -radius; i <= radius; ++i) {
                const uint32_t c = t[(i < 0 ? 0 : i >= h ? h - 1 : i) * w + x];
                r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
            }
            for (int y = 0; y < h; ++y) {
                p[y * w + x] = 0xff000000u | (r / span) << 16 | (g / span) << 8 | (b / span);
                const uint32_t add = t[(y + radius + 1 >= h ? h - 1 : y + radius + 1) * w + x];
                const uint32_t sub = t[(y - radius < 0 ? 0 : y - radius) * w + x];
                r += ((add >> 16) & 255) - ((sub >> 16) & 255);
                g += ((add >> 8) & 255) - ((sub >> 8) & 255);
                b += (add & 255) - (sub & 255);
            }
        }
    }
}

// The soft shadow under a floating panel: alpha at distance d (1/16 px).
inline uint32_t ShadowAlpha(uint32_t d16, uint32_t spread16, uint32_t strength) {
    if (d16 >= spread16) return 0;
    const uint32_t u = (spread16 - d16) * 256 / spread16;  // 256 at the edge
    return strength * u * u / (256 * 256);
}

// One floating element (toolbar or label): shadow, frosted backdrop, chrome.
template <class Build>
inline void Element(const SnipImage& frozen, const SnipImage& out, const DesktopRect& clip, const SnipView& v,
                    const SnipRenderScratch& s, const DesktopRect& rect, int radius, Build build) {
    const ChromeStyle& style = *v.style;
    const int spread = int(style.M(10)), dropY = int(style.M(2));
    const DesktopRect halo{rect.x - spread, rect.y - spread + dropY, rect.w + 2 * spread, rect.h + 2 * spread};
    const DesktopRect area = SnipIntersect(clip, {halo.x, rect.y - spread, halo.w, halo.h + dropY});
    if (SnipRectEmpty(area) || !v.overlayAlpha) return;
    const DesktopRect shadowShape{rect.x, rect.y + dropY, rect.w, rect.h};
    const uint32_t strength = (style.glass ? 70u : 56u) * v.overlayAlpha / 255;
    // Shadow (outside the panel only).
    for (int y = area.y; y < area.y + area.h; ++y) {
        uint32_t* row = out.pixels + uint64_t(y) * out.stride;
        for (int x = area.x; x < area.x + area.w; ++x) {
            if (Shape(rect, radius, x, y) >= 255) continue;
            const uint32_t a = ShadowAlpha(Distance16(shadowShape, radius, x, y), uint32_t(spread) * 16, strength);
            if (a) row[x] = Mix(row[x], 0, a);
        }
    }
    const DesktopRect body = SnipIntersect(clip, rect);
    if (SnipRectEmpty(body) || uint64_t(rect.w) * rect.h > s.capacity) return;
    // The chrome, in a cleared layer the size of the element.
    for (int i = 0; i < rect.w * rect.h; ++i) s.layer[i] = 0;
    ChromeListStorage<96, 512> storage;
    auto list = ChromeListOn(storage);
    build(list);
    ChromeTarget target{s.layer, uint32_t(rect.w), uint32_t(rect.w), uint32_t(rect.h), rect.x, rect.y};
    ChromeExecute(list, target, *v.fonts);
    // The frosted backdrop: the dimmed frame under the element, blurred.
    const int blurRadius = style.glass ? int(style.M(8)) : 0;
    const bool frost = blurRadius > 0;
    int bx = 0, by = 0, bw = 0, bh = 0;
    if (frost) {
        const int margin = 2 * blurRadius;
        bx = rect.x - margin; by = rect.y - margin; bw = rect.w + 2 * margin; bh = rect.h + 2 * margin;
        if (uint64_t(bw) * bh > s.capacity) return;
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) s.blur[y * bw + x] = Base(frozen, v, bx + x, by + y);
        BoxBlur(s.blur, s.temp, bw, bh, blurRadius / 2 > 0 ? blurRadius / 2 : 1);
    }
    for (int y = body.y; y < body.y + body.h; ++y) {
        uint32_t* row = out.pixels + uint64_t(y) * out.stride;
        for (int x = body.x; x < body.x + body.w; ++x) {
            const uint32_t cover = Shape(rect, radius, x, y);
            if (!cover) continue;
            const uint32_t chrome = s.layer[(y - rect.y) * rect.w + (x - rect.x)];
            uint32_t a = chrome >> 24;
            if (!a && (chrome & 0xffffffu)) a = 255; // legacy opaque pixel
            const uint32_t under = frost ? s.blur[(y - by) * bw + (x - bx)] : row[x];
            const uint32_t panel = Mix(under, chrome & 0xffffffu, a);
            row[x] = Mix(row[x], panel, cover * v.overlayAlpha / 255);
        }
    }
}
} // namespace snip_detail

// Union of the pixels the element draws (its shadow included): what a moving
// element dirties.
inline DesktopRect SnipElementBounds(const ChromeStyle& s, const DesktopRect& r) {
    const int spread = int(s.M(10)), drop = int(s.M(2));
    return {r.x - spread, r.y - spread, r.w + 2 * spread, r.h + 2 * spread + drop};
}
// The pixels the clear rectangle's outline and handles touch.
inline DesktopRect SnipOutlineBounds(const ChromeStyle& s, const DesktopRect& r) {
    const int handle = int(s.M(5)) + 3;
    return {r.x - handle, r.y - handle, r.w + 2 * handle, r.h + 2 * handle};
}

// Renders the overlay inside clip (desktop coordinates; out and frozen share them).
inline void SnipRender(const SnipImage& frozen, const SnipImage& out, DesktopRect clip, const SnipView& v,
                       const SnipRenderScratch& scratch) {
    using namespace snip_detail;
    clip = SnipIntersect(clip, {0, 0, int(out.width), int(out.height)});
    if (SnipRectEmpty(clip)) return;
    for (int y = clip.y; y < clip.y + clip.h; ++y) {
        uint32_t* row = out.pixels + uint64_t(y) * out.stride;
        for (int x = clip.x; x < clip.x + clip.w; ++x) row[x] = Base(frozen, v, x, y);
    }
    const auto& p = v.style->P();
    if (!SnipRectEmpty(v.clear) && v.flashAlpha) {
        const DesktopRect f = SnipIntersect(clip, v.clear);
        for (int y = f.y; y < f.y + f.h; ++y) {
            uint32_t* row = out.pixels + uint64_t(y) * out.stride;
            for (int x = f.x; x < f.x + f.w; ++x) row[x] = Mix(row[x], 0xffffff, v.flashAlpha);
        }
    }
    if (!SnipRectEmpty(v.clear) && v.outline && v.overlayAlpha) {
        const DesktopRect& c = v.clear;
        const uint32_t ink = p.accent & 0xffffffu, a = v.overlayAlpha;
        auto fill = [&](int x, int y, int w, int h, uint32_t color, uint32_t alpha) {
            const DesktopRect r = SnipIntersect(clip, {x, y, w, h});
            for (int yy = r.y; yy < r.y + r.h; ++yy) {
                uint32_t* row = out.pixels + uint64_t(yy) * out.stride;
                for (int xx = r.x; xx < r.x + r.w; ++xx) row[xx] = Mix(row[xx], color, alpha);
            }
        };
        // One pixel just outside the selection, so the capture never contains it.
        fill(c.x - 1, c.y - 1, c.w + 2, 1, ink, a);
        fill(c.x - 1, c.y + c.h, c.w + 2, 1, ink, a);
        fill(c.x - 1, c.y, 1, c.h, ink, a);
        fill(c.x + c.w, c.y, 1, c.h, ink, a);
        // Corner handles: small accent squares with a white core, on the corners.
        const int hs = int(v.style->M(5)) + 2;
        const int xs[] = {c.x - 1 - hs / 2, c.x + c.w - hs / 2}, ys[] = {c.y - 1 - hs / 2, c.y + c.h - hs / 2};
        if (c.w >= 2 * hs && c.h >= 2 * hs)
            for (int hy : ys)
                for (int hx : xs) {
                    fill(hx, hy, hs + 1, hs + 1, ink, a);
                    fill(hx + 1, hy + 1, hs - 1, hs - 1, 0xffffff, a);
                }
    }
    if (v.chrome)
        Element(frozen, out, clip, v, scratch, v.toolbar.hits.pill, v.toolbar.radius,
                [&](ChromeDisplayList& dl) { ChromeBuildSnipToolbar(v.toolbar, v.mode, v.hover, *v.style, dl); });
    if (v.label)
        Element(frozen, out, clip, v, scratch, v.labelBox.rect, v.labelBox.radius,
                [&](ChromeDisplayList& dl) { ChromeBuildSnipLabel(v.labelBox, *v.style, dl); });
}

// One source of the frozen desktop: an image placed at (x, y) in desktop
// coordinates (a head's front buffer, or the CPU desktop beneath them).
struct SnipPlacedImage {
    const uint32_t* pixels;
    uint32_t stride, width, height;
    int32_t x, y;
};

// Builds the frozen desktop (width x height, packed) from sources in order,
// each over the ones before it and clipped to the desktop. Pixels no source
// covers are black (the gaps between heads of different sizes, never a head).
inline void SnipComposeFrozen(uint32_t* out, uint32_t width, uint32_t height, const SnipPlacedImage* sources,
                              uint32_t count) {
    for (uint64_t i = 0; i < uint64_t(width) * height; ++i) out[i] = 0xff000000u;
    for (uint32_t n = 0; n < count; ++n) {
        const SnipPlacedImage& src = sources[n];
        if (!src.pixels) continue;
        const DesktopRect r = SnipIntersect({src.x, src.y, int(src.width), int(src.height)},
                                            {0, 0, int(width), int(height)});
        if (SnipRectEmpty(r)) continue;
        for (int y = r.y; y < r.y + r.h; ++y) {
            const uint32_t* from = src.pixels + uint64_t(y - src.y) * src.stride + uint32_t(r.x - src.x);
            uint32_t* to = out + uint64_t(y) * width + uint32_t(r.x);
            for (int x = 0; x < r.w; ++x) to[x] = from[x] | 0xff000000u;
        }
    }
}

// Area-averaged downscale of src's rect into dst (tw x th, packed).
inline void SnipDownscale(const SnipImage& src, const DesktopRect& rect, uint32_t* dst, uint32_t tw, uint32_t th) {
    if (!tw || !th || SnipRectEmpty(rect)) return;
    for (uint32_t ty = 0; ty < th; ++ty) {
        const uint32_t y0 = uint32_t(rect.y) + uint32_t(uint64_t(ty) * uint32_t(rect.h) / th);
        uint32_t y1 = uint32_t(rect.y) + uint32_t(uint64_t(ty + 1) * uint32_t(rect.h) / th);
        if (y1 <= y0) y1 = y0 + 1;
        for (uint32_t tx = 0; tx < tw; ++tx) {
            const uint32_t x0 = uint32_t(rect.x) + uint32_t(uint64_t(tx) * uint32_t(rect.w) / tw);
            uint32_t x1 = uint32_t(rect.x) + uint32_t(uint64_t(tx + 1) * uint32_t(rect.w) / tw);
            if (x1 <= x0) x1 = x0 + 1;
            // Sample at most 8 x 8 points per output pixel: enough for a thumbnail.
            const uint32_t sx = (x1 - x0 + 7) / 8, sy = (y1 - y0 + 7) / 8;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (uint32_t y = y0; y < y1 && y < src.height; y += sy)
                for (uint32_t x = x0; x < x1 && x < src.width; x += sx) {
                    const uint32_t c = src.pixels[uint64_t(y) * src.stride + x];
                    r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; ++n;
                }
            dst[ty * tw + tx] = n ? 0xff000000u | (r / n) << 16 | (g / n) << 8 | (b / n) : 0xff000000u;
        }
    }
}

} // namespace brook
