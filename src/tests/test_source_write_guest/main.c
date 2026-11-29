// QEMU guest check of the VFB rewrite bracket a window owner uses
// (BROOK_SYS_WM_BEGIN_SOURCE_WRITE with the CURRENT and FORCE flags) on a booted desktop:
// argument rules, that an untagged publication ends the rewrite, and that pixels written
// inside the bracket reach the composed frame. The renderer-capture side of the gate is not
// reachable here (only an attached GPU renderer may capture layers); the host test
// test_source_write_gate covers that interleaving.
#define _GNU_SOURCE
#include "../../shared/brook_debug_frame.h"
#include "../../shared/gpu_window_source_abi.h"
#include "../../shared/wm_input_abi.h"
#include "../../shared/wm_window_state.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "SOURCE_WRITE_FAIL line=%d errno=%d\n", __LINE__, errno); return 1; } } while (0)
#define FAILS(call, error) (errno = 0, (call) == -1 && errno == (error))

struct window { uint32_t id, stride; uint32_t *pixels; };

static long begin(uint32_t id, uint64_t incarnation, long flags)
{
    return syscall(BROOK_SYS_WM_BEGIN_SOURCE_WRITE, id, incarnation, flags, 0, 0, 0);
}
static void fill(struct window *w, uint32_t colour)
{
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 64; ++x) w->pixels[y * w->stride + x] = colour;
}
static int wait_frame(long token, struct BrookDebugFrameInfo *info)
{
    for (unsigned i = 0; i < 400; ++i) {
        if (syscall(BROOK_SYS_DEBUG_FRAME, 1, token, info, sizeof(*info), 0, 0) != 0) return 0;
        if (info->state != 1) return info->state == 2;
        usleep(25000);
    }
    return 0;
}
// The colour at the centre of the client area in a fresh composed frame, or 0.
static uint32_t shown(const struct BrookWindowState *state)
{
    const long token = syscall(BROOK_SYS_DEBUG_FRAME, 0, 0, 0, 0, 0, 0);
    struct BrookDebugFrameInfo info = {0};
    uint32_t pixel = 0;
    if (token <= 0) return 0;
    if (wait_frame(token, &info) && state->client_x >= 0 && state->client_y >= 0 &&
        (uint64_t)state->client_x + state->width / 2 < info.width &&
        (uint64_t)state->client_y + state->height / 2 < info.height) {
        const uint64_t offset = (((uint64_t)state->client_y + state->height / 2) * info.stride +
                                 (uint64_t)state->client_x + state->width / 2) * sizeof(uint32_t);
        if (syscall(BROOK_SYS_DEBUG_FRAME, 2, token, &pixel, sizeof(pixel), offset, 0) != sizeof(pixel)) pixel = 0;
    }
    (void)syscall(BROOK_SYS_DEBUG_FRAME, 3, token, 0, 0, 0, 0);
    return pixel & 0x00ffffff;
}

int main(void)
{
    struct window w = {0};
    CHECK(syscall(506, 64, 64, "source-write", &w, 1, 0) == 0);
    CHECK(w.id && w.pixels);
    struct BrookWindowState state = {0};
    CHECK(syscall(BROOK_SYS_WM_WINDOW_STATE, w.id, 0, &state, sizeof(state), 0, 0) == 0);
    CHECK(syscall(BROOK_SYS_WM_PLACE_WINDOW, w.id, state.incarnation, 300, 200, 0, 0) == 0);
    CHECK(syscall(BROOK_SYS_WM_WINDOW_STATE, w.id, state.incarnation, &state, sizeof(state), 0, 0) == 0);

    // Argument rules.
    CHECK(FAILS(begin(w.id, 0, 0), EINVAL));                                     // no identity, no CURRENT
    CHECK(FAILS(begin(w.id, state.incarnation, BROOK_WM_SOURCE_WRITE_CURRENT), EINVAL));
    CHECK(FAILS(begin(w.id, 0, 4), EINVAL));                                     // unknown flag
    CHECK(FAILS(begin(w.id, state.incarnation + 1, 0), ESTALE));
    CHECK(FAILS(begin(w.id + 100, 0, BROOK_WM_SOURCE_WRITE_CURRENT), ENOENT));

    // An untagged owner: begin, rewrite, publish. A second begin of the same rewrite is refused;
    // the publication ends it.
    static const uint32_t colours[] = {0xff2040e0, 0xffe04020, 0xff20e040};
    for (unsigned round = 0; round < 3; ++round) {
        const long flags = BROOK_WM_SOURCE_WRITE_CURRENT | (round == 2 ? BROOK_WM_SOURCE_WRITE_FORCE : 0);
        CHECK(begin(w.id, 0, flags) == 0);
        CHECK(FAILS(begin(w.id, 0, BROOK_WM_SOURCE_WRITE_CURRENT), EBUSY));
        fill(&w, colours[round]);
        CHECK(syscall(508, w.id, 0, 0, 0, 0, 0) == 0);
        uint32_t seen = 0;
        for (unsigned attempt = 0; attempt < 100 && seen != (colours[round] & 0x00ffffff); ++attempt) {
            seen = shown(&state);
            if (seen != (colours[round] & 0x00ffffff)) usleep(25000);
        }
        if (seen != (colours[round] & 0x00ffffff)) fprintf(stderr, "round %u shows %06x\n", round, seen);
        CHECK(seen == (colours[round] & 0x00ffffff));
    }
    // The identity form still works, and a rewrite that is never published does not wedge the
    // window: the next publication (no begin) clears it.
    CHECK(begin(w.id, state.incarnation, 0) == 0);
    fill(&w, 0xff101010);
    CHECK(syscall(508, w.id, 0, 0, 0, 0, 0) == 0);
    CHECK(begin(w.id, 0, BROOK_WM_SOURCE_WRITE_CURRENT) == 0);
    CHECK(syscall(508, w.id, 0, 0, 0, 0, 0) == 0);
    fprintf(stderr, "SOURCE_WRITE_PASS rounds=3\n");
    return 0;
}
