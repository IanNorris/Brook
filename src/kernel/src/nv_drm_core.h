#pragma once
// M5.1: the nouveau DRM uAPI subset Mesa NVK (26.0.6) needs to create a physical device, on
// /dev/dri/renderD130. Header-only core (the host test drives it with fake user memory):
//   generic   VERSION ("nouveau" 1.4.0), GET_CAP, SYNCOBJ CREATE/DESTROY/WAIT/RESET/SIGNAL
//             (binary, on the GPU-neutral GpuSyncTable)
//   nouveau   GETPARAM, VM_INIT (records the split; the VAS is created with the first channel
//             at M5.3), CHANNEL_ALLOC/FREE (bookkeeping only until M5.3), NVIF device NEW, its
//             DEVICE_INFO/TIME methods, channel SCLASS, subchannel object NEW/DEL,
//             GET_ZCULL_INFO (Linux 7.0 / Mesa 26.1 zcull; no uAPI version bump: NVK only
//             checks whether the ioctl succeeds).
// Layouts: Mesa include/drm-uapi/nouveau_drm.h, src/nouveau/drm/nvif/{ioctl,cl0080,class}.h (MIT).
// Every other command returns -ENOTTY; M5.2 adds GEM/VM_BIND, M5.3 EXEC; PRIME sharing is in
// nv_drm_prime.h (included at the end).
#include <stdint.h>
#include "gpu_sync.h"
#include "memory/heap.h"
#include "nv_memory_accounting.h"
#include "nv_bar1_pool_programs.h"
#include "nv_gpu_stats.h"
#include "nv_exec_dump.h"
#include "nv_gsp/nv_gmmu.h"

namespace brook::nvdrm {

constexpr int64_t kEINVAL = -22, kENOENT = -2, kENOMEM = -12, kEFAULT = -14, kENOTTY = -25, kETIME = -62,
                  kEBUSY = -16, kENOSPC = -28, kEEXIST = -17, kESRCH = -3, kEINTR = -4, kENODEV = -19;
constexpr uint64_t kVasLimit = 1ull << 40;
constexpr uint64_t kKernelVaBase = 1ull << 39;

// DRM ioctl number layout: dir 31:30, size 29:16, type 15:8 ('d'), nr 7:0.
constexpr uint32_t IocNr(uint64_t cmd) { return uint32_t(cmd & 0xff); }
constexpr uint32_t IocSize(uint64_t cmd) { return uint32_t((cmd >> 16) & 0x3fff); }
constexpr uint32_t IocType(uint64_t cmd) { return uint32_t((cmd >> 8) & 0xff); }
constexpr uint32_t kDrmCommandBase = 0x40;

// generic DRM
constexpr uint32_t NR_VERSION = 0x00, NR_GET_CAP = 0x0c, NR_SYNCOBJ_CREATE = 0xbf, NR_SYNCOBJ_DESTROY = 0xc0,
                   NR_SYNCOBJ_WAIT = 0xc3, NR_SYNCOBJ_RESET = 0xc4, NR_SYNCOBJ_SIGNAL = 0xc5,
                   NR_SYNCOBJ_TIMELINE_WAIT = 0xca, NR_SYNCOBJ_QUERY = 0xcb, NR_SYNCOBJ_TRANSFER = 0xcc,
                   NR_SYNCOBJ_TIMELINE_SIGNAL = 0xcd;
constexpr uint32_t DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE = 4, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED = 1;
constexpr uint64_t DRM_CAP_SYNCOBJ = 0x13, DRM_CAP_SYNCOBJ_TIMELINE = 0x14;
constexpr uint64_t DRM_CAP_PRIME = 0x5, DRM_PRIME_CAP_IMPORT = 1, DRM_PRIME_CAP_EXPORT = 2;
constexpr uint32_t DRM_SYNCOBJ_CREATE_SIGNALED = 1, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL = 1,
                   DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT = 2;
// nouveau (DRM_COMMAND_BASE + n)
constexpr uint32_t NV_GETPARAM = 0x00, NV_CHANNEL_ALLOC = 0x02, NV_CHANNEL_FREE = 0x03, NV_NVIF = 0x07,
                   NV_VM_INIT = 0x10, NV_VM_BIND = 0x11, NV_EXEC = 0x12, NV_GET_ZCULL_INFO = 0x13,
                   NV_GEM_NEW = 0x40, NV_GEM_CPU_PREP = 0x42,
                   NV_GEM_CPU_FINI = 0x43, NV_GEM_INFO = 0x44;
constexpr uint32_t NR_GEM_CLOSE = 0x09;
constexpr uint32_t VM_BIND_OP_MAP = 0, VM_BIND_OP_UNMAP = 1, VM_BIND_SPARSE = 1u << 8, VM_BIND_RUN_ASYNC = 1,
                   VM_BIND_KIND_MASK = 0xff;   // nouveau_uvmm: a MAP's PTE kind is op flags & 0xff
constexpr uint32_t SYNC_SYNCOBJ = 0, SYNC_TIMELINE_SYNCOBJ = 1, SYNC_TYPE_MASK = 0xf;
constexpr uint32_t CPU_PREP_NOWAIT = 1, CPU_PREP_WRITE = 4;
constexpr uint64_t kPage = 4096;
constexpr uint64_t GP_PCI_VENDOR = 3, GP_PCI_DEVICE = 4, GP_BUS_TYPE = 5, GP_FB_SIZE = 8, GP_CHIPSET_ID = 11,
                   GP_GRAPH_UNITS = 13, GP_PTIMER_TIME = 14, GP_HAS_BO_USAGE = 15, GP_HAS_PAGEFLIP = 16,
                   GP_EXEC_PUSH_MAX = 17, GP_VRAM_BAR_SIZE = 18, GP_VRAM_USED = 19, GP_HAS_VMA_TILEMODE = 20;
// Optional Brook trial-ICD query. Stock nouveau clients never request it.
constexpr uint64_t GP_BROOK_VISIBLE_FREE = 0x42524f4f4b000001ull;
// 1 when the kernel admitted TU10x compression (`nv-drm-compression`), else 0. The Brook
// trial ICD enables NVK's compression path on it instead of on nouveau uAPI 1.4.2, which
// would also turn on features Brook does not implement (1.4.1: the transfer queue).
constexpr uint64_t GP_BROOK_COMPRESSION = 0x42524f4f4b000002ull;
// Frame stamps (int30o): the GPU's PTIMER in ns, the clock of NVK's semaphore-release
// timestamps. GP_PTIMER_TIME answers CLOCK_MONOTONIC instead (Brook has no GPU-time ioctl
// otherwise), so a trial ICD brackets this query with CLOCK_MONOTONIC reads to map GPU
// stamps onto the common clock. ENOTTY without a backend hook (host, Intel).
constexpr uint64_t GP_BROOK_GPU_TIME = 0x42524f4f4b000003ull;
// Private Brook GETPARAM V1: value in = own positive CHANNEL_ALLOC id; value
// out = 1 confirmed bound GR, 0 live stock channel. Errors mean unavailable.
constexpr uint64_t GP_BROOK_ZCULL_CTXSW_BOUND_V1 = 0x42524f4f4b000004ull;
constexpr uint8_t NVIF_SCLASS = 0x01, NVIF_NEW = 0x02, NVIF_DEL = 0x03, NVIF_MTHD = 0x04;
constexpr int32_t NV_DEVICE = 0x80;
constexpr uint8_t NV_DEVICE_V0_INFO = 0x00, NV_DEVICE_V0_TIME = 0x01, NV_DEVICE_INFO_V0_PCIE = 0x03;

struct DrmVersion {   // struct drm_version (x86-64)
    int32_t major, minor, patchlevel, pad;
    uint64_t name_len, name, date_len, date, desc_len, desc;
};
static_assert(sizeof(DrmVersion) == 64);
struct DrmGetCap { uint64_t capability, value; };
struct DrmSyncobjCreate { uint32_t handle, flags; };
struct DrmSyncobjDestroy { uint32_t handle, pad; };
struct DrmSyncobjWait { uint64_t handles; int64_t timeout_nsec; uint32_t count_handles, flags, first_signaled, pad; uint64_t deadline_nsec; };
static_assert(sizeof(DrmSyncobjWait) == 40);
struct DrmSyncobjArray { uint64_t handles; uint32_t count_handles, pad; };
struct NvGetparam { uint64_t param, value; };
static_assert(sizeof(NvGetparam) == 16);
struct NvChannelAlloc {
    uint32_t fb_ctxdma_handle, tt_ctxdma_handle;
    int32_t channel; uint32_t pushbuf_domains, notifier_handle;
    struct { uint32_t handle, grclass; } subchan[8];
    uint32_t nr_subchan;
};
static_assert(sizeof(NvChannelAlloc) == 88);
struct NvChannelFree { int32_t channel; };
struct NvVmInit { uint64_t kernel_managed_addr, kernel_managed_size; };
struct NvifIoctl { uint8_t version, type, pad02[4], owner, route; uint64_t token, object; };
static_assert(sizeof(NvifIoctl) == 24);
struct NvifNew { uint8_t version, pad01[6], route; uint64_t token, object; uint32_t handle; int32_t oclass; };
static_assert(sizeof(NvifNew) == 32);
struct NvifSclass { uint8_t version, count, pad02[6]; };
struct NvifOclass { int32_t oclass; int16_t minver, maxver; };
struct NvifMthd { uint8_t version, method, pad02[6]; };
struct NvDeviceInfo {   // nv_device_info_v0
    uint8_t version, platform; uint16_t chipset; uint8_t revision, family, pad06[2];
    uint64_t ram_size, ram_user; char chip[16], name[64];
};
static_assert(sizeof(NvDeviceInfo) == 104);
struct NvDeviceTime { uint8_t version, pad01[7]; uint64_t time; };
// struct drm_nouveau_get_zcull_info (DRM_IOR 0x13). All but the ctxsw pair come from RM's
// NV2080_CTRL_CMD_GR_GET_ZCULL_INFO; ctxsw_size/_align are RM's GRAPHICS_ZCULL context-buffer
// entry. NVK sizes zcull regions and per-image save areas from these.
struct NvZcullInfo {
    uint32_t width_align_pixels, height_align_pixels, pixel_squares_by_aliquots, aliquot_total,
             zcull_region_byte_multiplier, zcull_region_header_size, zcull_subregion_header_size,
             subregion_count, subregion_width_align_pixels, subregion_height_align_pixels,
             ctxsw_size, ctxsw_align;
};
static_assert(sizeof(NvZcullInfo) == 48);
// NVK divides by the alignments and the aliquot area and sizes save areas from the byte
// multiplier, so a reply with any of them zero (an RM that does not support zcull) is not
// published; NVK then keeps zcull off as it does with nouveau before Linux 7.0.
inline bool ZcullInfoUsable(const NvZcullInfo& z) {
    return z.width_align_pixels && z.height_align_pixels && z.pixel_squares_by_aliquots && z.aliquot_total &&
           z.zcull_region_byte_multiplier && z.subregion_count && z.subregion_width_align_pixels &&
           z.subregion_height_align_pixels;
}

// What the kernel publishes once GSP-RM is up (nv_gsp_live -> NvDrmPublish).
struct DeviceInfo {
    bool valid = false;
    bool legacy_mappable_gart = false;
    bool fixed_bar_gart_overflow = false;
    uint16_t chipset = 0, pci_device = 0; uint8_t revision = 0;
    uint64_t vram_bytes = 0, vram_user = 0, bar1_bytes = 0;
    uint32_t gpc_count = 0, tpc_count = 0;
    uint32_t classes[8] = {}; uint32_t nclasses = 0;
    char chip[16] = {}, name[64] = {};
    uint8_t vm_max_page_shift = 12;
    bool tu102_page_experiment = false;
    bool gart_l2_cache = false;
    // Report NOUVEAU_GETPARAM_HAS_VMA_TILEMODE. NVK then allocates image memory with its PTE
    // kind and tile mode at GEM_NEW (kept in the BO and returned by GEM_INFO, as this driver
    // already does) and exposes VK_EXT_image_drm_format_modifier, which is what lets a
    // swapchain image be shared as a block-linear dma-buf. Off unless /etc/nv-drm-tiled-bo.
    bool tiled_bos = false;
    // `nv-xwayland-dri3`: report tiling only once the shell has admitted DRI3 (the
    // profile marker is trusted). Unadmitted, block-linear images only cost the
    // linear-copy consumers (BG3 -3..5% on int30e arm d) and buy nothing.
    const bool* tiled_bos_admitted = nullptr;
    bool TiledBos() const {
        return tiled_bos || (tiled_bos_admitted && __atomic_load_n(tiled_bos_admitted, __ATOMIC_ACQUIRE));
    }
    // `nv-drm-compression` admitted (nv_gsp/nv_compression.h): GEM_NEW keeps compressible kinds
    // 0x08-0x0e on VRAM-only BOs and the backend writes comptag lines for them.
    bool compression = false;
    Bar1PoolPrograms bar1_pool_programs{};
    // GET_ZCULL_INFO: answered only with usable RM zcull info and while the live switch
    // (`nv-gsp drm zcull on|off`, /etc/nv-drm-no-zcull at boot) is on. NVK reads it once per
    // VkPhysicalDevice, so a switch applies to processes started after it.
    NvZcullInfo zcull{};
    bool has_zcull = false;
    const bool* zcull_enabled = nullptr;   // null: on
    bool Zcull() const {
        return has_zcull && (!zcull_enabled || __atomic_load_n(zcull_enabled, __ATOMIC_ACQUIRE));
    }
};

// User memory and the clock, injected (live: CopyFromUser/CopyToUser; host test: memcpy).
struct UserAccess {
    void* ctx;
    bool (*read)(void* ctx, void* dst, uint64_t src, uint64_t n);
    bool (*write)(void* ctx, uint64_t dst, const void* src, uint64_t n);
    uint64_t (*now_ns)(void* ctx);
    // Block ~1 ms; false if a signal is pending. On the live node a File-class ioctl's sleep
    // releases the file lock while it blocks (28 Nov): code that sleeps must revalidate any
    // File state it checked before the sleep.
    bool (*sleep_tick)(void* ctx);
    const char* executable = nullptr;
    // Optional event wait. The caller samples the generation before looking
    // at the fence, so a notification racing with registration is visible.
    bool (*sleep_retire)(void* ctx, uint64_t generation, uint64_t deadline) = nullptr;

    uint64_t retire_generation() const {
        return sleep_retire ? BdwGpuEventGeneration(BdwGpuEvent::Retire) : 0;
    }
    bool wait_retire(uint64_t generation, uint64_t deadline) const {
        return sleep_retire ? sleep_retire(ctx, generation, deadline) : sleep_tick(ctx);
    }
    // The calling thread group (tgid + leader incarnation): EXEC records it as the file's
    // last user, which is what context death (Abandon) matches. 0 = unknown (host tests).
    uint32_t tgid = 0;
    uint64_t group = 0;
};

// EXEC queue health, all files, since boot (`nv-gsp vm heap` "exec_health").
struct ExecHealth {
    uint64_t full_waits = 0;        // EXECs that found their channel's job queue full and blocked
    uint64_t full_wait_max_us = 0;  // longest such block
    uint64_t full_wait_interrupted = 0;   // the block ended in -EINTR (signal / fatal wake)
    uint64_t full_wait_reports = 0; // klog reports of blocks over 1 s (ExecFullWaitReport)
    uint64_t ebusy = 0, etime = 0;  // EXEC returned -EBUSY / -ETIME (must stay 0 now)
    uint64_t abandoned_files = 0;   // files whose last user's thread group began exiting
    uint64_t killed_queued = 0;     // queued jobs signalled -ESRCH (never ran)
    uint64_t killed_inflight = 0;   // in-flight jobs signalled -ENODEV (dead context / teardown)
    uint64_t dying_dropped = 0;     // exit notices lost to a full notice table (close still kills)
};
inline ExecHealth g_execHealth;
// A full-queue EXEC block longer than kExecFullWaitLogNs is reported (2 Dec, int30k: one
// EXEC waited 10 s and was interrupted with nothing naming it): once when it passes the
// threshold, every kExecFullWaitRepeatNs while it lasts, and when it ends. `fence` is the
// first unsignalled wait of the channel's head job (what the queue is waiting on).
constexpr uint64_t kExecFullWaitLogNs = 1000000000ull, kExecFullWaitRepeatNs = 5000000000ull;
struct ExecFullWaitReport {
    uint32_t tgid, channel, hw;
    uint64_t waited_us;
    bool done;           // false: still blocked; true: the block ended with `rc`
    int64_t rc;
    const char* reason;  // head job: "fence" | "inflight_full" | "topology" | "ring" | "dead" | "none"
    const void* fence;   // the pending wait fence (nullptr unless reason == "fence")
    uint64_t fence_point;
    uint32_t head_waits, in_count;
    const char* executable;
};
// Set by the live node (klog); host tests capture it. Called without any lock it needs.
inline void (*g_execFullWaitLog)(const ExecFullWaitReport&) = nullptr;
inline void ExecHealthAdd(uint64_t& counter, uint64_t n = 1) { __atomic_fetch_add(&counter, n, __ATOMIC_RELAXED); }

constexpr uint32_t kMaxChannels = 16, kMaxObjects = 8, kMaxSyncobjs = 256;
constexpr int32_t kMaxChannelId = 0x7fffffff;
constexpr uint32_t kMaxExecJobs = 16, kMaxInflight = 64, kMaxPushes = 512;
constexpr uint32_t kRenderFifoEntries = 512;

inline uint32_t ExecPushLimit(const DeviceInfo* dev) {
    // A cached submit consumes two kernel entries and the ring leaves one empty.
    return dev && dev->gart_l2_cache ? kRenderFifoEntries - 3 : kMaxPushes;
}
struct ExecPush { uint64_t va; uint32_t va_len, flags; };
static_assert(sizeof(ExecPush) == 16);
struct ExecJob {
    uint32_t npush = 0, nwaits = 0;
    ExecPush push[kMaxPushes];
    GpuFence* waits[16] = {};
    GpuFence* done = nullptr;
    uint64_t dump_cookie = 0;
    uint64_t queued_us = 0;   // nv_gpu_stats.h stamp; 0 while the statistics are off
};
struct Channel { bool used = false; int32_t id = 0; uint32_t engine = 0; uint32_t nobj = 0;
                 struct { uint64_t token; uint32_t handle; int32_t oclass; } obj[kMaxObjects] = {};
                 uint32_t hw = 0;           // backend channel
                 bool dead = false;         // RC / fault: every later EXEC fails
                 // Context death / teardown (Abandon, ChannelTeardown): what is still in flight is
                 // signalled with this error (upstream nouveau_fence_context_kill(-ENODEV)) rather than
                 // failed, so other files' jobs and waits that depend on it proceed.
                 int32_t kill_error = 0;
                 bool cancel_queued = false;   // queued jobs are signalled -ESRCH (drm_sched_entity_kill)
                 uint32_t next_seqno = 1;
                 ExecJob* jobs[kMaxExecJobs] = {}; uint32_t job_head = 0, job_count = 0;   // waiting for fences / ring room
                 struct { uint32_t seqno; GpuFence* fence; uint64_t queued_us, submit_us, dump_cookie; } inflight[kMaxInflight] = {};   // stamps: nv_gpu_stats.h, 0 = not counted
                 uint32_t in_head = 0, in_count = 0; };

// ---- M5.2 memory: the hardware side is a backend (live: VRAM heap + PMM pages + GMMU writes
// over PRAMIN + MMU invalidate; host test: a fake that records PTEs).
enum class Aper : uint8_t { Vram, Sys };
struct MemoryStats {
    uint64_t physical_bytes = 0, user_bytes = 0, allocatable_bytes = 0;
    uint64_t free_bytes = 0, used_bytes = 0;
    uint64_t visible_bytes = 0, visible_free_bytes = 0, gart_bytes = 0;
};
struct Backend {
    void* ctx;
    bool (*vram_alloc)(void* ctx, uint64_t bytes, uint64_t align, uint64_t* pa);
    void (*vram_free)(void* ctx, uint64_t pa, uint64_t bytes);
    bool (*sys_alloc)(void* ctx, uint64_t bytes, uint64_t* cookie);   // pinned pages; cookie names them
    void (*sys_free)(void* ctx, uint64_t cookie);
    bool (*vas_create)(void* ctx, uint64_t kernel_addr, uint64_t kernel_size, uint32_t* vas);
    // True only after the GPU can no longer access this VAS's allocations.
    bool (*vas_destroy)(void* ctx, uint32_t vas);
    // Map [va, va+bytes) onto the BO backing at `offset` (VRAM: pa+offset; Sys: the cookie's pages).
    bool (*vas_map)(void* ctx, uint32_t vas, uint64_t va, Aper aper, uint64_t backing, uint64_t offset,
                    uint64_t bytes, uint8_t kind, bool cache_sysmem);
    // Unmap; sparse=true leaves the range sparse (reads 0, writes dropped) instead of invalid.
    bool (*vas_unmap)(void* ctx, uint32_t vas, uint64_t va, uint64_t bytes, bool sparse);
    bool (*vas_flush)(void* ctx, uint32_t vas);   // MMU invalidate after a batch of PTE writes
    // M5.3 channels: a GPFIFO channel in `vas` on the GR (0x01) or CE (0x30) runlist, with the
    // engine objects allocated (NVK binds classes with SET_OBJECT in its pushes).
    bool (*chan_create)(void* ctx, uint32_t vas, uint32_t engine, uint32_t* chan);
    bool (*chan_destroy)(void* ctx, uint32_t chan);
    // Queue pushes [(va, dwords, no_prefetch)] then a kernel semaphore release of `seqno`, and
    // ring the doorbell. False when the ring has no room (the job stays queued).
    bool (*chan_submit)(void* ctx, uint32_t chan, const uint64_t* va, const uint32_t* dwords, const uint8_t* no_prefetch,
                        uint32_t n, uint32_t seqno);
    uint32_t (*chan_completed)(void* ctx, uint32_t chan);   // last released seqno
    bool (*chan_error)(void* ctx, uint32_t chan);           // RC / MMU fault on the channel
    bool (*vram_alloc_visible)(void* ctx, uint64_t bytes, uint64_t align, uint64_t* pa) = nullptr;
    // Snapshot owns its allocator locks. General pool and BAR pool are disjoint.
    bool (*memory_stats)(void* ctx, MemoryStats* out) = nullptr;
    bool (*capture_read)(void* ctx, uint64_t cookie, uint64_t offset, uint64_t bytes, void* out) = nullptr;
    // Write back dirty L2 lines (with their compression state) before VRAM that held a
    // compressed BO returns to the allocator, and before a new compressed BO is first used.
    // A free can follow an EXEC that never retired (dead channel) or the uncached submit
    // path, which emits no L2 flush of its own.
    void (*l2_flush)(void* ctx) = nullptr;
    // GPU PTIMER ns (GP_BROOK_GPU_TIME); 0 = unavailable.
    uint64_t (*gpu_time_ns)(void* ctx) = nullptr;
    // Read-only own-channel capability: 0/1 or negative errno.
    int64_t (*chan_zcull_ctxsw_bound)(void* ctx, uint32_t vas, uint32_t chan) = nullptr;
};

struct Shared;                    // a PRIME-shared backing (nv_drm_prime.h)
inline void SharedUnref(Shared* s);
inline bool SharedFence(Shared* s, uint32_t flags, GpuFence** out);
inline void SharedMarkQuarantined(Shared* s);
// Per-file limits. BOs live in lazily allocated chunks (stable Bo pointers); mappings in one
// sorted array that grows on demand. 27 Nov: Witcher 3 (vkd3d-proton, DX12 placed resources) ran
// past the old fixed 2048 mappings: VM_BIND -ENOSPC, "Failed to bind image memory", then a crash.
constexpr uint32_t kBoChunk = 1024, kMaxBos = 64 * kBoChunk, kMaxMappings = 131072, kMapsInitial = 1024;
constexpr uint32_t kMaxBindJobs = 16, kMaxBindOps = 64, kMaxJobSyncs = 16;
constexpr uint32_t GEM_DOMAIN_CPU = 1, GEM_DOMAIN_VRAM = 2, GEM_DOMAIN_GART = 4, GEM_DOMAIN_MAPPABLE = 8,
                   GEM_DOMAIN_COHERENT = 16, GEM_DOMAIN_NO_SHARE = 32;
struct Bo {
    uint32_t handle = 0;    // 0 = free slot
    uint32_t refs = 0;      // the handle (1) + each mapping
    bool handle_open = false;
    bool bar_pool = false;
    uint32_t domain = 0;    // VRAM or GART (+MAPPABLE/COHERENT/NO_SHARE as requested)
    uint64_t size = 0, backing = 0;   // VRAM pa or sysmem cookie
    uint32_t tile_mode = 0, tile_flags = 0;
    uint64_t map_token = 0;
    Shared* shared = nullptr;   // exported or imported: the backing belongs to it
    MemoryOwner* memory_owner = nullptr; // charge moves into Shared on first export
    Bo* invalidate_next = nullptr;
    bool retained_for_invalidate = false;
    bool compressed = false;   // admitted compressible kind on a VRAM-only, never CPU-mapped BO
    Aper aper() const { return (domain & GEM_DOMAIN_VRAM) ? Aper::Vram : Aper::Sys; }
    uint8_t kind() const { return uint8_t((tile_flags >> 8) & 0xff); }
};
// Keep shareable/imported GART (including display inputs), explicit CPU
// coherence allocations and small control BOs volatile. The nouveau ABI has
// no dedicated usage field for private CPU-polled allocations.
inline bool CacheGartBo(const Bo& bo) {
    constexpr uint64_t controlBytes = 64ull << 10;
    return bo.aper() == Aper::Sys && (bo.domain & GEM_DOMAIN_NO_SHARE) &&
           !(bo.domain & GEM_DOMAIN_COHERENT) && !bo.shared && bo.size > controlBytes;
}
// bo = handle, 0 for a sparse region. kind and split are diagnostics only (`nv-gsp vm census`):
// the PTE kind the MAP wrote, and a remnant of a partial unmap (its large leaves may be demoted).
struct Mapping { uint64_t va, range, bo_offset; uint32_t bo; bool sparse; uint8_t kind = 0; bool split = false; };
static_assert(sizeof(Mapping) == 32);
struct BoTable {
    Bo* chunk[kMaxBos / kBoChunk] = {};
    uint32_t nchunks = 0;
    uint32_t capacity() const { return nchunks * kBoChunk; }
    Bo* at(uint32_t i) const { return i < capacity() ? &chunk[i / kBoChunk][i % kBoChunk] : nullptr; }
    bool grow() {
        if (nchunks == kMaxBos / kBoChunk) return false;
        auto* c = static_cast<Bo*>(kmalloc(sizeof(Bo) * kBoChunk));
        if (!c) return false;
        __builtin_memset(static_cast<void*>(c), 0, sizeof(Bo) * kBoChunk);
        for (uint32_t i = 0; i < kBoChunk; ++i) c[i] = Bo{};
        chunk[nchunks++] = c; return true;
    }
    void release() { for (uint32_t i = 0; i < nchunks; ++i) kfree(chunk[i]); nchunks = 0; }
    template <class F> void each(F f) { for (uint32_t c = 0; c < nchunks; ++c) for (uint32_t i = 0; i < kBoChunk; ++i) f(chunk[c][i]); }
};
struct BindOp { uint32_t op, flags, handle, pad; uint64_t addr, bo_offset, range; };
static_assert(sizeof(BindOp) == 40);
struct SyncDesc { uint32_t flags, handle; uint64_t timeline_value; };
static_assert(sizeof(SyncDesc) == 16);
struct BindJob {
    bool used = false;
    uint32_t nops = 0, nwaits = 0;
    BindOp ops[kMaxBindOps];
    GpuFence* waits[kMaxJobSyncs];
    GpuFence* done = nullptr;   // installed in the signal syncobjs at submit, completed when the ops ran
};

struct File {
    uint32_t capture_pid = 0;
    uint64_t capture_incarnation = 0, capture_file = 0;
    const DeviceInfo* dev = nullptr;
    const Backend* be = nullptr;
    MemoryOwner* memory_owner = nullptr; // one reference until Close, optional in host tests
    bool device_obj = false; uint64_t device_token = 0;
    bool vm_init = false; uint64_t vm_kernel_addr = 0, vm_kernel_size = 0; uint32_t vas = 0;
    bool vm_poisoned = false;
    uint32_t vm_sync_drains = 0;
    Bo* invalidate_bos = nullptr;
    Channel channels[kMaxChannels];
    int32_t next_channel = 1;
    GpuSyncTable<kMaxSyncobjs> syncs;
    BoTable bos;
    uint32_t next_handle = 1;
    Mapping* maps = nullptr;      // sorted by va (memory maps may sit inside sparse regions); grows to kMaxMappings
    uint32_t nmaps = 0, cap_maps = 0;
    BindJob jobs[kMaxBindJobs];   // async VM_BIND, run in submission order
    uint32_t job_head = 0, job_count = 0;
    GpuFence* last_exec = nullptr;   // CPU_PREP waits for it (M5.3 sets it)
    uint32_t nshared = 0;            // BOs with a Shared backing (PRIME)
    const char* why = "";            // reason for the last refusal (bring-up logging)
    // Context death (Abandon): drm_sched's entity->last_user. Only the thread group that last
    // submitted can abandon the file; a fork child that never submitted cannot.
    uint32_t last_user_tgid = 0; uint64_t last_user_group = 0;
    bool abandoned = false, abandon_fatal = false; uint64_t abandon_ns = 0;
    // The kernel makes a File from zeroed kmalloc memory and never runs its constructor, so
    // every member whose default above is not zero must be set again here. A zero next_channel
    // made ChannelAlloc refuse every channel (RTX trial, 22 Dec 2026).
    void Init(const DeviceInfo* d, const Backend* b = nullptr) {
        dev = d; be = b;
        next_channel = 1; next_handle = 1; why = "";
        syncs.Init();
    }
    bool Close();   // checked hardware retirement allows the file to drop its backing refs
};

inline bool CopyStr(const UserAccess& u, uint64_t dst, uint64_t& len, const char* s) {
    uint64_t n = 0; while (s[n]) ++n;
    if (dst && len) { const uint64_t c = len < n ? len : n; if (!u.write(u.ctx, dst, s, c)) return false; }
    len = n; return true;
}

inline int64_t Version(File&, const UserAccess& u, uint64_t arg) {
    DrmVersion v{};
    if (!u.read(u.ctx, &v, arg, sizeof(v))) return kEFAULT;
    v.major = 1; v.minor = 4; v.patchlevel = 0;   // NVK needs >= 1.3.1; compression needs 1.4.2 (left off)
    if (!CopyStr(u, v.name, v.name_len, "nouveau") || !CopyStr(u, v.date, v.date_len, "20261126") ||
        !CopyStr(u, v.desc, v.desc_len, "Brook nouveau uAPI on GSP-RM")) return kEFAULT;
    return u.write(u.ctx, arg, &v, sizeof(v)) ? 0 : kEFAULT;
}

inline int64_t GetCap(File&, const UserAccess& u, uint64_t arg) {
    DrmGetCap c{};
    if (!u.read(u.ctx, &c, arg, sizeof(c))) return kEFAULT;
    if (c.capability == DRM_CAP_SYNCOBJ) c.value = 1;
    else if (c.capability == DRM_CAP_SYNCOBJ_TIMELINE) c.value = 1;
    else if (c.capability == DRM_CAP_PRIME) c.value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;   // nv_drm_prime.h
    else return kEINVAL;
    return u.write(u.ctx, arg, &c, sizeof(c)) ? 0 : kEFAULT;
}

inline int64_t SyncobjCreate(File& f, const UserAccess& u, uint64_t arg) {
    DrmSyncobjCreate c{};
    if (!u.read(u.ctx, &c, arg, sizeof(c))) return kEFAULT;
    if (c.flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) return kEINVAL;
    c.handle = f.syncs.Create((c.flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0);
    if (!c.handle) return kENOMEM;
    if (!u.write(u.ctx, arg, &c, sizeof(c))) { f.syncs.Destroy(c.handle); return kEFAULT; }
    return 0;
}
inline int64_t SyncobjDestroy(File& f, const UserAccess& u, uint64_t arg) {
    DrmSyncobjDestroy d{};
    if (!u.read(u.ctx, &d, arg, sizeof(d))) return kEFAULT;
    if (d.pad) return kEINVAL;
    return f.syncs.Destroy(d.handle) ? 0 : kEINVAL;
}
// Binary wait: state of each syncobj's current fence. WAIT_FOR_SUBMIT treats a missing fence as
// "not yet"; without it a missing fence is -EINVAL (Linux semantics). Absolute CLOCK_MONOTONIC.
inline int64_t SyncobjWait(File& f, const UserAccess& u, uint64_t arg) {
    DrmSyncobjWait w{};
    if (!u.read(u.ctx, &w, arg, sizeof(w))) return kEFAULT;
    if (w.flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | 4u)) return kEINVAL;
    if (!w.count_handles || w.count_handles > 64) return kEINVAL;
    uint32_t h[64];
    if (!u.read(u.ctx, h, w.handles, uint64_t(w.count_handles) * 4)) return kEFAULT;
    GpuSync* s[64] = {};
    for (uint32_t i = 0; i < w.count_handles; ++i)
        if (!(s[i] = f.syncs.Get(h[i]))) { for (uint32_t j = 0; j < i; ++j) GpuSyncUnref(s[j]); return kEINVAL; }
    const bool all = w.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, submit = w.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    int64_t rc = 0;
    nvgpustats::WaitProbe probe; bool unsubmitted = false;
    const uint64_t deadline = w.timeout_nsec < 0 ? 0 : uint64_t(w.timeout_nsec);
    for (;;) {
        const uint64_t generation = u.retire_generation();
        uint32_t done = 0, first = ~0u; bool missing = false, failed = false;
        for (uint32_t i = 0; i < w.count_handles; ++i) {
            GpuFence* fe = GpuSyncAcquire(s[i]);
            if (!fe) { missing = true; continue; }
            const uint32_t st = GpuFenceState(fe);
            GpuFenceUnref(fe);
            if (st) { ++done; if (first == ~0u) first = i; if (st == 2) failed = true; }
        }
        unsubmitted = missing;
        if (missing && !submit) { rc = kEINVAL; break; }
        if ((all && done == w.count_handles) || (!all && done)) { w.first_signaled = first; rc = failed ? -5 : 0; break; }
        if (u.now_ns(u.ctx) >= deadline) { rc = kETIME; break; }
        probe.BeforeSleep();
        const bool awake = u.wait_retire(generation, deadline);
        probe.AfterSleep();
        if (!awake) { rc = -4; break; }   // -EINTR
    }
    probe.Done(f.memory_owner ? f.memory_owner->pid : 0, false, rc, unsubmitted);
    for (uint32_t i = 0; i < w.count_handles; ++i) GpuSyncUnref(s[i]);
    if (rc == 0 && !u.write(u.ctx, arg, &w, sizeof(w))) return kEFAULT;
    return rc;
}
// RESET installs nothing (unsignalled, no fence); SIGNAL installs a completed fence.
inline int64_t SyncobjArray(File& f, const UserAccess& u, uint64_t arg, bool signal) {
    DrmSyncobjArray a{};
    if (!u.read(u.ctx, &a, arg, sizeof(a))) return kEFAULT;
    if (a.pad || !a.count_handles || a.count_handles > 64) return kEINVAL;
    uint32_t h[64];
    if (!u.read(u.ctx, h, a.handles, uint64_t(a.count_handles) * 4)) return kEFAULT;
    for (uint32_t i = 0; i < a.count_handles; ++i) {
        GpuSync* s = f.syncs.Get(h[i]);
        if (!s) return kEINVAL;
        GpuFence* fe = signal ? GpuFenceCreate(true) : nullptr;
        if (signal && !fe) { GpuSyncUnref(s); return kENOMEM; }
        const bool ok = GpuSyncReplace(s, fe);
        GpuFenceUnref(fe); GpuSyncUnref(s);
        if (!ok) return kEINVAL;
    }
    return 0;
}


// ---- timeline syncobjs (NVK passes timeline points in EXEC/VM_BIND and waits on them) ----
struct DrmTimelineWait { uint64_t handles, points; int64_t timeout_nsec; uint32_t count_handles, flags, first_signaled, pad; uint64_t deadline_nsec; };
static_assert(sizeof(DrmTimelineWait) == 48);
struct DrmTimelineArray { uint64_t handles, points; uint32_t count_handles, flags; };
static_assert(sizeof(DrmTimelineArray) == 24);
struct DrmSyncobjTransfer { uint32_t src_handle, dst_handle; uint64_t src_point, dst_point; uint32_t flags, pad; };
static_assert(sizeof(DrmSyncobjTransfer) == 32);
// The fence a (handle, point) names: point 0 = the binary payload, else the earliest submitted
// point >= `point`; nullptr when nothing is submitted for it yet. Returns a reference.
inline GpuFence* SyncPointFence(GpuSync* s, uint64_t point) { return point ? GpuSyncFindTimeline(s, point) : GpuSyncAcquire(s); }
// Install `fence` at (handle, point): a new timeline point after the current head, or the binary payload.
inline bool SyncPointSignal(GpuSync* s, uint64_t point, GpuFence* fence) {
    if (!point) return GpuSyncReplace(s, fence);
    // A point fence resolves when its own state, its dependency (`fence`) and its predecessors
    // have: its own state completes now, so `fence` alone gates it (failure propagates).
    GpuFence* t = GpuSyncPrepareTimeline(s, point, fence);
    const bool ok = t && GpuFenceComplete(t, true) && GpuSyncPublishTimeline(s, t);
    GpuFenceUnref(t);
    return ok;
}
inline int64_t TimelineWait(File& f, const UserAccess& u, uint64_t arg) {
    DrmTimelineWait w{};
    if (!u.read(u.ctx, &w, arg, sizeof(w))) return kEFAULT;
    if (w.flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE))
        return kEINVAL;
    if (!w.count_handles || w.count_handles > 64) return kEINVAL;
    uint32_t h[64]; uint64_t pt[64];
    if (!u.read(u.ctx, h, w.handles, uint64_t(w.count_handles) * 4) || !u.read(u.ctx, pt, w.points, uint64_t(w.count_handles) * 8)) return kEFAULT;
    GpuSync* s[64] = {};
    for (uint32_t i = 0; i < w.count_handles; ++i)
        if (!(s[i] = f.syncs.Get(h[i]))) { for (uint32_t j = 0; j < i; ++j) GpuSyncUnref(s[j]); return kEINVAL; }
    const bool all = w.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, submit = w.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
               avail = w.flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
    int64_t rc = 0;
    nvgpustats::WaitProbe probe; bool unsubmitted = false;
    const uint64_t deadline = w.timeout_nsec < 0 ? 0 : uint64_t(w.timeout_nsec);
    for (;;) {
        const uint64_t generation = u.retire_generation();
        uint32_t done = 0, first = ~0u; bool missing = false, failed = false;
        for (uint32_t i = 0; i < w.count_handles; ++i) {
            GpuFence* fe = SyncPointFence(s[i], pt[i]);
            if (!fe) { missing = true; continue; }
            const uint32_t st = avail ? 1u : GpuFenceState(fe);
            GpuFenceUnref(fe);
            if (st) { ++done; if (first == ~0u) first = i; if (st == 2) failed = true; }
        }
        unsubmitted = missing;
        if (missing && !submit && !avail) { rc = kEINVAL; break; }
        if ((all && done == w.count_handles) || (!all && done)) { w.first_signaled = first; rc = failed ? -5 : 0; break; }
        if (u.now_ns(u.ctx) >= deadline) { rc = kETIME; break; }
        probe.BeforeSleep();
        const bool awake = u.wait_retire(generation, deadline);
        probe.AfterSleep();
        if (!awake) { rc = -4; break; }
    }
    probe.Done(f.memory_owner ? f.memory_owner->pid : 0, true, rc, unsubmitted);
    for (uint32_t i = 0; i < w.count_handles; ++i) GpuSyncUnref(s[i]);
    if (rc == 0 && !u.write(u.ctx, arg, &w, sizeof(w))) return kEFAULT;
    return rc;
}
inline int64_t TimelineQuery(File& f, const UserAccess& u, uint64_t arg) {
    DrmTimelineArray a{};
    if (!u.read(u.ctx, &a, arg, sizeof(a))) return kEFAULT;
    if ((a.flags & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) || !a.count_handles || a.count_handles > 64) return kEINVAL;
    uint32_t h[64]; uint64_t pt[64];
    if (!u.read(u.ctx, h, a.handles, uint64_t(a.count_handles) * 4)) return kEFAULT;
    for (uint32_t i = 0; i < a.count_handles; ++i) {
        GpuSync* s = f.syncs.Get(h[i]);
        if (!s) return kEINVAL;
        pt[i] = GpuSyncQueryTimeline(s, a.flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED);
        GpuSyncUnref(s);
    }
    return u.write(u.ctx, a.points, pt, uint64_t(a.count_handles) * 8) ? 0 : kEFAULT;
}
inline int64_t TimelineSignal(File& f, const UserAccess& u, uint64_t arg) {
    DrmTimelineArray a{};
    if (!u.read(u.ctx, &a, arg, sizeof(a))) return kEFAULT;
    if (a.flags || !a.count_handles || a.count_handles > 64) return kEINVAL;
    uint32_t h[64]; uint64_t pt[64];
    if (!u.read(u.ctx, h, a.handles, uint64_t(a.count_handles) * 4) || !u.read(u.ctx, pt, a.points, uint64_t(a.count_handles) * 8)) return kEFAULT;
    for (uint32_t i = 0; i < a.count_handles; ++i) {
        GpuSync* s = f.syncs.Get(h[i]);
        if (!s) return kEINVAL;
        GpuFence* fe = GpuFenceCreate(true);
        const bool ok = fe && SyncPointSignal(s, pt[i], fe);
        GpuFenceUnref(fe); GpuSyncUnref(s);
        if (!ok) return kEINVAL;
    }
    return 0;
}
inline int64_t SyncobjTransfer(File& f, const UserAccess& u, uint64_t arg) {
    DrmSyncobjTransfer t{};
    if (!u.read(u.ctx, &t, arg, sizeof(t))) return kEFAULT;
    if (t.pad || (t.flags & ~DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) return kEINVAL;
    GpuSync* src = f.syncs.Get(t.src_handle);
    GpuSync* dst = f.syncs.Get(t.dst_handle);
    int64_t rc = 0;
    if (!src || !dst) rc = kEINVAL;
    else {
        GpuFence* fe = SyncPointFence(src, t.src_point);
        if (!fe) rc = kEINVAL;   // nothing submitted at the source point
        else { if (!SyncPointSignal(dst, t.dst_point, fe)) rc = kEINVAL; GpuFenceUnref(fe); }
    }
    GpuSyncUnref(src); GpuSyncUnref(dst);
    return rc;
}

inline int64_t Getparam(File& f, const UserAccess& u, uint64_t arg, NvGetparam g) {
    const DeviceInfo& d = *f.dev;
    switch (g.param) {
        case GP_PCI_VENDOR: g.value = 0x10de; break;
        case GP_PCI_DEVICE: g.value = d.pci_device; break;
        case GP_BUS_TYPE: g.value = 2; break;   // NV_PCIE
        case GP_FB_SIZE: g.value = d.vram_bytes; break;
        case GP_CHIPSET_ID: g.value = d.chipset; break;
        case GP_GRAPH_UNITS: g.value = (d.gpc_count & 0xff) | (uint64_t(d.tpc_count & 0xffff) << 8); break;
        case GP_PTIMER_TIME: g.value = u.now_ns(u.ctx); break;
        case GP_HAS_BO_USAGE: case GP_HAS_PAGEFLIP: g.value = 1; break;
        case GP_EXEC_PUSH_MAX: g.value = ExecPushLimit(f.dev); break;   // NOUVEAU_GEM_MAX_PUSH
        case GP_VRAM_BAR_SIZE:
            g.value = d.bar1_pool_programs.Allows(u.executable) ? d.bar1_bytes : 0;
            break;
        case GP_VRAM_USED:
        case GP_BROOK_VISIBLE_FREE: {
            if (g.param == GP_BROOK_VISIBLE_FREE && !d.bar1_pool_programs.Allows(u.executable)) {
                g.value = 0;
                break;
            }
            MemoryStats stats;
            if (!f.be || !f.be->memory_stats || !f.be->memory_stats(f.be->ctx, &stats)) return kENOTTY;
            if (g.param == GP_BROOK_VISIBLE_FREE && stats.visible_free_bytes > stats.visible_bytes) return kENOTTY;
            g.value = g.param == GP_VRAM_USED ? stats.used_bytes : stats.visible_free_bytes;
            break;
        }
        case GP_HAS_VMA_TILEMODE: g.value = f.dev && f.dev->TiledBos() ? 1 : 0; break;
        case GP_BROOK_COMPRESSION: g.value = f.dev && f.dev->compression ? 1 : 0; break;
        case GP_BROOK_GPU_TIME:
            if (!f.be || !f.be->gpu_time_ns || !(g.value = f.be->gpu_time_ns(f.be->ctx))) return kENOTTY;
            break;
        default: return kEINVAL;
    }
    return u.write(u.ctx, arg, &g, sizeof(g)) ? 0 : kEFAULT;
}

inline int64_t GetZcullInfo(File& f, const UserAccess& u, uint64_t arg) {
    if (!f.dev || !f.dev->Zcull()) return kENOTTY;   // nouveau's answer when RM has no zcull info
    const NvZcullInfo z = f.dev->zcull;
    return u.write(u.ctx, arg, &z, sizeof(z)) ? 0 : kEFAULT;
}

inline int64_t VmInit(File& f, const UserAccess& u, uint64_t arg) {
    NvVmInit v{};
    if (!u.read(u.ctx, &v, arg, sizeof(v))) return kEFAULT;
    if (f.vm_init) return kEBUSY;
    if (!v.kernel_managed_size || ((v.kernel_managed_addr | v.kernel_managed_size) & (kPage - 1)) ||
        v.kernel_managed_addr > kKernelVaBase || v.kernel_managed_size > kVasLimit - v.kernel_managed_addr)
        return kEINVAL;
    if (f.be && !f.be->vas_create(f.be->ctx, v.kernel_managed_addr, v.kernel_managed_size, &f.vas)) return kENOMEM;
    f.vm_init = true; f.vm_kernel_addr = v.kernel_managed_addr; f.vm_kernel_size = v.kernel_managed_size;
    return 0;
}

inline Channel* FindChannel(File& f, int64_t id) {
    for (auto& c : f.channels) if (c.used && c.id == id) return &c;
    return nullptr;
}
inline int64_t GetChannelZcullCtxswBound(File& f, const UserAccess& u, uint64_t arg, NvGetparam g) {
    if (!g.value || g.value > uint64_t(kMaxChannelId)) return kEINVAL;
    const Channel* c = FindChannel(f, int64_t(g.value));
    if (!c) return kENOENT;
    if (f.abandoned || f.vm_poisoned || c->dead || c->kill_error) return kENODEV;
    if (!f.be || !f.be->chan_zcull_ctxsw_bound) return kENOTTY;
    const int64_t status = f.be->chan_zcull_ctxsw_bound(f.be->ctx, f.vas, c->hw);
    if (status < 0) return status;
    if (status > 1) return kENODEV;
    g.value = c->engine == 0x01 && status == 1 ? 1 : 0;
    return u.write(u.ctx, arg, &g, sizeof(g)) ? 0 : kEFAULT;
}
inline int64_t ChannelAlloc(File& f, const UserAccess& u, uint64_t arg) {
    NvChannelAlloc a{};
    if (!u.read(u.ctx, &a, arg, sizeof(a))) return kEFAULT;
    if (!f.vm_init) return kEINVAL;   // the new uAPI: channels live in the VM_INIT address space
    if (f.vm_poisoned) return -5;
    const uint32_t engine = a.tt_ctxdma_handle;
    if (engine != 0x01 && engine != 0x30) return kEINVAL;   // GR, CE
    Channel* c = nullptr;
    for (auto& x : f.channels) if (!x.used) { c = &x; break; }
    // Never wrap and reuse a channel id during this file's lifetime.
    if (!c || f.next_channel <= 0 || f.next_channel == kMaxChannelId) return kENOSPC;
    *c = Channel{}; c->used = true; c->id = f.next_channel++; c->engine = engine;
    if (f.be && !f.be->chan_create(f.be->ctx, f.vas, engine, &c->hw)) { c->used = false; return kENOMEM; }
    a.channel = c->id; a.pushbuf_domains = 0x6;   // VRAM | GART
    a.notifier_handle = 0; a.nr_subchan = 0;
    for (auto& s : a.subchan) s = {0, 0};
    if (!u.write(u.ctx, arg, &a, sizeof(a))) {
        if (f.be && !f.be->chan_destroy(f.be->ctx, c->hw)) f.vm_poisoned = true;
        c->used = false;
        return kEFAULT;
    }
    return 0;
}
inline void ChannelTeardown(File& f, Channel& c);   // after the EXEC code
inline int64_t ChannelFree(File& f, const UserAccess& u, uint64_t arg) {
    NvChannelFree r{};
    if (!u.read(u.ctx, &r, arg, sizeof(r))) return kEFAULT;
    Channel* c = FindChannel(f, r.channel);
    if (!c) return kENOENT;
    ChannelTeardown(f, *c);
    return 0;
}

// NVIF: the device object (route NVIF, object 0) and per-channel subchannel objects
// (route 0xff, token = channel id).
inline int64_t Nvif(File& f, const UserAccess& u, uint64_t arg, uint32_t size) {
    if (size < sizeof(NvifIoctl) || size > 512) return kEINVAL;
    alignas(8) uint8_t buf[512];
    if (!u.read(u.ctx, buf, arg, size)) return kEFAULT;
    NvifIoctl io; __builtin_memcpy(&io, buf, sizeof(io));
    uint8_t* p = buf + sizeof(io);
    const uint32_t n = size - uint32_t(sizeof(io));
    const DeviceInfo& d = *f.dev;
    auto done = [&]() -> int64_t { return u.write(u.ctx, arg, buf, size) ? 0 : kEFAULT; };
    if (io.version != 0) return kEINVAL;
    switch (io.type) {
        case NVIF_NEW: {
            if (n < sizeof(NvifNew)) return kEINVAL;
            NvifNew nw; __builtin_memcpy(&nw, p, sizeof(nw));
            if (io.route == 0xff) {   // object on a channel
                Channel* c = FindChannel(f, int64_t(io.token));
                if (!c) return kENOENT;
                bool known = false;
                for (uint32_t i = 0; i < d.nclasses; ++i) known |= d.classes[i] == uint32_t(nw.oclass);
                if (!known) return kEINVAL;
                if (c->nobj >= kMaxObjects) return kENOSPC;
                for (uint32_t i = 0; i < c->nobj; ++i) if (c->obj[i].oclass == nw.oclass) return kEEXIST;
                c->obj[c->nobj++] = {nw.object, nw.handle, nw.oclass};
                return 0;
            }
            if (nw.oclass != NV_DEVICE || io.object != 0) return kEINVAL;
            if (f.device_obj) return kEEXIST;
            f.device_obj = true; f.device_token = nw.object;
            return 0;
        }
        case NVIF_DEL: {
            for (auto& c : f.channels) if (c.used)
                for (uint32_t i = 0; i < c.nobj; ++i) if (c.obj[i].token == io.object) {
                    c.obj[i] = c.obj[--c.nobj]; return 0; }
            if (f.device_obj && io.object == f.device_token) { f.device_obj = false; return 0; }
            return kENOENT;
        }
        case NVIF_MTHD: {
            if (!f.device_obj || io.object != f.device_token || n < sizeof(NvifMthd)) return kEINVAL;
            NvifMthd m; __builtin_memcpy(&m, p, sizeof(m));
            uint8_t* q = p + sizeof(m);
            const uint32_t qn = n - uint32_t(sizeof(m));
            if (m.method == NV_DEVICE_V0_INFO) {
                if (qn < sizeof(NvDeviceInfo)) return kEINVAL;
                NvDeviceInfo info{};
                info.version = 0; info.platform = NV_DEVICE_INFO_V0_PCIE; info.chipset = d.chipset; info.revision = d.revision;
                info.ram_size = d.vram_bytes; info.ram_user = d.vram_user;
                __builtin_memcpy(info.chip, d.chip, sizeof(info.chip)); __builtin_memcpy(info.name, d.name, sizeof(info.name));
                info.family = 0x0d;   // as nouveau reports Turing; NVK does not read it
                __builtin_memcpy(q, &info, sizeof(info));
                return done();
            }
            if (m.method == NV_DEVICE_V0_TIME) {
                if (qn < sizeof(NvDeviceTime)) return kEINVAL;
                NvDeviceTime t{}; t.time = u.now_ns(u.ctx);
                __builtin_memcpy(q, &t, sizeof(t));
                return done();
            }
            return kEINVAL;
        }
        case NVIF_SCLASS: {
            if (io.route != 0xff || n < sizeof(NvifSclass)) return kEINVAL;
            if (!FindChannel(f, int64_t(io.token))) return kENOENT;
            NvifSclass sc; __builtin_memcpy(&sc, p, sizeof(sc));
            const uint32_t room = (n - uint32_t(sizeof(sc))) / sizeof(NvifOclass);
            NvifOclass* list = reinterpret_cast<NvifOclass*>(p + sizeof(sc));
            for (uint32_t i = 0; i < room && i < sc.count; ++i) {
                NvifOclass o{}; if (i < d.nclasses) { o.oclass = int32_t(d.classes[i]); o.minver = -1; o.maxver = -1; }
                __builtin_memcpy(&list[i], &o, sizeof(o));
            }
            sc.count = uint8_t(d.nclasses);
            __builtin_memcpy(p, &sc, sizeof(sc));
            return done();
        }
        default: return kEINVAL;
    }
}


// ---- M5.2: GEM objects -------------------------------------------------------------------
struct GemInfo { uint32_t handle, domain; uint64_t size, offset, map_handle; uint32_t tile_mode, tile_flags; };
static_assert(sizeof(GemInfo) == 40);
struct GemNew { GemInfo info; uint32_t channel_hint, align; };
static_assert(sizeof(GemNew) == 48);
struct GemClose { uint32_t handle, pad; };
struct CpuPrep { uint32_t handle, flags; };
struct VmBind { uint32_t op_count, flags, wait_count, sig_count; uint64_t wait_ptr, sig_ptr, op_ptr; };
static_assert(sizeof(VmBind) == 40);
constexpr uint64_t kMapTokenBase = 1ull << 40;   // mmap offsets: kMapTokenBase + handle << 32 (page aligned, unique)

inline Bo* FindBo(File& f, uint32_t handle) {
    Bo* b = handle ? f.bos.at(handle - 1) : nullptr;
    return b && b->handle == handle ? b : nullptr;
}
// A free BO slot (handle = index + 1), round-robin from next_handle; adds a chunk when all
// allocated slots are in use. nullptr at kMaxBos or when the chunk can't be allocated.
inline Bo* AllocBoSlot(File& f, uint32_t* h) {
    const uint32_t cap = f.bos.capacity();
    for (uint32_t i = 0; i < cap; ++i) {
        const uint32_t k = (f.next_handle - 1 + i) % cap;
        Bo* b = f.bos.at(k);
        if (!b->handle) { *h = k + 1; return b; }
    }
    if (!f.bos.grow()) { f.why = "BO table full"; return nullptr; }
    *h = cap + 1; return f.bos.at(cap);
}
inline const Bo* FindBoByToken(File& f, uint64_t token) {
    if (token < kMapTokenBase || (token & 0xffffffffull)) return nullptr;
    Bo* b = FindBo(f, uint32_t((token - kMapTokenBase) >> 32));
    return b && b->map_token == token && b->handle_open ? b : nullptr;
}
inline void BoPut(File& f, Bo& b) {
    if (--b.refs) return;
    if (b.shared) { SharedUnref(b.shared); --f.nshared; b = Bo{}; return; }   // PRIME: the Shared object frees the backing
    if (f.be) {
        if (b.compressed && f.be->l2_flush) f.be->l2_flush(f.be->ctx);
        if (b.aper() == Aper::Vram) f.be->vram_free(f.be->ctx, b.backing, b.size); else f.be->sys_free(f.be->ctx, b.backing);
    }
    MemoryOwnerRelease(b.memory_owner, b.aper() == Aper::Vram, b.size, b.bar_pool);
    b = Bo{};
}
inline void RetainUntilInvalidate(File& f, Bo& b) {
    if (b.retained_for_invalidate) return;
    ++b.refs;
    b.retained_for_invalidate = true;
    b.invalidate_next = f.invalidate_bos;
    f.invalidate_bos = &b;
}
inline void RetireInvalidatedBos(File& f) {
    while (Bo* b = f.invalidate_bos) {
        f.invalidate_bos = b->invalidate_next;
        b->invalidate_next = nullptr;
        b->retained_for_invalidate = false;
        BoPut(f, *b);
    }
}
inline int64_t GemNewIoctl(File& f, const UserAccess& u, uint64_t arg) {
    GemNew n{};
    if (!u.read(u.ctx, &n, arg, sizeof(n))) return kEFAULT;
    if (!f.be) return kENOTTY;
    uint32_t d = n.info.domain;
    if ((d & GEM_DOMAIN_VRAM) && (d & GEM_DOMAIN_MAPPABLE) && f.dev &&
        (f.dev->legacy_mappable_gart || !f.dev->bar1_pool_programs.Allows(u.executable)))
        d = (d & ~GEM_DOMAIN_VRAM) | GEM_DOMAIN_GART;
    bool vram = d & GEM_DOMAIN_VRAM, gart = d & GEM_DOMAIN_GART;
    if (!n.info.size || n.info.size > (8ull << 30) || (!vram && !gart)) return kEINVAL;
    if (n.info.domain & ~(GEM_DOMAIN_VRAM | GEM_DOMAIN_GART | GEM_DOMAIN_MAPPABLE | GEM_DOMAIN_COHERENT | GEM_DOMAIN_NO_SHARE)) return kEINVAL;
    if (n.align & (n.align - 1)) return kEINVAL;
    // Compression (admitted only): kinds 0x08-0x0e stay compressible on a VRAM-only BO that is
    // never CPU-mapped and never shared; no GART fallback, as nouveau pins compressed BOs to
    // VRAM. A request that cannot be honoured (GART, MAPPABLE, or no NO_SHARE) gets the
    // uncompressed kind instead. NO_SHARE is what NVK sets on memory allocated without export
    // or import handle types, and PRIME export refuses it: so a compressed BO can never reach
    // another process, whose import would know neither the kind nor the comptag lines.
    uint32_t tile_flags = n.info.tile_flags & 0x0000ff00u;
    bool compress = false;
    if (f.dev && f.dev->compression) {
        const uint8_t kind = uint8_t(tile_flags >> 8);
        if (kind == 0x07 || kind > 0x0e) { f.why = "GEM_NEW: invalid TU102 PTE kind"; return kEINVAL; }
        if (nvgsp::gmmu::Tu102Compressible(kind)) {
            compress = (n.info.domain & GEM_DOMAIN_VRAM) && !(n.info.domain & GEM_DOMAIN_MAPPABLE) &&
                       (n.info.domain & GEM_DOMAIN_NO_SHARE);
            if (compress) { d = GEM_DOMAIN_VRAM | (d & GEM_DOMAIN_NO_SHARE); vram = true; gart = false; }
            else tile_flags = uint32_t(nvgsp::gmmu::Tu102UncompressedKind(kind)) << 8;
        }
    }
    // VRAM|GART: VRAM first, GART when VRAM is full (as TTM placement order)
    uint32_t h = 0;
    Bo* slot = AllocBoSlot(f, &h);
    if (!slot) return kENOSPC;
    const uint64_t size = (n.info.size + kPage - 1) & ~(kPage - 1);
    Bo b; b.handle = h; b.refs = 1; b.handle_open = true; b.size = size;
    b.tile_mode = n.info.tile_mode; b.tile_flags = tile_flags;
    const uint32_t extra = d & (GEM_DOMAIN_MAPPABLE | GEM_DOMAIN_COHERENT | GEM_DOMAIN_NO_SHARE);
    bool ok = false;
    const bool visible = vram && (d & GEM_DOMAIN_MAPPABLE);
    const bool pool = visible && f.dev && f.dev->fixed_bar_gart_overflow;
    const bool oversize = pool && f.dev->bar1_pool_programs.Oversize(n.info.size);
    if (vram && !oversize) {
        const auto alloc = visible ? f.be->vram_alloc_visible : f.be->vram_alloc;
        const uint64_t align = n.align > 0x10000 ? n.align : 0x10000;
        constexpr uint64_t huge = 2ull << 20;
        // Keep identical placement preferences in the 4/64/2048 KiB
        // controls. Fall back to the caller's alignment under fragmentation.
        ok = f.dev && f.dev->tu102_page_experiment && alloc && size >= huge && align < huge &&
             alloc(f.be->ctx, size, huge, &b.backing);
        if (!ok) ok = alloc && alloc(f.be->ctx, size, align, &b.backing);
        if (ok) { b.domain = GEM_DOMAIN_VRAM | extra; b.bar_pool = pool; b.compressed = compress; }
    }
    if (!ok && gart && (!visible || pool)) {
        ok = f.be->sys_alloc(f.be->ctx, size, &b.backing);
        if (ok) {
            b.domain = GEM_DOMAIN_GART | extra;
            if (vram) MemoryOwnerFallback(f.memory_owner, size, pool, oversize);
        }
    }
    if (!ok) { MemoryOwnerFailure(f.memory_owner, size, d, oversize); f.why = "GEM backing allocation failed"; return kENOMEM; }
    // The range may have held another BO: land its dirty L2 lines before the first
    // compressed access, as the free of a compressed BO does for the next owner.
    if (b.compressed && f.be->l2_flush) f.be->l2_flush(f.be->ctx);
    b.memory_owner = f.memory_owner;
    MemoryOwnerCharge(b.memory_owner, b.aper() == Aper::Vram, b.size, b.bar_pool);
    b.map_token = kMapTokenBase + (uint64_t(h) << 32);
    *slot = b; f.next_handle = h % f.bos.capacity() + 1;
    n.info.handle = h; n.info.domain = b.domain; n.info.size = size; n.info.offset = 0; n.info.map_handle = b.map_token;
    n.info.tile_flags = b.tile_flags;
    if (!u.write(u.ctx, arg, &n, sizeof(n))) { slot->handle_open = false; BoPut(f, *slot); return kEFAULT; }
    return 0;
}
inline int64_t GemInfoIoctl(File& f, const UserAccess& u, uint64_t arg) {
    GemInfo i{};
    if (!u.read(u.ctx, &i, arg, sizeof(i))) return kEFAULT;
    Bo* b = FindBo(f, i.handle);
    if (!b || !b->handle_open) return kENOENT;
    i.domain = b->domain; i.size = b->size; i.offset = 0; i.map_handle = b->map_token; i.tile_mode = b->tile_mode; i.tile_flags = b->tile_flags;
    return u.write(u.ctx, arg, &i, sizeof(i)) ? 0 : kEFAULT;
}
inline int64_t GemCloseIoctl(File& f, const UserAccess& u, uint64_t arg) {
    GemClose c{};
    if (!u.read(u.ctx, &c, arg, sizeof(c))) return kEFAULT;
    if (c.pad) return kEINVAL;
    Bo* b = FindBo(f, c.handle);
    if (!b || !b->handle_open) return kEINVAL;
    b->handle_open = false; b->map_token = 0;
    BoPut(f, *b);   // mappings keep the memory until they are unmapped
    return 0;
}
// CPU_PREP: the VM_BIND/EXEC uAPI has no per-BO busy tracking in userspace's view; nouveau
// waits on the BO's reservation, which holds the VM's EXEC fences. Brook waits for the file's
// last EXEC fence (conservative). CPU_FINI is a no-op.
struct CpuPrepFences {
    GpuFence* exec = nullptr;
    GpuFence* implicit = nullptr;

    ~CpuPrepFences() { GpuFenceUnref(exec); GpuFenceUnref(implicit); }
};

// Snapshot the reservation and own references before dropping the file lock.
inline int64_t SnapshotCpuPrep(File& f, const CpuPrep& c, CpuPrepFences& fences) {
    if (c.flags & ~(CPU_PREP_NOWAIT | CPU_PREP_WRITE)) return kEINVAL;
    Bo* b = FindBo(f, c.handle);
    if (!b || !b->handle_open) return kENOENT;
    if (b->shared && !SharedFence(b->shared, (c.flags & CPU_PREP_WRITE) ? 2u : 1u,
                                 &fences.implicit)) return kENOMEM;
    fences.exec = f.last_exec;
    GpuFenceRef(fences.exec);
    return 0;
}

inline int64_t WaitCpuPrep(const UserAccess& u, const CpuPrep& c, const CpuPrepFences& fences) {
    if (!fences.exec && !fences.implicit) return 0;
    const uint64_t deadline = u.now_ns(u.ctx) + 15000000000ull;   // nouveau: 15 s, then -EBUSY
    for (;;) {
        const uint64_t generation = u.retire_generation();
        const uint32_t exec = fences.exec ? GpuFenceState(fences.exec) : 1;
        const uint32_t implicit = fences.implicit ? GpuFenceState(fences.implicit) : 1;
        if (exec && implicit) return exec == 2 || implicit == 2 ? -5 : 0;
        if ((c.flags & CPU_PREP_NOWAIT) || u.now_ns(u.ctx) >= deadline) return kEBUSY;
        if (!u.wait_retire(generation, deadline)) return -4;
    }
}

inline int64_t CpuPrepIoctl(File& f, const UserAccess& u, uint64_t arg) {
    CpuPrep c{};
    if (!u.read(u.ctx, &c, arg, sizeof(c))) return kEFAULT;
    CpuPrepFences fences;
    const int64_t rc = SnapshotCpuPrep(f, c, fences);
    return rc ? rc : WaitCpuPrep(u, c, fences);
}

// ---- M5.2: the VA space ---------------------------------------------------------------------
// User range [0, kernel_managed_addr); mappings are 4 KiB aligned. MAP needs free VA or a
// sparse region; UNMAP splits mappings it partly covers. A memory-backed unmap inside a sparse
// region leaves the hole sparse; UNMAP|SPARSE removes a sparse region.
inline bool ClientVaRange(uint64_t va, uint64_t range) {
    return range && !((va | range) & (kPage - 1)) && va < kKernelVaBase && range <= kKernelVaBase - va;
}
inline bool VaValid(const File& f, uint64_t va, uint64_t range) {
    return ClientVaRange(va, range) && va + range <= f.vm_kernel_addr;
}
// The list is sorted by va; memory-backed mappings may lie inside sparse regions (overlap).
inline bool Overlaps(const Mapping& m, uint64_t va, uint64_t end) { return m.va < end && m.va + m.range > va; }
inline bool GrowMappings(File& f) {
    if (f.cap_maps >= kMaxMappings) { f.why = "mapping table full"; return false; }
    const uint32_t cap = f.cap_maps ? (f.cap_maps * 2 < kMaxMappings ? f.cap_maps * 2 : kMaxMappings) : kMapsInitial;
    auto* m = static_cast<Mapping*>(kmalloc(sizeof(Mapping) * uint64_t(cap)));
    if (!m) { f.why = "mapping table allocation"; return false; }
    if (f.nmaps) __builtin_memcpy(m, f.maps, sizeof(Mapping) * uint64_t(f.nmaps));
    kfree(f.maps); f.maps = m; f.cap_maps = cap;
    return true;
}
inline bool InsertMapping(File& f, const Mapping& m) {
    if (f.nmaps == f.cap_maps && !GrowMappings(f)) return false;
    uint32_t lo = 0, hi = f.nmaps;   // first index with va >= m.va
    while (lo < hi) { const uint32_t mid = (lo + hi) / 2; if (f.maps[mid].va < m.va) lo = mid + 1; else hi = mid; }
    if (f.nmaps > lo) __builtin_memmove(&f.maps[lo + 1], &f.maps[lo], sizeof(Mapping) * uint64_t(f.nmaps - lo));
    f.maps[lo] = m; ++f.nmaps; return true;
}
inline void EraseMapping(File& f, uint32_t i) { if (i + 1 < f.nmaps) __builtin_memmove(&f.maps[i], &f.maps[i + 1], sizeof(Mapping) * uint64_t(f.nmaps - i - 1)); --f.nmaps; }
inline uint8_t BindKind(const File& f, const BindOp& op, const Bo& bo) {
    const uint8_t kind = uint8_t(op.flags & VM_BIND_KIND_MASK);
    // Nouveau's VM_BIND flags specify the exact PTE kind, including pitch
    // (zero). Test and older providers can still inherit the BO kind.
    return kind || (f.dev && f.dev->tu102_page_experiment) ? kind : bo.kind();
}
// A kind the page experiment can map: uncompressed 0..6, and 0x08-0x0e once compression is
// admitted (BindApply demotes what cannot stay compressed).
inline bool BindKindValid(const File& f, uint8_t kind) {
    return kind <= 6 || (f.dev && f.dev->compression && nvgsp::gmmu::Tu102Compressible(kind));
}
// A compressible kind stays compressed only on a compressed BO whose whole binding gets 64 KiB
// or 2 MiB VRAM leaves (VmPages::Choose): VA, physical address and size 64 KiB aligned and no
// sparse region underneath (its SPT holes force 4 KiB leaves). Otherwise the binding gets the
// uncompressed kind, as nouveau demotes when no compressible page size fits (nouveau_bo.c).
inline bool CompressedBind(const File& f, const BindOp& o, const Bo& b) {
    constexpr uint64_t big = 64ull << 10;
    if (!f.dev || !f.dev->compression || !b.compressed || b.aper() != Aper::Vram ||
        f.dev->vm_max_page_shift < 16 || ((o.addr | (b.backing + o.bo_offset) | o.range) & (big - 1)))
        return false;
    for (uint32_t i = 0; i < f.nmaps; ++i)
        if (f.maps[i].sparse && Overlaps(f.maps[i], o.addr, o.addr + o.range)) return false;
    return true;
}
// Structural checks for a whole batch at submit (flags, alignment, handles, BO bounds).
// VA-state checks run per op at apply time (a batch may unmap and remap the same range).
inline int64_t BindCheck(File& f, const BindOp& o) {
    if (o.pad || (o.flags & ~(VM_BIND_SPARSE | VM_BIND_KIND_MASK))) return kEINVAL;   // NVK passes the PTE kind in flags 7:0
    if (!VaValid(f, o.addr, o.range)) return kEINVAL;
    if (o.op == VM_BIND_OP_MAP) {
        const bool sparse = o.flags & VM_BIND_SPARSE;
        if (!sparse) {
            Bo* b = FindBo(f, o.handle);
            if (!b || !b->handle_open) return kENOENT;
            if ((o.bo_offset & (kPage - 1)) || o.bo_offset + o.range > b->size || o.bo_offset + o.range < o.bo_offset) return kEINVAL;
            if (f.dev && f.dev->tu102_page_experiment && !BindKindValid(f, BindKind(f, o, *b))) return kEINVAL;
        } else if (o.handle || o.bo_offset) return kEINVAL;
        return 0;
    }
    if (o.op == VM_BIND_OP_UNMAP) return o.handle || o.bo_offset ? kEINVAL : 0;
    return kEINVAL;
}
inline int64_t BindState(const File& f, const BindOp& o) {
    const uint64_t end = o.addr + o.range;
    const bool sparse = o.flags & VM_BIND_SPARSE;
    if (o.op == VM_BIND_OP_MAP) {   // memory maps land in free VA or inside sparse regions; sparse regions in free VA
        for (uint32_t i = 0; i < f.nmaps; ++i) if (Overlaps(f.maps[i], o.addr, end) && (sparse || !f.maps[i].sparse)) return kEINVAL;
        return 0;
    }
    if (sparse)   // removing a sparse region: its memory mappings must go first (their PTEs would be lost)
        for (uint32_t i = 0; i < f.nmaps; ++i) if (!f.maps[i].sparse && Overlaps(f.maps[i], o.addr, end)) return kEBUSY;
    return 0;
}
inline int64_t BindApply(File& f, const BindOp& o) {
    if (int64_t e = BindState(f, o)) return e;
    const uint64_t va = o.addr, end = o.addr + o.range;
    if (o.op == VM_BIND_OP_MAP) {
        if (f.nmaps == f.cap_maps && !GrowMappings(f)) return kENOSPC;
        if (o.flags & VM_BIND_SPARSE) {
            if (!f.be->vas_unmap(f.be->ctx, f.vas, va, o.range, true)) { f.vm_poisoned = true; return kENOMEM; }
            return InsertMapping(f, {va, o.range, 0, 0, true}) ? 0 : kENOSPC;
        }
        Bo* b = FindBo(f, o.handle);
        if (!b) return kENOENT;
        uint8_t kind = BindKind(f, o, *b);
        if (f.dev && f.dev->compression && nvgsp::gmmu::Tu102Compressible(kind) && !CompressedBind(f, o, *b))
            kind = nvgsp::gmmu::Tu102UncompressedKind(kind);
        if (!f.be->vas_map(f.be->ctx, f.vas, va, b->aper(), b->backing, o.bo_offset, o.range, kind,
                           CacheGartBo(*b))) {
            // A failed backend operation might have published a prefix even
            // with no software mapping. Never recycle that BO in this VAS.
            RetainUntilInvalidate(f, *b);
            f.vm_poisoned = true;
            return kENOMEM;
        }
        ++b->refs;
        return InsertMapping(f, {va, o.range, o.bo_offset, b->handle, false, kind}) ? 0 : kENOSPC;
    }
    // UNMAP: one overlapped mapping of the requested kind at a time (memory-backed, or sparse
    // regions with UNMAP|SPARSE), splitting partial overlaps; restart after each change.
    const bool sparse_op = o.flags & VM_BIND_SPARSE;
    for (;;) {
        uint32_t i = 0;
        while (i < f.nmaps && !(f.maps[i].sparse == sparse_op && Overlaps(f.maps[i], va, end))) ++i;
        if (i == f.nmaps) return 0;
        const Mapping m = f.maps[i];
        const uint64_t a = m.va > va ? m.va : va, z = m.va + m.range < end ? m.va + m.range : end;
        if (m.va < a && z < m.va + m.range && f.nmaps == f.cap_maps && !GrowMappings(f)) return kENOSPC;
        // Split the hardware update at sparse reservations to restore the
        // right hole type even for a BO mapping which straddles an edge.
        for (uint64_t at = a; at < z;) {
            bool sparse_hole = false;
            uint64_t next = z;
            if (!m.sparse) for (uint32_t k = 0; k < f.nmaps; ++k) {
                const auto& r = f.maps[k];
                if (!r.sparse || r.va + r.range <= at) continue;
                if (r.va <= at) {
                    sparse_hole = true;
                    if (r.va + r.range < next) next = r.va + r.range;
                } else if (r.va < next) next = r.va;
                break;
            }
            if (!f.be->vas_unmap(f.be->ctx, f.vas, at, next - at, sparse_hole)) {
                f.vm_poisoned = true;
                return kENOMEM;
            }
            at = next;
        }
        EraseMapping(f, i);
        uint32_t pieces = 0;
        if (m.va < a) { Mapping l = m; l.range = a - m.va; l.split = !m.sparse; if (!InsertMapping(f, l)) return kENOSPC; ++pieces; }
        if (m.va + m.range > z) {
            Mapping r = m; r.va = z; r.range = m.va + m.range - z; r.split = !m.sparse; if (!m.sparse) r.bo_offset = m.bo_offset + (z - m.va);
            if (!InsertMapping(f, r)) return kENOSPC; ++pieces;
        }
        if (!m.sparse) if (Bo* b = FindBo(f, m.bo)) {
            RetainUntilInvalidate(f, *b);
            b->refs += pieces;
            BoPut(f, *b);
        }
    }
}
// An async job holds a reference on each BO it maps (taken at submit, dropped after it ran).
inline void JobBoRefs(File& f, const BindJob& j, bool take) {
    for (uint32_t i = 0; i < j.nops; ++i)
        if (j.ops[i].op == VM_BIND_OP_MAP && !(j.ops[i].flags & VM_BIND_SPARSE))
            if (Bo* b = FindBo(f, j.ops[i].handle)) { if (take) ++b->refs; else BoPut(f, *b); }
}
// None of these binds ran, so only their queue references and fences need retiring.
inline void CancelBindJobs(File& f) {
    while (f.job_count) {
        BindJob& j = f.jobs[f.job_head];
        if (f.be) JobBoRefs(f, j, false);
        GpuFenceCompleteError(j.done, int32_t(kESRCH));
        GpuFenceUnref(j.done);
        for (uint32_t i = 0; i < j.nwaits; ++i) GpuFenceUnref(j.waits[i]);
        j = BindJob{};
        f.job_head = (f.job_head + 1) % kMaxBindJobs;
        --f.job_count;
    }
}
inline bool NeedsTopologyDrain(const File& f, const BindOp* ops, uint32_t n) {
    if (!f.dev || (f.dev->vm_max_page_shift <= 12 && !f.dev->gart_l2_cache)) return false;
    for (uint32_t i = 0; i < n; ++i) if (ops[i].op == VM_BIND_OP_UNMAP) return true;
    return false;
}
// Drain before replacing a split PDE or retiring CPU pages that could have
// dirty GPU L2 lines. In cached mode the completion fence proves writeback.
inline bool TopologyDrained(File& f) {
    for (auto& c : f.channels) {
        if (!c.used) continue;
        if (c.dead || f.be->chan_error(f.be->ctx, c.hw)) {
            f.vm_poisoned = true;
            return false;
        }
        if (!c.in_count) continue;
        const auto& last = c.inflight[(c.in_head + c.in_count - 1) % kMaxInflight];
        if (int32_t(f.be->chan_completed(f.be->ctx, c.hw) - last.seqno) < 0) return false;
    }
    return true;
}
inline bool HoldExecForTopology(const File& f) {
    if (f.vm_sync_drains) return true;
    if (!f.job_count) return false;
    const auto& j = f.jobs[f.job_head];
    if (!NeedsTopologyDrain(f, j.ops, j.nops)) return false;
    for (uint32_t i = 0; i < j.nwaits; ++i)
        if (GpuFenceState(j.waits[i]) != 1) return false;
    return true;
}
inline int64_t RunOps(File& f, const BindOp* ops, uint32_t n) {
    if (f.vm_poisoned) return -5;
    int64_t rc = 0;
    for (uint32_t i = 0; i < n && !rc; ++i) rc = BindApply(f, ops[i]);
    if (!f.be->vas_flush(f.be->ctx, f.vas)) {
        f.vm_poisoned = true;
        if (!rc) rc = -5;
    }
    if (!f.vm_poisoned) RetireInvalidatedBos(f);
    else for (auto& channel : f.channels) if (channel.used) channel.dead = true;
    return rc;
}
// Runs queued async binds whose waits have completed, in order. Called on every ioctl and by
// the live glue's poller.
inline void PumpExec(File& f);
inline void Pump(File& f) {
    if (f.vm_sync_drains) return;
    while (f.job_count) {
        BindJob& j = f.jobs[f.job_head];
        bool ready = true, failed = f.vm_poisoned;
        for (uint32_t i = 0; i < j.nwaits; ++i) { const uint32_t st = GpuFenceState(j.waits[i]); ready &= st != 0; failed |= st == 2; }
        if (!ready && !failed) return;
        if (!failed && NeedsTopologyDrain(f, j.ops, j.nops) && !TopologyDrained(f)) {
            if (!f.vm_poisoned) return;
            failed = true;
        }
        const int64_t rc = failed ? -5 : RunOps(f, j.ops, j.nops);
        JobBoRefs(f, j, false);
        GpuFenceComplete(j.done, rc == 0);
        for (uint32_t i = 0; i < j.nwaits; ++i) GpuFenceUnref(j.waits[i]);
        GpuFenceUnref(j.done);
        j = BindJob{};
        f.job_head = (f.job_head + 1) % kMaxBindJobs; --f.job_count;
    }
}
inline int64_t ReadSyncs(File& f, const UserAccess& u, uint64_t ptr, uint32_t count, SyncDesc* out) {
    if (count > kMaxJobSyncs) { f.why = "too many syncs"; return kEINVAL; }
    if (count && !u.read(u.ctx, out, ptr, uint64_t(count) * sizeof(SyncDesc))) return kEFAULT;
    for (uint32_t i = 0; i < count; ++i) {
        if (out[i].flags != SYNC_SYNCOBJ && out[i].flags != SYNC_TIMELINE_SYNCOBJ) { f.why = "sync type"; return kEINVAL; }
        if (out[i].flags == SYNC_SYNCOBJ && out[i].timeline_value) { f.why = "binary sync with a point"; return kEINVAL; }
        GpuSync* s = f.syncs.Get(out[i].handle);
        if (!s) { f.why = "sync handle"; return kEINVAL; }
        GpuSyncUnref(s);
    }
    return 0;
}
inline int64_t VmBindIoctl(File& f, const UserAccess& u, uint64_t arg) {
    VmBind v{};
    if (!u.read(u.ctx, &v, arg, sizeof(v))) return kEFAULT;
    if (!f.vm_init || !f.be) return kEINVAL;
    if (f.vm_poisoned) return -5;
    if (f.abandoned) return kENODEV;
    if ((v.flags & ~VM_BIND_RUN_ASYNC) || !v.op_count || v.op_count > kMaxBindOps) return kEINVAL;
    const bool async = v.flags & VM_BIND_RUN_ASYNC;
    if (!async && (v.wait_count || v.sig_count)) return kEINVAL;   // sync binds take no syncs
    BindOp ops[kMaxBindOps];
    if (!u.read(u.ctx, ops, v.op_ptr, uint64_t(v.op_count) * sizeof(BindOp))) return kEFAULT;
    for (uint32_t i = 0; i < v.op_count; ++i) if (int64_t e = BindCheck(f, ops[i])) return e;
    if (!async) {   // in order: earlier async binds run first
        const uint64_t deadline = u.now_ns(u.ctx) + 15000000000ull;
        bool slept = false;
        while (f.job_count) {
            PumpExec(f);
            Pump(f);
            if (!f.job_count) break;
            if (u.now_ns(u.ctx) >= deadline) return kEBUSY;
            if (!u.sleep_tick(u.ctx)) return -4;
            if (f.abandoned) return kENODEV;
            slept = true;
        }
        if (NeedsTopologyDrain(f, ops, v.op_count) && !f.vm_poisoned) {
            ++f.vm_sync_drains;
            int64_t drain_result = 0;
            while (!TopologyDrained(f)) {
                if (f.vm_poisoned) { drain_result = -5; break; }
                if (u.now_ns(u.ctx) >= deadline) { drain_result = kEBUSY; break; }
                if (!u.sleep_tick(u.ctx)) { drain_result = -4; break; }
                if (f.abandoned) { drain_result = kENODEV; break; }
                slept = true;
            }
            --f.vm_sync_drains;
            if (drain_result) return drain_result;
        }
        // The sleep dropped the file lock: a BO may have closed or the VAS changed meanwhile.
        if (slept) for (uint32_t i = 0; i < v.op_count; ++i) if (int64_t e = BindCheck(f, ops[i])) return e;
        return RunOps(f, ops, v.op_count);
    }
    SyncDesc waits[kMaxJobSyncs], sigs[kMaxJobSyncs];
    if (int64_t e = ReadSyncs(f, u, v.wait_ptr, v.wait_count, waits)) return e;
    if (int64_t e = ReadSyncs(f, u, v.sig_ptr, v.sig_count, sigs)) return e;
    if (f.job_count == kMaxBindJobs) return kEBUSY;
    BindJob& j = f.jobs[(f.job_head + f.job_count) % kMaxBindJobs];
    j = BindJob{}; j.used = true; j.nops = v.op_count;
    for (uint32_t i = 0; i < v.op_count; ++i) j.ops[i] = ops[i];
    for (uint32_t i = 0; i < v.wait_count; ++i) {
        GpuSync* s = f.syncs.Get(waits[i].handle);
        GpuFence* fe = SyncPointFence(s, waits[i].timeline_value); GpuSyncUnref(s);
        if (!fe) { for (uint32_t k = 0; k < j.nwaits; ++k) GpuFenceUnref(j.waits[k]); j = BindJob{}; return kEINVAL; }   // nothing submitted yet
        j.waits[j.nwaits++] = fe;
    }
    j.done = GpuFenceCreate(false);
    if (!j.done) { for (uint32_t k = 0; k < j.nwaits; ++k) GpuFenceUnref(j.waits[k]); j = BindJob{}; return kENOMEM; }
    for (uint32_t i = 0; i < v.sig_count; ++i) { GpuSync* s = f.syncs.Get(sigs[i].handle); SyncPointSignal(s, sigs[i].timeline_value, j.done); GpuSyncUnref(s); }
    JobBoRefs(f, j, true);
    ++f.job_count;
    Pump(f);
    return 0;
}

// ---- M5.3: EXEC ----------------------------------------------------------------------------
struct Exec { uint32_t channel, push_count, wait_count, sig_count; uint64_t wait_ptr, sig_ptr, push_ptr; };
static_assert(sizeof(Exec) == 40);
constexpr uint32_t EXEC_PUSH_NO_PREFETCH = 1;

#include "nv_drm_exec_dump.inc"

inline void FreeJob(ExecJob* j, bool ok) {
    for (uint32_t i = 0; i < j->nwaits; ++i) GpuFenceUnref(j->waits[i]);
    if (j->done) { GpuFenceComplete(j->done, ok); GpuFenceUnref(j->done); }
    kfree(j);
}
// A queued job of a dead context: dropped unrun, its fence signalled with `error`.
inline void KillJob(ExecJob* j, int32_t error) {
    for (uint32_t i = 0; i < j->nwaits; ++i) GpuFenceUnref(j->waits[i]);
    if (j->done) { GpuFenceCompleteError(j->done, error); GpuFenceUnref(j->done); }
    kfree(j);
    ExecHealthAdd(g_execHealth.killed_queued);
}
// Retire what the GPU finished; then submit queued jobs whose waits completed, in order.
inline void PumpChannel(File& f, Channel& c) {
    if (f.vm_poisoned) c.dead = true;
    if (!c.dead && f.be->chan_error(f.be->ctx, c.hw)) c.dead = true;
    const uint32_t done = f.be->chan_completed(f.be->ctx, c.hw);
    while (c.in_count) {
        auto& x = c.inflight[c.in_head];
        const bool completed = int32_t(done - x.seqno) >= 0;
        if (!completed && !c.dead && !c.kill_error) break;
        if (completed) GpuFenceComplete(x.fence, true);
        else if (c.kill_error) { GpuFenceCompleteError(x.fence, c.kill_error); ExecHealthAdd(g_execHealth.killed_inflight); }
        else GpuFenceComplete(x.fence, false);   // RC / MMU fault: the owner's own waits see -EIO
        if (x.submit_us | x.dump_cookie) {
            if (x.submit_us) nvgpustats::g_stats.Complete(c.hw, x.queued_us, x.submit_us);
            if (x.dump_cookie) CaptureFinish(x.dump_cookie, completed);
        }
        GpuFenceUnref(x.fence); x = {};
        c.in_head = (c.in_head + 1) % kMaxInflight; --c.in_count;
    }
    while (c.job_count) {
        ExecJob* j = c.jobs[c.job_head];
        if (c.cancel_queued || c.kill_error) {   // dead context: never run, signal -ESRCH
            if (j->dump_cookie) CaptureFinish(j->dump_cookie, false);
            KillJob(j, int32_t(kESRCH));
            c.jobs[c.job_head] = nullptr; c.job_head = (c.job_head + 1) % kMaxExecJobs; --c.job_count;
            continue;
        }
        // A wait signalled with an error (another file's dead context) is ready, not failed:
        // upstream drm_sched runs such a job. Only state 2 (this driver's own failures) fails it.
        bool ready = true, failed = c.dead;
        for (uint32_t i = 0; i < j->nwaits; ++i) { const uint32_t st = GpuFenceState(j->waits[i]); ready &= st != 0; failed |= st == 2; }
        if (!ready && !failed) return;
        if (!failed) {
            if (HoldExecForTopology(f)) return;
            if (c.in_count == kMaxInflight) return;
            uint64_t va[kMaxPushes]; uint32_t dw[kMaxPushes]; uint8_t np[kMaxPushes];
            for (uint32_t i = 0; i < j->npush; ++i) { va[i] = j->push[i].va; dw[i] = j->push[i].va_len / 4; np[i] = (j->push[i].flags & EXEC_PUSH_NO_PREFETCH) ? 1 : 0; }
            const uint32_t seq = c.next_seqno;
            if (!f.be->chan_submit(f.be->ctx, c.hw, va, dw, np, j->npush, seq)) {
                if (!f.be->chan_error(f.be->ctx, c.hw)) return;   // ring full: later
                c.dead = true; continue;                          // schedule/bind failed: fail this and later jobs now
            }
            ++c.next_seqno;
            auto& x = c.inflight[(c.in_head + c.in_count) % kMaxInflight];
            x.seqno = seq; x.fence = j->done; j->done = nullptr; ++c.in_count;
            if (j->queued_us | j->dump_cookie) {
                if (j->queued_us) { x.queued_us = j->queued_us; x.submit_us = nvgpustats::g_stats.Submit(c.hw, j->queued_us); }
                if (j->dump_cookie) { x.dump_cookie = j->dump_cookie; CaptureSubmit(j->dump_cookie, seq); }
            }
        } else if (j->dump_cookie) {
            CaptureFinish(j->dump_cookie, false);
        }
        FreeJob(j, false);   // a failed wait or dead channel fails its fence
        c.jobs[c.job_head] = nullptr; c.job_head = (c.job_head + 1) % kMaxExecJobs; --c.job_count;
    }
}
inline void PumpExec(File& f) { for (auto& c : f.channels) if (c.used && (c.job_count || c.in_count)) PumpChannel(f, c); }
// CHANNEL_FREE / close: the context is gone, so nothing it queued will run and what is in
// flight is abandoned. Its fences are signalled with an error (queued -ESRCH, in flight
// -ENODEV) instead of failed: an importer's EXEC or wait on them (Xwayland compositing a
// crashed client, 2 Dec int30j) proceeds instead of failing in turn.
inline void ChannelTeardown(File& f, Channel& c) {
    while (c.job_count) {
        auto*& job = c.jobs[c.job_head];
        if (job->dump_cookie) CaptureFinish(job->dump_cookie, false);
        KillJob(job, int32_t(kESRCH)); job = nullptr;
        c.job_head = (c.job_head + 1) % kMaxExecJobs; --c.job_count;
    }
    if (f.be) {
        c.dead = true;
        if (!c.kill_error) c.kill_error = int32_t(kENODEV);
        PumpChannel(f, c);
        if (!f.be->chan_destroy(f.be->ctx, c.hw)) f.vm_poisoned = true;
    }
    c.used = false;
}
inline void PrimeNoteExec(File& f, GpuFence* done);   // nv_drm_prime.h
// What a full channel's head job is waiting for (for the full-wait report).
inline void ExecFullWaitDescribe(File& f, Channel& c, ExecFullWaitReport& r) {
    r.reason = "none"; r.fence = nullptr; r.fence_point = 0; r.head_waits = 0; r.in_count = c.in_count; r.hw = c.hw;
    if (!c.job_count) return;
    if (c.dead || c.kill_error || c.cancel_queued) { r.reason = "dead"; return; }
    const ExecJob* j = c.jobs[c.job_head];
    r.head_waits = j->nwaits;
    for (uint32_t i = 0; i < j->nwaits; ++i)
        if (!GpuFenceState(j->waits[i])) { r.reason = "fence"; r.fence = j->waits[i]; r.fence_point = j->waits[i]->point; return; }
    if (c.in_count == kMaxInflight) r.reason = "inflight_full";
    else if (HoldExecForTopology(f)) r.reason = "topology";
    else r.reason = "ring";
}
inline void ExecFullWaitEmit(ExecFullWaitReport& r) {
    ExecHealthAdd(g_execHealth.full_wait_reports);
    if (auto* log = g_execFullWaitLog) log(r);
}
inline int64_t ExecIoctl(File& f, const UserAccess& u, uint64_t arg) {
    Exec e{};
    if (!u.read(u.ctx, &e, arg, sizeof(e))) return kEFAULT;
    if (!f.be) return kENOTTY;
    if (f.vm_poisoned) return -5;
    Channel* c = FindChannel(f, e.channel);
    if (!c) return kENOENT;
    if (c->dead || f.abandoned) return kENODEV;   // as nouveau after a channel kill
    if (e.push_count > ExecPushLimit(f.dev) || e.wait_count > 16 || e.sig_count > 16) { f.why = "exec counts"; return kEINVAL; }
    PumpChannel(f, *c);
    if (c->job_count == kMaxExecJobs) {
        // Queue full (16 jobs waiting on fences or ring room; the GPFIFO itself has 512
        // entries and 64 in-flight slots). Upstream nouveau never fails EXEC for this, and
        // NVK maps any EXEC error to VK_ERROR_DEVICE_LOST (Xwayland/zink, int30j), so block
        // until the head job leaves. Each tick pumps every channel of the file: the head's
        // waits are fences that existed before it was queued, so they complete (or a dead
        // producer's are signalled by Abandon/teardown) without anything behind it.
        // sleep_tick drops the file lock and returns false on a signal or fatal wake.
        ExecHealthAdd(g_execHealth.full_waits);
        const uint64_t begin = u.now_ns(u.ctx);
        int64_t rc = 0;
        // Long blocks are named (pid, channel, time, the fence the head job waits on). Not
        // capped: the head job waits only on fences that existed before it, a dead producer's
        // are signalled by Abandon/teardown, and failing EXEC is DEVICE_LOST in NVK. A signal
        // or fatal wake still ends it (-EINTR; drmIoctl restarts an interrupted EXEC).
        ExecFullWaitReport report{};
        report.tgid = u.tgid; report.channel = e.channel; report.executable = u.executable;
        uint64_t nextReport = begin + kExecFullWaitLogNs;
        bool reported = false;
        for (;;) {
            if (const uint64_t now = u.now_ns(u.ctx); now >= nextReport) {
                ExecFullWaitDescribe(f, *c, report);
                report.waited_us = (now - begin) / 1000; report.done = false; report.rc = 0;
                ExecFullWaitEmit(report);
                reported = true; nextReport = now + kExecFullWaitRepeatNs;
            }
            if (!u.sleep_tick(u.ctx)) { rc = kEINTR; ExecHealthAdd(g_execHealth.full_wait_interrupted); break; }
            // The sleep released the file lock: the channel may be gone or dead now.
            if (f.vm_poisoned) { rc = -5; break; }
            c = FindChannel(f, e.channel);
            if (!c) { rc = kENOENT; break; }
            if (c->dead || f.abandoned) { rc = kENODEV; break; }
            PumpExec(f);
            if (c->job_count < kMaxExecJobs) break;
        }
        const uint64_t us = (u.now_ns(u.ctx) - begin) / 1000;
        if (reported || us * 1000 >= kExecFullWaitLogNs) {
            if (c && FindChannel(f, e.channel) == c) ExecFullWaitDescribe(f, *c, report);
            else { report.reason = "gone"; report.fence = nullptr; }
            report.waited_us = us; report.done = true; report.rc = rc;
            ExecFullWaitEmit(report);
        }
        uint64_t prev = __atomic_load_n(&g_execHealth.full_wait_max_us, __ATOMIC_RELAXED);
        while (us > prev && !__atomic_compare_exchange_n(&g_execHealth.full_wait_max_us, &prev, us, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        if (rc) return rc;
    }
    // Read the syncobjs only now: a blocked EXEC dropped the file lock, and a handle may
    // have been destroyed meanwhile (ReadSyncs validates them).
    SyncDesc waits[16], sigs[16];
    if (int64_t r = ReadSyncs(f, u, e.wait_ptr, e.wait_count, waits)) return r;
    if (int64_t r = ReadSyncs(f, u, e.sig_ptr, e.sig_count, sigs)) return r;
    if (u.tgid) { f.last_user_tgid = u.tgid; f.last_user_group = u.group; }
    auto* j = static_cast<ExecJob*>(kmalloc(sizeof(ExecJob)));
    if (!j) return kENOMEM;
    __builtin_memset(j, 0, sizeof(*j));
    j->npush = e.push_count;
    if (e.push_count && !u.read(u.ctx, j->push, e.push_ptr, uint64_t(e.push_count) * sizeof(ExecPush))) { kfree(j); return kEFAULT; }
    for (uint32_t i = 0; i < j->npush; ++i)
        if (!j->push[i].va_len || (j->push[i].va_len & 3) || (j->push[i].va & 3) || (j->push[i].flags & ~EXEC_PUSH_NO_PREFETCH) ||
            j->push[i].va_len / 4 >= (1u << 21)) { f.why = "push va/len/flags"; kfree(j); return kEINVAL; }
    for (uint32_t i = 0; i < e.wait_count; ++i) {
        GpuSync* s = f.syncs.Get(waits[i].handle);
        GpuFence* fe = SyncPointFence(s, waits[i].timeline_value); GpuSyncUnref(s);
        if (!fe) { f.why = "exec wait on a syncobj with no fence"; FreeJob(j, false); return kEINVAL; }
        j->waits[j->nwaits++] = fe;
    }
    j->done = GpuFenceCreate(false);
    if (!j->done) { FreeJob(j, false); return kENOMEM; }
    for (uint32_t i = 0; i < e.sig_count; ++i) { GpuSync* s = f.syncs.Get(sigs[i].handle); SyncPointSignal(s, sigs[i].timeline_value, j->done); GpuSyncUnref(s); }
    GpuFenceRef(j->done); GpuFenceUnref(f.last_exec); f.last_exec = j->done;
    PrimeNoteExec(f, j->done);   // implicit-sync fallback for shared BOs (nv_drm_prime.h)
    if (nvgpustats::g_stats.Enabled() && c->engine == 0x01) j->queued_us = nvgpustats::g_stats.Queued();   // off: this branch only
    if (const uint32_t pid = __atomic_load_n(&g_execCapturePid, __ATOMIC_ACQUIRE); pid && pid == f.capture_pid)
        j->dump_cookie = CaptureExec(f, *c, *j, e.sig_count);
    c->jobs[(c->job_head + c->job_count) % kMaxExecJobs] = j; ++c->job_count;
    PumpChannel(f, *c);
    return 0;
}
inline bool File::Close() {
    CancelBindJobs(*this);
    for (auto& c : channels) if (c.used) ChannelTeardown(*this, c);
    // Destroy the hardware address space before releasing BOs, including
    // any whose last binding could not be invalidated. A failed close
    // intentionally pins uncertain backing for the rest of this boot.
    const bool backingSafe = be && (!vm_init || be->vas_destroy(be->ctx, vas));
    if (backingSafe) {
        RetireInvalidatedBos(*this);
        for (uint32_t i = 0; i < nmaps; ++i) if (!maps[i].sparse) { Bo* b = FindBo(*this, maps[i].bo); if (b) BoPut(*this, *b); }
        nmaps = 0;
        bos.each([&](Bo& b) { if (b.handle && b.handle_open) { b.handle_open = false; BoPut(*this, b); } });
    } else {
        // Failed checked teardown deliberately retains each backing reference.
        // Keep its original owner alive after the File and BO table disappear.
        bos.each([&](Bo& b) {
            if (!b.handle) return;
            if (b.shared) SharedMarkQuarantined(b.shared);
            else MemoryOwnerQuarantine(b.memory_owner, b.size);
        });
    }
    MemoryOwnerClose(memory_owner); memory_owner = nullptr;
    kfree(maps); maps = nullptr; nmaps = cap_maps = 0;
    bos.release();
    GpuFenceUnref(last_exec); last_exec = nullptr;
    syncs.CloseAll();
    return !be || backingSafe;
}

// ---- context death -------------------------------------------------------------------------
// The thread group that last submitted on this file began exiting (nv_drm.cpp, from the
// scheduler's group-exit / fatal-signal paths). Its descriptors close only after every thread
// has stopped, which can take a long time (a Wine crash handler, a thread stuck in the kernel),
// and meanwhile the compositor and Xwayland wait on its fences (int30j: Glass 590 ms, then
// Xwayland's queue filled). Upstream drm_sched_entity_flush/_kill + nouveau_fence_context_kill:
//   fatal signal: queued binds and EXECs are cancelled at once, with fences signalled -ESRCH;
//   any exit:     after kAbandonGraceNs, queued binds and EXECs -ESRCH, in-flight EXECs -ENODEV.
// The fences complete with an error (state 1), so waiters wake and dependent jobs in other
// files run. Later EXECs on the file fail -ENODEV. The VAS and BOs stay until close.
constexpr uint64_t kAbandonGraceNs = 1000000000ull;   // MAX_WAIT_SCHED_ENTITY_Q_EMPTY: 1 s
inline bool AbandonMatches(const File& f, uint32_t tgid, uint64_t group) {
    return tgid && f.last_user_tgid == tgid && (!group || !f.last_user_group || f.last_user_group == group);
}
// Caller holds the file lock (live: the poller). Idempotent; call again to apply the grace.
inline void PumpAbandoned(File& f, uint64_t now) {
    if (!f.abandoned || !f.be) return;
    const bool expired = now - f.abandon_ns >= kAbandonGraceNs;
    if (f.abandon_fatal || expired) CancelBindJobs(f);
    else Pump(f);   // retain bind-before-EXEC order during the ordinary exit grace
    for (auto& c : f.channels) {
        if (!c.used) continue;
        if (f.abandon_fatal || expired) c.cancel_queued = true;
        if (expired && !c.kill_error) c.kill_error = int32_t(kENODEV);
        if (c.job_count || c.in_count) PumpChannel(f, c);
    }
}
inline void Abandon(File& f, uint64_t now, bool fatal) {
    if (!f.abandoned) { f.abandoned = true; f.abandon_ns = now; ExecHealthAdd(g_execHealth.abandoned_files); }
    if (fatal) f.abandon_fatal = true;
    PumpAbandoned(f, now);
}
// True while the file still owes an error completion (the poller keeps visiting it).
inline bool AbandonPending(const File& f) {
    if (!f.abandoned) return false;
    if (f.job_count) return true;
    for (const auto& c : f.channels) if (c.used && (c.job_count || c.in_count)) return true;
    return false;
}

// Which lock an ioctl needs on the live node (nv_drm.cpp), 28 Nov: BG3's upload threads
// serialised on the per-file mutex. Syncobj handles live in the self-locked GpuSyncTable and
// their fences are refcounted, so syncobj ioctls (and VERSION/GET_CAP) run without the file
// lock and never pump. Waits sleep unlocked and only opportunistically pump first. Everything
// that touches BOs, the VAS, channels or job queues keeps the file lock.
enum class IoctlLock : uint8_t { None, Wait, File };
inline IoctlLock IoctlLockClass(uint64_t cmd) {
    if (IocType(cmd) != 'd') return IoctlLock::File;
    switch (IocNr(cmd)) {
        case NR_VERSION: case NR_GET_CAP:
        case NR_SYNCOBJ_CREATE: case NR_SYNCOBJ_DESTROY: case NR_SYNCOBJ_RESET: case NR_SYNCOBJ_SIGNAL:
        case NR_SYNCOBJ_QUERY: case NR_SYNCOBJ_TIMELINE_SIGNAL: case NR_SYNCOBJ_TRANSFER:
            return IoctlLock::None;
        case NR_SYNCOBJ_WAIT: case NR_SYNCOBJ_TIMELINE_WAIT:
            return IoctlLock::Wait;
        default:
            return IoctlLock::File;
    }
}

// pump=false: the caller does not hold the file lock (syncobj waits sleep unlocked), so the
// VM_BIND queue and channel rings must not be touched (27 Nov panic: an unlocked wait's
// PumpExec raced the poller and dereferenced a freed job slot in PumpChannel).
inline int64_t Ioctl(File& f, const UserAccess& u, uint64_t cmd, uint64_t arg, bool pump = true) {
    if (IocType(cmd) != 'd' || !f.dev || !f.dev->valid) return kENOTTY;
    const uint32_t nr = IocNr(cmd), size = IocSize(cmd);
    auto sized = [&](uint32_t want) { return size == want; };
    NvGetparam getparam{};
    if (nr == kDrmCommandBase + NV_GETPARAM) {
        if (!sized(sizeof(getparam))) return kEINVAL;
        if (!u.read(u.ctx, &getparam, arg, sizeof(getparam))) return kEFAULT;
        // A single copy of the request selects the query before any pumping.
        // GETPARAM is file-locked; this query never advances either queue.
        if (getparam.param == GP_BROOK_ZCULL_CTXSW_BOUND_V1)
            return GetChannelZcullCtxswBound(f, u, arg, getparam);
    }
    if (pump && f.be && f.job_count) Pump(f);
    if (pump && f.be) PumpExec(f);
    switch (nr) {
        case NR_VERSION: return sized(sizeof(DrmVersion)) ? Version(f, u, arg) : kEINVAL;
        case NR_GET_CAP: return sized(sizeof(DrmGetCap)) ? GetCap(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_CREATE: return sized(sizeof(DrmSyncobjCreate)) ? SyncobjCreate(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_DESTROY: return sized(sizeof(DrmSyncobjDestroy)) ? SyncobjDestroy(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_WAIT: return sized(sizeof(DrmSyncobjWait)) ? SyncobjWait(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_RESET: return sized(sizeof(DrmSyncobjArray)) ? SyncobjArray(f, u, arg, false) : kEINVAL;
        case NR_SYNCOBJ_SIGNAL: return sized(sizeof(DrmSyncobjArray)) ? SyncobjArray(f, u, arg, true) : kEINVAL;
        case NR_SYNCOBJ_TIMELINE_WAIT: return sized(sizeof(DrmTimelineWait)) ? TimelineWait(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_QUERY: return sized(sizeof(DrmTimelineArray)) ? TimelineQuery(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_TIMELINE_SIGNAL: return sized(sizeof(DrmTimelineArray)) ? TimelineSignal(f, u, arg) : kEINVAL;
        case NR_SYNCOBJ_TRANSFER: return sized(sizeof(DrmSyncobjTransfer)) ? SyncobjTransfer(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GETPARAM: return Getparam(f, u, arg, getparam);
        case kDrmCommandBase + NV_VM_INIT: return sized(sizeof(NvVmInit)) ? VmInit(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_CHANNEL_ALLOC: return sized(sizeof(NvChannelAlloc)) ? ChannelAlloc(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_CHANNEL_FREE: return sized(sizeof(NvChannelFree)) ? ChannelFree(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_NVIF: return Nvif(f, u, arg, size);
        case NR_GEM_CLOSE: return sized(sizeof(GemClose)) ? GemCloseIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GEM_NEW: return sized(sizeof(GemNew)) ? GemNewIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GEM_INFO: return sized(sizeof(GemInfo)) ? GemInfoIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GEM_CPU_PREP: return sized(sizeof(CpuPrep)) ? CpuPrepIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GEM_CPU_FINI: return sized(sizeof(CpuPrep)) ? 0 : kEINVAL;
        case kDrmCommandBase + NV_VM_BIND: return sized(sizeof(VmBind)) ? VmBindIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_EXEC: return sized(sizeof(Exec)) ? ExecIoctl(f, u, arg) : kEINVAL;
        case kDrmCommandBase + NV_GET_ZCULL_INFO:
            return sized(sizeof(NvZcullInfo)) ? GetZcullInfo(f, u, arg) : kEINVAL;
        default: return kENOTTY;
    }
}

}  // namespace brook::nvdrm

#include "nv_drm_prime.h"
