#pragma once
/* Per-layer quad compositor: draws a QuadPlan (quad_plan.h) into a linear
 * output, one pixel-aligned rectangle per draw, with push-constant layer
 * parameters and the hardware sampler for integer upscales.
 *
 * Blending is exact (bit-identical to composite.comp): translucent layers
 * read the destination as an input attachment, with a by-region barrier
 * between layers; opaque and base layers write without reading. The Intel
 * UNORM8 blend unit rounds differently on some translucent pixels, so
 * fixed-function blending is only an opt-in (BROOK_RENDER_QUAD_FIXED_BLEND).
 *
 * Imports of renderer-owned buffers (cache=1) persist across submissions:
 * the image, view, descriptor set and, for the output, the framebuffer are
 * keyed by the buffer's dev/inode, size and layout and pinned with a
 * duplicate fd. Entries unused for about two seconds of frames are dropped. Other
 * sources (producer-offered buffers) are imported for one submission.
 *
 * Device and queue remain caller-owned; the device needs dma-buf import and,
 * for producer fences, sync-file semaphore import. One instance owns at
 * most one pending frame. Every source and the output must stay valid and
 * unchanged until poll() returns COMPLETE; on UNCERTAIN retain everything
 * through recovery. */
#include "renderer.h"
#include "graphics_pass.h"
#include "quad_plan.h"
#include "quad_backdrop.h"
#include <vulkan/vulkan.h>

typedef struct BrookVkQuadPass BrookVkQuadPass;
struct SnowPassFrame;
int brook_vk_quad_pass_enable_snow(BrookVkQuadPass *);
int brook_vk_quad_pass_set_snow(BrookVkQuadPass *,const struct SnowPassFrame *);
/* On the optimal-output path an immutable source keeps its uploaded texels
 * across frames. Its contents must stay fixed for this fd's lifetime. */
enum { BROOK_VK_QUAD_SOURCE_IMMUTABLE=2, BROOK_VK_QUAD_SOURCE_SHARED=3 };
struct BrookVkQuadSource { struct BrookVkGraphicsBuffer buffer; int cache; };
struct BrookVkQuadStats {
    uint64_t imports,cacheHits,evictions,submits,targetEvictions;
    uint64_t sharedImports,sharedHits;
    /* Optimal-output frames submitted per output mode (copy, direct, blit; quad_pass.c
     * quad_output_mode), and outputs that could not be rendered in place (those frames copy). */
    uint64_t outputFrames[3],directRefused;
};
/* Retire a cached upload when the renderer closes its source BO. */
void brook_vk_quad_pass_forget_source(BrookVkQuadPass *,int fd);
/* Release idle shared imports once the last submission has retired. */
void brook_vk_quad_pass_trim_shared(BrookVkQuadPass *,uint64_t nowNs);
/* Mesa hasvk (softpin, Gen8) adds the BO of every live VkDeviceMemory of the
 * device to each execbuffer, not only the ones the batch uses. A cached
 * import of another zero-copy ring image therefore makes every later job
 * reference that image, which the kernel refuses when another handoff ticket
 * holds it ("job references the outputs of two handoff tickets"), and Mesa
 * reports the device lost. With output.cache=0 the target is imported for
 * the frame only and any cached render-target import is dropped first.
 * Writes the identities (inode) of live imports usable as render targets;
 * returns their count (diagnostics). */
unsigned brook_vk_quad_pass_target_imports(const BrookVkQuadPass *,uint64_t *inodes,unsigned max);

BrookVkQuadPass *brook_vk_quad_pass_create(VkPhysicalDevice,VkDevice,VkQueue,uint32_t queueFamily);
/* Upload pitch-linear DMA-BUF sources into optimal device-local sampled
 * images and copy the optimal render target back to a pitch-linear DMA-BUF.
 * Requires a single region covering the full frame. The caller must hold and exclude the output from
 * reuse until both Vulkan and the external consumer have completed. */
BrookVkQuadPass *brook_vk_quad_pass_create_optimal_output(VkPhysicalDevice,VkDevice,VkQueue,uint32_t queueFamily);
/* The device enabled VK_EXT_image_drm_format_modifier: sources with a
 * nonzero buffer.modifier (Intel X/Y tiled) may be imported. Default off. */
void brook_vk_quad_pass_set_modifiers(BrookVkQuadPass *,int enabled);
/* Pins the optimal-output frame's output mode (0 copy, 1 direct, 2 blit; see
 * BrookVkQuadFrameTiming), or with -1 returns it to the /tmp and /etc markers and
 * BROOK_RENDER_NV_OUTPUT. A mode the output cannot use still falls back to copy. */
void brook_vk_quad_pass_force_output_mode(BrookVkQuadPass *,int mode);
/* A partial optimal-output plan copies only its bounds. The caller must
 * retain valid pixels outside those bounds in the external output. */
void brook_vk_quad_pass_enable_regional_output(BrookVkQuadPass *);
/* DRM format modifiers of the next submit's sources (0 = linear), by
 * source index. Cleared by each submit. 0 if modifiers are not enabled. */
int brook_vk_quad_pass_set_source_modifiers(BrookVkQuadPass *,const uint64_t *modifiers,size_t count);
/* scene: header and layer words; sources: one per scene layer (only layers
 * the plan draws are imported; others may have fd -1). The output must be
 * distinct from every source, have offset 0 and the scene's size. Rejects
 * (without side effects) anything it cannot draw exactly. */
BrookVkResult brook_vk_quad_pass_submit(BrookVkQuadPass *,const uint32_t *scene,size_t words,
        const struct BrookVkQuadSource *sources,size_t count,const struct BrookVkQuadSource *output,
        const struct QuadPlan *plan);
/* Optional atlas for glass draws; uses the same submission and fences. */
BrookVkResult brook_vk_quad_pass_submit_backdrop(BrookVkQuadPass *,const uint32_t *scene,size_t words,
        const struct BrookVkQuadSource *sources,size_t count,const struct BrookVkQuadSource *output,
        const struct QuadPlan *plan,const struct QuadBackdrop *,const struct QuadRect *holes);
int brook_vk_quad_pass_enable_backdrop(BrookVkQuadPass *);
/* Rain on glass (quad.frag glass_rain()) for the following submits: time in
 * seconds (patterns repeat every 256 s; wrap it there), intensity 0..1.
 * Intensity 0 (the default) draws exactly what Glass drew without rain. */
void brook_vk_quad_pass_set_rain(BrookVkQuadPass *,float time,float intensity);
/* The pointer's nudges for the following submits (glass_rain.h
 * glass_rain_nudge_pack: a struct GlassRainNudgeBlock, 1040 bytes; any other
 * size, or NULL, clears them). Drawn only while it rains. */
void brook_vk_quad_pass_set_rain_nudges(BrookVkQuadPass *,const void *block,size_t bytes);
/* Intensity bound to the shaders in the last accepted submit. */
float brook_vk_quad_pass_rain_applied(const BrookVkQuadPass *);
/* Read only after this exact submission has completed successfully. */
int brook_vk_quad_pass_drew_blur(const BrookVkQuadPass *);
/* Actual selected backdrop path, without per-tile ordinary fallback. The
 * completed draw may touch no blur tile when using regional damage. */
int brook_vk_quad_pass_blur_complete(const BrookVkQuadPass *);
/* The rain's tuning bytes (glass_rain.h glass_rain_tune_pack): four words,
 * 0x40404040 thrice and 0x40 for the built-in look (the default). */
void brook_vk_quad_pass_set_rain_tune(BrookVkQuadPass *,const uint32_t words[4]);
/* Optional CPU-readable snapshot with the same stride and offset as its
 * buffer. A nonzero version stays unchanged only while the contents do.
 * The caller keeps the pixels stable until GPU completion. */
struct BrookVkQuadSnapshot { const uint32_t *pixels; uint64_t version; };
BrookVkResult brook_vk_quad_pass_submit_snapshots(BrookVkQuadPass *,const uint32_t *scene,size_t words,
        const struct BrookVkQuadSource *sources,size_t count,const struct BrookVkQuadSource *output,
        const struct QuadPlan *,const struct QuadBackdrop *,const struct QuadRect *holes,
        const struct BrookVkQuadSnapshot *);
/* rebuilds/reuses count glass frames that did or did not recapture any
 * tile; tileRebuilds/tileReuses count tiles. With GPU timestamps (always
 * with BROOK_RENDER_BLUR=1 unless BROOK_RENDER_BLUR_TIMING=0): atlasNs sums
 * capture plus filter passes over atlasTimedFrames frames, glassNs the glass
 * draws over timedFrames. */
enum { BROOK_VK_SNOW_HEADS = 4 };
struct BrookVkBackdropStats {
    uint64_t rebuilds,reuses,atlasNs,glassNs,frameNs,shellNs,tileRebuilds,tileReuses;
    uint32_t timedFrames,atlasTimedFrames;
    uint64_t snowNs;
    uint32_t snowTimedFrames;
    /* snowNs split by output (SnowPassFrame.heads); draws outside every head
     * count only in snowNs. */
    uint64_t snowHeadNs[BROOK_VK_SNOW_HEADS];
    uint32_t snowHeadTimedFrames[BROOK_VK_SNOW_HEADS];
};
struct BrookVkBackdropStats brook_vk_quad_pass_backdrop_stats(const BrookVkQuadPass *);
BrookVkResult brook_vk_quad_pass_poll(BrookVkQuadPass *);
/* Blocks up to timeoutNs; returns PENDING on timeout. */
BrookVkResult brook_vk_quad_pass_wait(BrookVkQuadPass *,uint64_t timeoutNs);
/* VkResult of the last failed submit or wait (0 when none). */
int brook_vk_quad_pass_last_result(const BrookVkQuadPass *);
struct BrookVkQuadCpuTiming { uint64_t queueNs,fenceNs,retireNs,uploadBytes,fenceCpuNs; unsigned outputImports; };
struct BrookVkQuadCpuTiming brook_vk_quad_pass_cpu_timing(const BrookVkQuadPass *);
/* Per-frame GPU phases of an optimal-output frame (upload, atlas, draw, output copy), plus
 * the raw first/last timestamps (the GPU timestamp clock: PTIMER ns on NVK, the clock of the
 * kernel's Glass timeline) and the pixels the output copy moved, so one frame can be joined
 * to its kernel timeline row. */
/* outputMode: 0 copy (outputNs is the copy engine's image-to-buffer copy), 1 direct (drawn into
 * the output; outputNs is only the release), 2 blit (outputNs is the 3D copy of the canvas). */
struct BrookVkQuadFrameTiming { uint64_t uploadNs,atlasNs,drawNs,outputNs; uint64_t startNs,endNs,outputPixels; uint32_t outputRegions,outputMode; };
int brook_vk_quad_pass_frame_timing(const BrookVkQuadPass *,struct BrookVkQuadFrameTiming *);
int brook_vk_quad_pass_gpu_timestamp_ns(const BrookVkQuadPass *,uint64_t *);
struct BrookVkQuadStats brook_vk_quad_pass_stats(const BrookVkQuadPass *);
/* Refuses pending or uncertain work. */
int brook_vk_quad_pass_destroy(BrookVkQuadPass *);
