// Build-time check of the marker encoder/decoder: clean frames decode, a spliced frame is torn,
// a frame without markers is unreadable.
#include "pb.h"
#include <stdlib.h>
#include <string.h>

void pb_note(struct pb_stats *st, const char *fmt, ...) { (void)st; (void)fmt; }

int main(void)
{
    const uint32_t w = 1280, h = 720, cell = 8;
    const uint32_t d[4] = {0, 0, w, h};
    uint32_t *a = malloc((size_t)w * h * 4), *b = malloc((size_t)w * h * 4);
    int64_t fr[2 * MARKER_ROWS], lo, hi;
    const uint32_t frames[] = {0, 1, 255, 256, 65535, 0xabcdef, 0xffffff};
    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); ++i) {
        cpu_render(a, w, w, h, frames[i], d, cell);
        if (marker_decode((uint8_t *)a, (size_t)w * 4, w, h, cell, true, fr) != 2 * MARKER_ROWS) return 1;
        if (marker_classify(fr, 2 * MARKER_ROWS, &lo, &hi) != 0 || lo != (int64_t)frames[i]) return 2;
    }
    cpu_render(a, w, w, h, 41, d, cell);
    cpu_render(b, w, w, h, 42, d, cell);
    memcpy(a + (size_t)w * (h / 2), b + (size_t)w * (h / 2), (size_t)w * (h - h / 2) * 4); /* tear at h/2 */
    marker_decode((uint8_t *)a, (size_t)w * 4, w, h, cell, true, fr);
    if (marker_classify(fr, 2 * MARKER_ROWS, &lo, &hi) != 1 || lo != 41 || hi != 42) return 3;
    memset(a, 0x80, (size_t)w * h * 4);
    marker_decode((uint8_t *)a, (size_t)w * 4, w, h, cell, true, fr);
    if (marker_classify(fr, 2 * MARKER_ROWS, &lo, &hi) != 2) return 4;
    free(a);
    free(b);
    return 0;
}
