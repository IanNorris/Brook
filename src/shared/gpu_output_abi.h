#pragma once
#include <stdint.h>
// Allocate a zeroed, CPU-unmappable Intel PRIME buffer for an experimental
// GPU output. Returns a close-on-exec fd or a negative Linux error. This is
// an allocation primitive: it grants no display or presentation ownership.
#define BROOK_SYS_GPU_OUTPUT_ALLOC 0xB17
#define BROOK_GPU_OUTPUT_MAX_BYTES (64ull*1024ull*1024ull)
// Experimental offscreen handoff only. The session does not own scanout.
// ctl(op, argument, 0, 0, 0, 0): attach accepts 0 (default) or an explicit
// supported depth, detach uses 0; reserve
// takes a protected output fd and returns a positive ticket; observe returns
// 0 pending, 1 complete or 2 failed; release cancels or releases a ticket.
#define BROOK_SYS_GPU_HANDOFF_CTL 0xB18
#define BROOK_GPU_HANDOFF_ATTACH 1
#define BROOK_GPU_HANDOFF_DEFAULT_DEPTH 2
#define BROOK_GPU_HANDOFF_MAX_DEPTH 3
#define BROOK_GPU_HANDOFF_RESERVE 2
#define BROOK_GPU_HANDOFF_OBSERVE 3
#define BROOK_GPU_HANDOFF_RELEASE 4
#define BROOK_GPU_HANDOFF_DETACH 5
// One-shot diagnostic: copy a completed protected output to a rectangle of
// the OS-owned display, sample its four corners, then request a normal desktop
// repaint. The kernel retains display ownership; this is not desktop takeover.
#define BROOK_GPU_HANDOFF_PRESENT_PROBE 6
// Experimental, full-screen tracked frame. Suppresses software copies for a
// short fixed lease; expiry or owner exit restores the software compositor.
// The renderer must supply the whole desktop; no scanout ownership is given.
#define BROOK_GPU_HANDOFF_PRESENT_LEASE 7
// Experimental region batch, relative to an active full-frame lease. The
// caller must include every changed pixel; this interface does not derive
// damage and is not yet suitable for a general desktop renderer.
#define BROOK_GPU_HANDOFF_PRESENT_REGIONS 8
// Cancel only this owner's queued submission when a dependency is pending.
// Active or ready work is never cancelled; a proven never-submitted output
// is released. A failed release remains quarantined.
#define BROOK_GPU_HANDOFF_CANCEL_BLOCKED 9
// Owner-bound cancellation plus admission freeze, frozen-work bitmask, and
// explicit abort. The freeze persists through exit until owner cleanup.
#define BROOK_GPU_HANDOFF_RECOVERY_BEGIN 10
#define BROOK_GPU_HANDOFF_RECOVERY_STATUS 11
#define BROOK_GPU_HANDOFF_RECOVERY_ABORT 12
// Exists only in BROOK_GPU_BLOCKED_RECOVERY_TEST kernels.
#define BROOK_GPU_HANDOFF_TEST_BLOCK_NEXT 13
// Full-frame presentation without sampling display pixels or writing a reply.
// Query supported operations once so newer renderers can still use older
// kernels with the four-corner PRESENT_LEASE interface.
#define BROOK_GPU_HANDOFF_PRESENT_CAPS 14
#define BROOK_GPU_HANDOFF_PRESENT_FRAME 15
#define BROOK_GPU_PRESENT_CAP_FRAME 1
// Queue one presentation from a completed render ticket. The result uses
// the original ticket. Zero is pending, one is success, and one plus errno
// is a retired presentation failure. Negative errors reject the lookup.
#define BROOK_GPU_HANDOFF_QUEUE_FRAME 16
#define BROOK_GPU_HANDOFF_QUEUE_REGIONS 17
#define BROOK_GPU_HANDOFF_PRESENT_RESULT 18
#define BROOK_GPU_PRESENT_CAP_ASYNC 2
// Opt-in partial reservation: argument is the output fd and the next syscall
// argument is the last accepted ticket used as the damage baseline. Rejected
// if the baseline changed before reservation. Existing RESERVE is unchanged.
#define BROOK_GPU_HANDOFF_RESERVE_DEPENDENT 19
#define BROOK_GPU_PRESENT_CAP_DEPENDENT 4
// Zero-copy scanout (kernels built with BROOK_BDW_ZERO_COPY_SCANOUT; runtime
// gate "gpu zerocopy arm"). The renderer registers 3-4 of its protected
// outputs, each exactly the panel mode (3200x1800 XRGB8888, stride 12800),
// once per boot. Presents (regions or frame) whose ticket names a registered
// image then arm the display plane to it instead of copying; the renderer
// must keep every image complete (buffer age) and write only images in
// freeMask. Reserving an image the display may fetch fails. Without the gate
// the same presents use the normal copy, so the ring is always correct.
#define BROOK_GPU_PRESENT_CAP_SCANOUT 8
#define BROOK_GPU_HANDOFF_SCANOUT_REGISTER 20
#define BROOK_GPU_HANDOFF_SCANOUT_STATUS 21
/* A restarted renderer adopts the images its predecessor registered (the
 * kernel keeps one registration per boot): out = struct BrookGpuScanoutImages
 * with count, mode and fresh fds. -ENOENT none registered (register new
 * ones), -EPERM not the attached owner, -EBUSY an image is still in use. */
#define BROOK_GPU_HANDOFF_SCANOUT_ADOPT 22
/* Argument: an Intel PRIME fd. Returns 1 when its buffer failed on the GPU
 * (sticky: any job referencing it is refused), else 0. The compositor checks
 * a client's buffer before sampling it, so one failed client frame cannot
 * make the compositor's submission fail. */
#define BROOK_GPU_HANDOFF_BUFFER_FAILED 23
/* Version 1 client scanout. Only the attached renderer may present a
 * focused, opaque fullscreen offer from its authenticated provider socket.
 * A successful PRESENT queues work; STATUS identifies the buffers still
 * held by the kernel. LEAVE changes back to the last kernel desktop image.
 * An uncertain status requires retaining all held provider offers.
 */
#define BROOK_GPU_PRESENT_CAP_CLIENT_SCANOUT 16
#define BROOK_GPU_HANDOFF_CLIENT_SCANOUT_PRESENT 24
#define BROOK_GPU_HANDOFF_CLIENT_SCANOUT_STATUS 25
#define BROOK_GPU_HANDOFF_CLIENT_SCANOUT_LEAVE 26
#define BROOK_GPU_CLIENT_SCANOUT_VERSION 1
#define BROOK_GPU_CLIENT_SCANOUT_UNCERTAIN 1u
#define BROOK_GPU_CLIENT_SCANOUT_RESTORING 2u
struct BrookGpuClientScanoutPresent {
    uint32_t version, width, height, stride;
    uint32_t fourcc, tiling, window, reserved;
    int32_t primeFd, providerSocket;
    uint64_t incarnation, offer;
};
struct BrookGpuClientScanoutStatus {
    uint32_t version, flags;
    int32_t error;
    uint32_t reserved;
    uint64_t front, armed, queued, failedOffer, presents, latched, restores;
};
#define BROOK_GPU_SCANOUT_MAX_IMAGES 4
#define BROOK_GPU_SCANOUT_FOURCC_XRGB8888 0x34325258u
#define BROOK_GPU_SCANOUT_REGISTERED 1u
#define BROOK_GPU_SCANOUT_REQUESTED 2u
#define BROOK_GPU_SCANOUT_ACTIVE 4u
#define BROOK_GPU_SCANOUT_DISABLED 8u
struct BrookGpuScanoutImages {
    uint32_t count,width,height,stride,fourcc,reserved;
    int32_t fds[BROOK_GPU_SCANOUT_MAX_IMAGES];
};
struct BrookGpuScanoutStatus {
    uint32_t flags,images,freeMask,front,armed,queued,refusal,reserved;
    uint64_t sequence,presents,latched,missedVblanks;
};
#define BROOK_GPU_RECOVERY_QUEUED 1
#define BROOK_GPU_RECOVERY_ACTIVE 2
#define BROOK_GPU_RECOVERY_QUARANTINED 4
#define BROOK_GPU_RECOVERY_UNKNOWN 8
#define BROOK_GPU_RECOVERY_RETIRING 16
#define BROOK_GPU_RECOVERY_PREPARING 32
#define BROOK_GPU_PRESENT_MAX_REGIONS 32
struct BrookGpuPresentRegion {
    uint64_t offset;
    uint32_t x,y,width,height,stride,reserved;
};
struct BrookGpuPresentRegions {
    uint64_t ticket;
    uint32_t count,reserved;
    struct BrookGpuPresentRegion regions[BROOK_GPU_PRESENT_MAX_REGIONS];
};
struct BrookGpuPresentProbe {
    uint64_t ticket;
    uint32_t x,y,width,height,stride,reserved;
    uint32_t samples[4];
};
struct BrookGpuPresentFrame {
    uint64_t ticket;
    uint32_t width,height,stride,reserved;
};

// Serial NVIDIA Glass handoff. Only the initial-namespace boot renderer
// service can attach and present with the opt-in boot marker.
#define BROOK_GPU_HANDOFF_NV_ATTACH 40
#define BROOK_GPU_HANDOFF_NV_PRESENT 41
#define BROOK_GPU_HANDOFF_NV_DETACH 42
#define BROOK_GPU_HANDOFF_NV_FULLSCREEN_CAP 43
#define BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY 44
#define BROOK_GPU_HANDOFF_NV_REGIONAL_DRAW_CAP 45
#define BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL 46
#define BROOK_GPU_HANDOFF_NV_FULLSCREEN_HEAD_COPY 47
struct BrookGpuNvFullscreenCopy {
    uint64_t display, incarnation;
    int32_t primeFd, providerSocket;
    uint32_t window, width, height, stride;
};
struct BrookGpuNvFullscreenHeadCopy {
    struct BrookGpuNvFullscreenCopy copy;
    uint32_t output, reserved;
    uint64_t baseline; // the sibling heads must have accepted this regional frame
};
#define BROOK_GPU_NV_GLASS_MAX_WIDTH 8192u
#define BROOK_GPU_NV_GLASS_MAX_HEIGHT 4320u
static inline int BrookGpuNvGlassFrameFits(uint32_t width,uint32_t height)
{
    return width && height && width<=BROOK_GPU_NV_GLASS_MAX_WIDTH &&
        height<=BROOK_GPU_NV_GLASS_MAX_HEIGHT &&
        (uint64_t)width*height*4<=BROOK_GPU_OUTPUT_MAX_BYTES;
}
struct BrookGpuNvPresent {
    uint64_t display;
    int32_t fd;
    uint32_t width, height, stride; // stride in bytes; packed BGRA8
};

/* Optional ordinary full-frame refresh. Query replies with generation zero
 * when no request is pending. The echo is associated with one completed
 * renderer frame, and is not an acknowledgement of kernel scanout. */
#define BROOK_GPU_HANDOFF_NV_NEUTRAL_QUERY 74
#define BROOK_GPU_HANDOFF_NV_NEUTRAL_FRAME 75
/* Light present (T34): after a FULLSCREEN_*_COPY put the game on `output`,
 * compose and present only the other heads (regional rects confined to them).
 * The wire is struct BrookGpuNvDirectSibling with offer = 0; the kernel accepts
 * it only while `output` still shows that window's copy. Gated by the
 * BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT policy bit (or the boot copy flag). */
#define BROOK_GPU_HANDOFF_NV_FULLSCREEN_COPY_SIBLING 76
/* A positive QUERY result asks for an ordinary full frame, with no ticket. */
#define BROOK_GPU_NV_PRESENT_PROTECTED_REFRESH 1
struct BrookGpuNvNeutralQuery {
    uint64_t display, generation;
};
struct BrookGpuNvNeutralFrame {
    struct BrookGpuNvPresent frame;
    uint64_t generation;
};

struct BrookGpuNvRegionalPresent {
    struct BrookGpuNvPresent frame;
    uint64_t serial, base; // base is the last frame acknowledged to this renderer
    uint32_t x, y, width, height; // changed rectangle in desktop pixels
};
/* Per-output regional damage. REGIONAL_DRAW_CAP with arg RECTS returns 1 when
 * this op is available. Each rectangle is in desktop pixels; a head copies only
 * the union of the rectangles that touch it, so damage on one output never
 * widens another output's copy (a single bounding box across a two-head
 * desktop covered both heads with small updates on each). */
#define BROOK_GPU_HANDOFF_NV_PRESENT_REGIONAL_RECTS 48
#define BROOK_GPU_NV_REGIONAL_CAP_RECTS 1u
#define BROOK_GPU_NV_REGIONAL_MAX_RECTS 4u
struct BrookGpuNvRect { uint32_t x, y, width, height; };
struct BrookGpuNvRegionalRectsPresent {
    struct BrookGpuNvPresent frame;
    uint64_t serial, base;
    uint32_t count, reserved;
    struct BrookGpuNvRect rects[BROOK_GPU_NV_REGIONAL_MAX_RECTS];
};
/* Frame stamps (int30o): head flip completions, newest first never; records are
 * returned oldest first after `cursor` (in: the last record seen + 1, or 0; out:
 * the next cursor). completeNs is when the kernel saw the flip complete (LOADV
 * moved past the arm), armNs when the flip was armed, both CLOCK_MONOTONIC ns.
 * line is the head's raster line at detection (of vtotal, frameUs per frame);
 * serial is the Glass regional serial the slot held (0 = not a Glass frame or
 * not regional). dropped counts records overwritten before this read (the
 * kernel keeps 256 per head). head in: 0 or 1. */
#define BROOK_GPU_HANDOFF_NV_FLIP_LOG 49
#define BROOK_GPU_NV_FLIP_LOG_MAX 32u
struct BrookGpuNvFlipEvent {
    uint64_t completeNs, armNs, serial;
    uint32_t line, vtotal, frameUs, latUs, completes;
    int32_t slot;
};
struct BrookGpuNvFlipLog {
    uint64_t cursor;
    uint32_t head, capacity, count, dropped;
    struct BrookGpuNvFlipEvent events[BROOK_GPU_NV_FLIP_LOG_MAX];
};
/* Latest Glass head-0 flip, corrected to the measured raster blank start.
 * All timestamps are CLOCK_MONOTONIC microseconds. Boot provider only. */
#define BROOK_GPU_HANDOFF_NV_VBLANK_PHASE 50
#define BROOK_GPU_HANDOFF_NV_FULLSCREEN_BLOCK_COPY 52
/* Supervisor-only readiness query. 1 means all lit heads can reattach, 0 waits. */
#define BROOK_GPU_HANDOFF_NV_REARM_READY 53
/* Renderer policy operations use a separate matched wire from direct scanout.
 * This interface supplies transient requests and proof, not a kept setting. */
#define BROOK_GPU_HANDOFF_NV_GLASS_POLICY 70
#define BROOK_GPU_HANDOFF_NV_GLASS_LATCH_ACK 71
/* When FULL_CONTINUATION is negotiated, scalar a may carry a regional
 * serial for the complete frame. The kernel derives the full rectangle. */
#define BROOK_GPU_HANDOFF_NV_GLASS_POLICY_FRAME 72
#define BROOK_GPU_HANDOFF_NV_GLASS_POLICY_PARTIAL 73
#define BROOK_GPU_GLASS_POLICY_PARTIAL_VERSION 1u
#define BROOK_GPU_GLASS_POLICY_VERSION 1u
enum {
    BROOK_GPU_GLASS_POLICY_BLUR = 1, BROOK_GPU_GLASS_POLICY_LATCH = 2,
    BROOK_GPU_GLASS_POLICY_MASK = 3,
    /* Kernel reply in configured, never a request/input bit. */
    BROOK_GPU_GLASS_POLICY_FULL_CONTINUATION = 1u << 8,
    BROOK_GPU_GLASS_POLICY_CONTINUING = 1u << 9,
    BROOK_GPU_GLASS_POLICY_PARTIAL_CONTINUATION = 1u << 10,
};
enum {
    BROOK_GPU_GLASS_POLICY_IDLE, BROOK_GPU_GLASS_POLICY_PENDING,
    BROOK_GPU_GLASS_POLICY_OBSERVED, BROOK_GPU_GLASS_POLICY_REVERTING,
    BROOK_GPU_GLASS_POLICY_RESTORED, BROOK_GPU_GLASS_POLICY_FAILED,
};
struct BrookGpuGlassPolicy {
    uint64_t display, revision;
    uint32_t version, configured, phase, overrides, values, active, heads, loadv;
};
struct BrookGpuGlassLatchAck {
    uint64_t display, revision;
    uint32_t enabled, reserved;
};
struct BrookGpuGlassPolicyFrame {
    struct BrookGpuNvPresent frame;
    uint64_t revision;
    uint32_t drewBlur, reserved;
};

/* Complete rendering for these rectangles. The current-front witness is
 * separate from this frame's submission or regional repair serial. */
struct BrookGpuGlassPolicyPartial {
    struct BrookGpuNvRegionalRectsPresent regions;
    uint64_t revision;
    uint32_t blur, version;
};

/* The previous direct-scanout prototype used 53–58. Keep its wire disjoint. */
#define BROOK_GPU_HANDOFF_NV_DIRECT_CAP 64
#define BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT 65
#define BROOK_GPU_HANDOFF_NV_DIRECT_STATUS 66
#define BROOK_GPU_HANDOFF_NV_DIRECT_PRESENT_SIBLING 67
#define BROOK_GPU_HANDOFF_NV_DIRECT_POLICY 68
#define BROOK_GPU_HANDOFF_NV_DIRECT_REPLACEMENT 69
#define BROOK_GPU_NV_DIRECT_POLICY_VERSION 1u
enum BrookGpuNvDirectPhase {
    BROOK_GPU_NV_DIRECT_OFF, BROOK_GPU_NV_DIRECT_ON,
    BROOK_GPU_NV_DIRECT_DRAINING, BROOK_GPU_NV_DIRECT_UNCERTAIN,
};
struct BrookGpuNvDirectPolicy {
    uint64_t generation, display;
    uint32_t version, phase, provisioned, affectedHeads;
    uint32_t replacedAndRetiredHeads, heldHeads;
};
/* The current renderer submits a fresh full-desktop composition for this drain. */
struct BrookGpuNvDirectReplacement {
    struct BrookGpuNvPresent frame;
    uint64_t generation;
};
#define BROOK_GPU_NV_DIRECT_HOLDS 4u
#define BROOK_GPU_NV_DIRECT_HEADS 2u

/* A provider keeps the offer latched until its identity disappears from
 * STATUS. The kernel retains the backing through armed, front and retired
 * fetches. The regional sibling op explicitly preserves the direct head. */
struct BrookGpuNvDirectPresent {
    struct BrookGpuNvFullscreenHeadCopy head;
    uint64_t modifier, offer;
    int32_t fenceFd;
    uint32_t reserved;
};
struct BrookGpuNvDirectHeadStatus {
    uint64_t front, armed, queued;
    uint64_t held[BROOK_GPU_NV_DIRECT_HOLDS];
};
struct BrookGpuNvDirectStatus {
    struct BrookGpuNvDirectHeadStatus heads[BROOK_GPU_NV_DIRECT_HEADS];
    uint32_t uncertainHeads, reserved;
};
struct BrookGpuNvDirectSibling {
    struct BrookGpuNvRegionalRectsPresent regions;
    uint32_t output, window;
    uint64_t incarnation, offer;
};
struct BrookGpuNvFullscreenBlockCopy {
    struct BrookGpuNvFullscreenHeadCopy head;
    uint64_t modifier; // one uncompressed, zero-offset Turing block-linear plane
};
#define BROOK_GPU_HANDOFF_NV_IMPORT_CACHE 51 /* read the current renderer experiment switch */
struct BrookGpuNvVblankPhase {
    uint64_t observedUs, phaseUs;
    uint32_t periodUs, reserved;
};

/* Op 50 with a=1, c=d=0. b selects query (output) or acknowledge (input).
 * a=b=c=d=0 still transfers only the original 24-byte phase above. */
#define BROOK_GPU_NV_VBLANK_CLOCK_V1 1
#define BROOK_GPU_NV_VBLANK_CLOCK_QUERY 0
#define BROOK_GPU_NV_VBLANK_CLOCK_ACK 1
#define BROOK_GPU_NV_VBLANK_CLOCK_OFF 0
#define BROOK_GPU_NV_VBLANK_CLOCK_WAITING 1
#define BROOK_GPU_NV_VBLANK_CLOCK_READY 2
#define BROOK_GPU_NV_VBLANK_CLOCK_BUSY 3
struct BrookGpuNvVblankClock {
    uint64_t epoch, provider, display;
    uint32_t state, reserved;
    struct BrookGpuNvVblankPhase phase;
};
