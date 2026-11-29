// Frame-number markers and the CPU reference renderer. Layout matches content.comp.
#include "pb.h"
#include <string.h>

uint32_t marker_word(uint32_t f)
{
    f &= 0xffffffu;
    const uint32_t check = (((f & 0xffu) + ((f >> 8) & 0xffu) + ((f >> 16) & 0xffu)) ^ 0xa5u) & 0xffu;
    return (f << 8) | check;
}

bool marker_check(uint32_t word, uint32_t *frame)
{
    const uint32_t f = word >> 8;
    if (marker_word(f) != word) return false;
    *frame = f;
    return true;
}

uint32_t marker_row_y(uint32_t k, uint32_t height, uint32_t cell)
{
    const uint32_t y = k == 4 ? height - cell : (height * k) / 4;
    return (y / cell) * cell;
}

uint32_t marker_left_x(uint32_t cell) { return cell; }

uint32_t marker_right_x(uint32_t width, uint32_t cell) { return width >= 68 * cell ? width - 33 * cell : 0; }

/* Luminance of a BGRX pixel, 0..255. */
static unsigned luma(const uint8_t *p) { return (p[0] + 2u * p[1] + p[2]) / 4u; }

static int64_t decode_one(const uint8_t *px, size_t stride, uint32_t w, uint32_t h, uint32_t bx, uint32_t by,
                          uint32_t cell)
{
    if (by + cell > h || bx + 32 * cell > w) return -1;
    uint32_t word = 0;
    for (uint32_t i = 0; i < MARKER_BITS; ++i) {
        const uint32_t x = bx + i * cell + cell / 2, y = by + cell / 2;
        const unsigned l = luma(px + (size_t)y * stride + (size_t)x * 4);
        if (l > 96 && l < 160) return -1; /* neither black nor white: not a marker */
        word = (word << 1) | (l >= 128);
    }
    uint32_t frame;
    return marker_check(word, &frame) ? (int64_t)frame : -1;
}

int marker_decode(const uint8_t *px, size_t stride, uint32_t w, uint32_t h, uint32_t cell, bool right,
                  int64_t frames[2 * MARKER_ROWS])
{
    int valid = 0;
    const uint32_t rx = marker_right_x(w, cell);
    for (uint32_t k = 0; k < MARKER_ROWS; ++k) {
        const uint32_t y = marker_row_y(k, h, cell);
        frames[k] = decode_one(px, stride, w, h, marker_left_x(cell), y, cell);
        frames[MARKER_ROWS + k] = right && rx ? decode_one(px, stride, w, h, rx, y, cell) : -1;
        valid += frames[k] >= 0;
        valid += frames[MARKER_ROWS + k] >= 0;
    }
    return valid;
}

int marker_classify(const int64_t *frames, int n, int64_t *lo, int64_t *hi)
{
    int64_t a = -1, b = -1;
    int valid = 0;
    for (int i = 0; i < n; ++i) {
        if (frames[i] < 0) continue;
        if (a < 0 || frames[i] < a) a = frames[i];
        if (b < 0 || frames[i] > b) b = frames[i];
        ++valid;
    }
    *lo = a;
    *hi = b;
    if (valid < 2) return 2;
    return a == b ? 0 : 1;
}

void cpu_render(uint32_t *dst, uint32_t stride_px, uint32_t w, uint32_t h, uint32_t f, const uint32_t d[4],
                uint32_t cell)
{
    const uint32_t x1 = d[0] + d[2], y1 = d[1] + d[3];
    for (uint32_t y = d[1]; y < y1 && y < h; ++y) {
        uint32_t *row = dst + (size_t)y * stride_px;
        const uint32_t g = ((y + f * 2u) & 0xffu) << 8;
        for (uint32_t x = d[0]; x < x1 && x < w; ++x)
            row[x] = 0xff000000u | (((x + f * 4u) & 0xffu) << 16) | g | ((x ^ y ^ f) & 0xffu);
    }
    const uint32_t word = marker_word(f), rx = marker_right_x(w, cell);
    for (uint32_t k = 0; k < MARKER_ROWS; ++k) {
        const uint32_t ry = marker_row_y(k, h, cell);
        for (uint32_t y = ry; y < ry + cell && y < h; ++y) {
            uint32_t *row = dst + (size_t)y * stride_px;
            for (uint32_t i = 0; i < MARKER_BITS; ++i) {
                const uint32_t v = (word >> (31 - i)) & 1 ? 0xffffffffu : 0xff000000u;
                for (uint32_t c = 0; c < cell; ++c) {
                    row[marker_left_x(cell) + i * cell + c] = v;
                    if (rx) row[rx + i * cell + c] = v;
                }
            }
        }
    }
}
