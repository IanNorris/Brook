#ifndef BROOK_SURFACE_BLIT_H
#define BROOK_SURFACE_BLIT_H
/* CPU scene composition kernels for waylandd.
 *
 * Bit-exact replacements for the original per-pixel loop in surface_render:
 *     out = pixel_over(src[brook_geometry_pixel(g,x,y)], out)
 * That loop paid two 64-bit divisions per destination pixel for the nearest
 * sample and a division by 255 per channel for the blend. Here:
 *   - brook_geometry_pixel is separable (one source axis follows x, the other
 *     follows y, for every transform), so the sample offsets are computed once
 *     per column and once per row of each draw;
 *   - (t+127)/255 is replaced by an exact shift form (proved exhaustively in
 *     surface-blit-test.c);
 *   - opaque sources (XRGB snapshots carry alpha 0xff) and the first layer
 *     over the cleared composite reduce to copies, and an unscaled identity
 *     draw copies whole rows.
 * Pure functions with no waylandd state, so the host test can compare them
 * against the original implementation. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "surface-geometry.h"

struct brook_damage {
    int64_t x0, y0, x1, y1;
};

static inline int brook_damage_empty(struct brook_damage r) {
    return r.x0 >= r.x1 || r.y0 >= r.y1;
}

static inline void brook_damage_add(struct brook_damage *r, struct brook_damage add) {
    if (brook_damage_empty(add)) return;
    if (brook_damage_empty(*r)) { *r = add; return; }
    if (add.x0 < r->x0) r->x0 = add.x0;
    if (add.y0 < r->y0) r->y0 = add.y0;
    if (add.x1 > r->x1) r->x1 = add.x1;
    if (add.y1 > r->y1) r->y1 = add.y1;
}

static inline struct brook_damage brook_damage_clip(struct brook_damage r, uint32_t w, uint32_t h) {
    if (r.x0 < 0) r.x0 = 0;
    if (r.y0 < 0) r.y0 = 0;
    if (r.x1 > w) r.x1 = w;
    if (r.y1 > h) r.y1 = h;
    return r;
}

/* Project damage for an untransformed full-buffer view, rounding outwards.
 * The optional halo covers both taps of the shrink filter. */
static inline struct brook_damage brook_damage_scale(struct brook_damage r,
        uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, int halo) {
    if (brook_damage_empty(r)) return (struct brook_damage){0};
    r = brook_damage_clip((struct brook_damage){r.x0-halo,r.y0-halo,r.x1+halo,r.y1+halo}, sw, sh);
    if (brook_damage_empty(r)) return (struct brook_damage){0};
    return (struct brook_damage){r.x0*dw/sw, r.y0*dh/sh,
        (r.x1*dw+sw-1)/sw, (r.y1*dh+sh-1)/sh};
}

/* floor((t+127)/255) for 0 <= t <= 255*255. */
static inline uint32_t brook_div255_round(uint32_t t) {
    t += 128;
    return (t + (t >> 8)) >> 8;
}
static inline uint32_t brook_pixel_over_fast(uint32_t src, uint32_t dst) {
    const uint32_t a = src >> 24;
    if (a == 255) return src;
    if (!a) return dst;
    const uint32_t inv = 255 - a;
    /* Two channels per 32-bit word in 16-bit lanes. Per lane t <= 65153 and
     * t + (t >> 8) <= 65407, so no lane carries into the next; the result is
     * brook_div255_round of each channel (exhaustively checked in the test). */
    uint32_t rb = (dst & 0x00ff00ffu) * inv + 0x00800080u;
    uint32_t ag = ((dst >> 8) & 0x00ff00ffu) * inv + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
    ag = ((ag + ((ag >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
    /* Saturating add of the source channels (lanes <= 510). */
    rb += src & 0x00ff00ffu;
    ag += (src >> 8) & 0x00ff00ffu;
    uint32_t m = rb & 0x01000100u; rb = (rb | (m - (m >> 8))) & 0x00ff00ffu;
    m = ag & 0x01000100u; ag = (ag | (m - (m >> 8))) & 0x00ff00ffu;
    return rb | (ag << 8);
}

/* FORCE_ALPHA: an ARGB source whose opaque region covers the surface
 * (wl_surface.set_opaque_region). Like other compositors, ignore its alpha:
 * copy the colour channels and write alpha 255, so a client that leaves
 * alpha < 255 in its framebuffer (a GL game's blend effects) never makes
 * the window see-through. */
enum {
    BROOK_BLIT_OPAQUE = 1, BROOK_BLIT_DST_CLEAR = 2, BROOK_BLIT_FORCE_ALPHA = 4,
    BROOK_BLIT_FILTER_SHRINK = 8
};

struct brook_filter_tap { uint32_t first, second, weight; };

static inline struct brook_filter_tap brook_filter_axis(uint32_t position, uint32_t output,
        uint32_t start, uint32_t length, uint32_t extent, uint32_t stride, int reverse) {
    const uint64_t denominator = 2u * output;
    uint64_t numerator = denominator * start + (2ull * position + 1) * length;
    if (reverse) {
        numerator = denominator * extent * 256 - numerator;
        start = extent * 256 - start - length;
    }
    const uint32_t point = (uint32_t)(numerator / denominator);
    if (length <= output * 256) {
        const uint32_t pixel = (point >> 8) < extent ? (point >> 8) : extent - 1;
        return (struct brook_filter_tap){pixel * stride, pixel * stride, 0};
    }
    // Texel indices refer to their centers. Clamp both taps to the crop,
    // rather than sampling adjacent graphics outside a viewport.
    const uint32_t lo = start >> 8, hi = (start + length - 1) >> 8;
    const int32_t center = (int32_t)point - 128;
    const uint32_t index = center > 0 ? (uint32_t)center >> 8 : 0;
    if (center <= (int32_t)(lo * 256)) return (struct brook_filter_tap){lo * stride, lo * stride, 0};
    if (index >= hi) return (struct brook_filter_tap){hi * stride, hi * stride, 0};
    return (struct brook_filter_tap){index * stride, (index + 1) * stride, (uint32_t)center & 255};
}

static inline uint32_t brook_pixel_lerp(uint32_t first, uint32_t second, uint32_t weight) {
    const uint32_t mask = 0x00ff00ffu, inv = 256 - weight;
    const uint32_t rb = (first & mask) * inv + (second & mask) * weight + 0x00800080u;
    const uint32_t ag = ((first >> 8) & mask) * inv + ((second >> 8) & mask) * weight + 0x00800080u;
    return ((rb >> 8) & mask) | (ag & 0xff00ff00u);
}

// Bilinear on shrinking axes. Other axes keep their nearest pixels, and
// blending happens in premultiplied space before the usual VFB conversion.
static int brook_blit_shrink(uint32_t *dst, uint32_t dw, const struct brook_geometry *g,
        const uint32_t *pixels, uint32_t bw, uint32_t bh, int64_t dx, int64_t dy,
        uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, unsigned flags) {
    const size_t cols = x1 - x0, rows = y1 - y0;
    struct brook_filter_tap stackCols[1024], stackRows[1024];
    struct brook_filter_tap *col = cols <= 1024 ? stackCols : malloc(cols * sizeof(*col));
    struct brook_filter_tap *row = rows <= 1024 ? stackRows : malloc(rows * sizeof(*row));
    const int ok = col && row;
    if (ok) {
        const unsigned rotation = g->transform & 3;
        const int swap = rotation & 1;
        const int reverseX = (rotation == 1 || rotation == 2) ^ !!(g->transform & 4);
        const int reverseY = rotation >= 2;
        for (size_t i = 0; i < cols; ++i)
            col[i] = brook_filter_axis(x0 + (uint32_t)i, g->w, g->sx, g->sw,
                                      swap ? bh : bw, swap ? bw : 1, reverseX);
        for (size_t j = 0; j < rows; ++j)
            row[j] = brook_filter_axis(y0 + (uint32_t)j, g->h, g->sy, g->sh,
                                      swap ? bw : bh, swap ? 1 : bw, reverseY);
        for (size_t j = 0; j < rows; ++j) {
            uint32_t *out = dst + (size_t)(dy + y0 + (int64_t)j) * dw + (size_t)(dx + x0);
            const uint32_t *first = pixels + row[j].first, *second = pixels + row[j].second;
            for (size_t i = 0; i < cols; ++i) {
                uint32_t src = brook_pixel_lerp(first[col[i].first], first[col[i].second], col[i].weight);
                if (row[j].weight) {
                    const uint32_t low = brook_pixel_lerp(second[col[i].first], second[col[i].second],
                                                         col[i].weight);
                    src = brook_pixel_lerp(src, low, row[j].weight);
                }
                if (flags & BROOK_BLIT_FORCE_ALPHA) out[i] = src | 0xff000000u;
                else if (flags & BROOK_BLIT_OPAQUE) out[i] = src;
                else if (flags & BROOK_BLIT_DST_CLEAR) out[i] = (src >> 24) ? src : 0;
                else out[i] = brook_pixel_over_fast(src, out[i]);
            }
        }
    }
    if (col != stackCols) free(col);
    if (row != stackRows) free(row);
    return ok;
}

/* Composite one draw into `dst` (dst_w x dst_h, stride dst_w). `physical` is
 * the view geometry with w/h already multiplied by the output scale; (dx,dy)
 * the scaled destination origin. Flags: OPAQUE when every source pixel has
 * alpha 255, DST_CLEAR when the covered destination is still all zero.
 * Returns 0 only on allocation failure (nothing written in that case). */
static int brook_blit_draw_clipped(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
                           const struct brook_geometry *physical, const uint32_t *pixels,
                           uint32_t bw, uint32_t bh, int64_t dx, int64_t dy, unsigned flags,
                           const struct brook_damage *clip, uint64_t *shrink_pixels) {
    if (shrink_pixels) *shrink_pixels=0;
    int64_t x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0, x1 = physical->w, y1 = physical->h;
    if (dx + x1 > dst_w) x1 = (int64_t)dst_w - dx;
    if (dy + y1 > dst_h) y1 = (int64_t)dst_h - dy;
    if (clip) {
        if (x0 < clip->x0-dx) x0 = clip->x0-dx;
        if (y0 < clip->y0-dy) y0 = clip->y0-dy;
        if (x1 > clip->x1-dx) x1 = clip->x1-dx;
        if (y1 > clip->y1-dy) y1 = clip->y1-dy;
    }
    if (x1 <= x0 || y1 <= y0) return 1;
    if ((flags & BROOK_BLIT_FILTER_SHRINK) &&
        (physical->sw > physical->w * 256 || physical->sh > physical->h * 256)) {
        const int ok=brook_blit_shrink(dst, dst_w, physical, pixels, bw, bh, dx, dy,
                                      (uint32_t)x0, (uint32_t)y0, (uint32_t)x1, (uint32_t)y1, flags);
        if (ok && shrink_pixels) *shrink_pixels=(uint64_t)(x1-x0)*(uint64_t)(y1-y0);
        return ok;
    }
    const size_t cols = (size_t)(x1 - x0), rows = (size_t)(y1 - y0);
    size_t stackCols[1024], stackRows[1024];
    size_t *colOff = cols <= 1024 ? stackCols : malloc(cols * sizeof(size_t));
    size_t *rowOff = rows <= 1024 ? stackRows : malloc(rows * sizeof(size_t));
    if (!colOff || !rowOff) {
        if (colOff && colOff != stackCols) free(colOff);
        if (rowOff && rowOff != stackRows) free(rowOff);
        return 0;
    }
    const int swapped = physical->transform & 1;
    int contiguous = !physical->transform;
    for (size_t i = 0; i < cols; ++i) {
        uint32_t px, py;
        brook_geometry_pixel(physical, bw, bh, (uint32_t)(x0 + (int64_t)i), 0, &px, &py);
        colOff[i] = swapped ? (size_t)py * bw : px;
        if (i && colOff[i] != colOff[i - 1] + 1) contiguous = 0;
    }
    for (size_t j = 0; j < rows; ++j) {
        uint32_t px, py;
        brook_geometry_pixel(physical, bw, bh, 0, (uint32_t)(y0 + (int64_t)j), &px, &py);
        rowOff[j] = swapped ? px : (size_t)py * bw;
    }
    for (size_t j = 0; j < rows; ++j) {
        uint32_t *out = dst + (size_t)(dy + y0 + (int64_t)j) * dst_w + (size_t)(dx + x0);
        const uint32_t *src = pixels + rowOff[j];
        if (contiguous) {
            const uint32_t *s = src + colOff[0];
            if (flags & BROOK_BLIT_FORCE_ALPHA)
                for (size_t i = 0; i < cols; ++i) out[i] = s[i] | 0xff000000u;
            else if (flags & BROOK_BLIT_OPAQUE) memcpy(out, s, cols * 4);
            else if (flags & BROOK_BLIT_DST_CLEAR)
                for (size_t i = 0; i < cols; ++i) out[i] = (s[i] >> 24) ? s[i] : 0;
            else for (size_t i = 0; i < cols; ++i) out[i] = brook_pixel_over_fast(s[i], out[i]);
        } else if (flags & BROOK_BLIT_FORCE_ALPHA) {
            for (size_t i = 0; i < cols; ++i) out[i] = src[colOff[i]] | 0xff000000u;
        } else if (flags & BROOK_BLIT_OPAQUE) {
            for (size_t i = 0; i < cols; ++i) out[i] = src[colOff[i]];
        } else if (flags & BROOK_BLIT_DST_CLEAR) {
            for (size_t i = 0; i < cols; ++i) { const uint32_t s = src[colOff[i]]; out[i] = (s >> 24) ? s : 0; }
        } else {
            for (size_t i = 0; i < cols; ++i) out[i] = brook_pixel_over_fast(src[colOff[i]], out[i]);
        }
    }
    if (colOff != stackCols) free(colOff);
    if (rowOff != stackRows) free(rowOff);
    return 1;
}

static inline int brook_blit_draw(uint32_t *dst, uint32_t dst_w, uint32_t dst_h,
        const struct brook_geometry *g, const uint32_t *pixels, uint32_t bw, uint32_t bh,
        int64_t dx, int64_t dy, unsigned flags) {
    return brook_blit_draw_clipped(dst, dst_w, dst_h, g, pixels, bw, bh, dx, dy, flags, NULL, NULL);
}

/* Straight-alpha conversion of a premultiplied composite row (the original
 * pixel_straight), with opaque and transparent pixels on the fast branch. */
/* floor(n/a) == (n * ceil(2^32/a)) >> 32 exactly for n < 2^16, a <= 255:
 * the reciprocal's error is below a, so n*error < 2^24 never reaches 2^32. */
static const uint64_t *brook_straight_recip(void) {
    static uint64_t table[256];
    if (!table[1]) for (uint32_t a = 1; a < 256; ++a) table[a] = ((1ull << 32) + a - 1) / a;
    return table;
}
static inline uint32_t brook_pixel_straight_fast(uint32_t px) {
    const uint32_t a = px >> 24;
    if (a == 255) return px;
    if (!a) return 0;
    const uint64_t r = brook_straight_recip()[a];
    uint32_t out = px & 0xff000000u;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        uint32_t v = (uint32_t)(((uint64_t)(((px >> shift) & 255) * 255 + a / 2) * r) >> 32);
        out |= (v > 255 ? 255 : v) << shift;
    }
    return out;
}
static void brook_straight_rows(uint32_t *dst, size_t dst_stride, const uint32_t *src, size_t src_stride,
                                uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t *out = dst + (size_t)y * dst_stride;
        const uint32_t *in = src + (size_t)y * src_stride;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t p = in[x];
            out[x] = (p >> 24) == 255 ? p : brook_pixel_straight_fast(p);
        }
    }
}

/* A single aligned, untransformed source crop covers the entire destination.
 * It already supplies the final premultiplied pixels, so there is no need for
 * a cleared composite or a second pass through that composite. */
static inline const uint32_t *brook_native_crop(const struct brook_geometry *g,
        const uint32_t *pixels, uint32_t bw, uint32_t bh, uint32_t scale,
        uint32_t w, uint32_t h) {
    if (!pixels || !w || !h || g->transform || ((g->sx | g->sy) & 255) ||
        (uint64_t)g->w * scale != w || (uint64_t)g->h * scale != h ||
        g->sw != (uint64_t)w * 256 || g->sh != (uint64_t)h * 256) return NULL;
    const uint32_t x = g->sx / 256, y = g->sy / 256;
    if (x >= bw || y >= bh || w > bw - x || h > bh - y) return NULL;
    return pixels + (size_t)y * bw + x;
}

/* opaque: 0 converts premultiplied alpha, 1 copies (every source alpha is
 * already 255), BROOK_BLIT_FORCE_ALPHA copies with alpha forced to 255. */
static inline void brook_publish_native_rows(uint32_t *dst, size_t dst_stride,
        const uint32_t *src, size_t src_stride, uint32_t w, uint32_t h, int opaque) {
    if (!opaque) {
        brook_straight_rows(dst, dst_stride, src, src_stride, w, h);
        return;
    }
    if (opaque == BROOK_BLIT_FORCE_ALPHA) {
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t *out = dst + (size_t)y * dst_stride;
            const uint32_t *in = src + (size_t)y * src_stride;
            for (uint32_t x = 0; x < w; ++x) out[x] = in[x] | 0xff000000u;
        }
        return;
    }
    if (src_stride == w && dst_stride == w) {
        memcpy(dst, src, (size_t)w * h * 4);
        return;
    }
    for (uint32_t y = 0; y < h; ++y)
        memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, (size_t)w * 4);
}
#endif
