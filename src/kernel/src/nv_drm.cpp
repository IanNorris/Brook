#include "nv_drm.h"
#include "boot_features.h"
#include "memory/heap.h"
#include "sync/kmutex.h"
#include "string.h"
#include "vfs.h"
#include "process.h"
#include "scheduler.h"
#include "apic.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_poll.h"
#include "syscall_time.h"
#include "kprintf.h"
#include "klog.h"
#include "memory/mapping_ranges.h"
#include "nv_gsp_live.h"
#include "memory/virtual_memory.h"
#include "nv_vram_dump.h"
#include "net.h"
#include "build_info.h"

namespace brook {
namespace {
nvdrm::DeviceInfo g_dev;
const nvdrm::Backend* g_be = nullptr;
// PRIME: a shared BO's backing is freed by whichever file or dmabuf fd drops the last
// reference, so allocations and frees from different files must not interleave in the
// backend's allocator. Files see this wrapper; it serialises alloc/free under one lock.
const nvdrm::Backend* g_raw = nullptr;
nvdrm::Backend g_locked{};
KMutex g_allocLock;
struct AllocGuard { AllocGuard() { KMutexLock(&g_allocLock); } ~AllocGuard() { KMutexUnlock(&g_allocLock); } };
const nvdrm::Backend* LockedBackend(const nvdrm::Backend* raw) {
    if (!raw) return nullptr;
    KMutexInit(&g_allocLock);
    g_raw = raw; g_locked = *raw;
    g_locked.vram_alloc = [](void* c, uint64_t b, uint64_t a, uint64_t* pa) { AllocGuard g; return g_raw->vram_alloc(c, b, a, pa); };
    g_locked.vram_free = [](void* c, uint64_t pa, uint64_t b) { AllocGuard g; g_raw->vram_free(c, pa, b); };
    g_locked.sys_alloc = [](void* c, uint64_t b, uint64_t* k) { AllocGuard g; return g_raw->sys_alloc(c, b, k); };
    g_locked.sys_free = [](void* c, uint64_t k) { AllocGuard g; g_raw->sys_free(c, k); };
    return &g_locked;
}
volatile bool g_published = false;
bool g_marker = false;   // /etc/nv-drm, read once at publish
bool g_completionWaitWake = false;
bool MarkerExists(const char* path) { auto* f = VfsOpen(path, VFS_O_STREAM); if (!f) return false; VfsRelease(f); return true; }
char g_attrUevent[96], g_attrDevice[16], g_attrSubVendor[16], g_attrSubDevice[16], g_attrRevision[16];
struct Attr { const char* path; const char* content; };
Attr g_attrs[7];
}  // namespace

struct NvDrmFile {
    uint32_t references;
    KMutex lock;
    nvdrm::File core;
    uint64_t lastPollMs;
    uint32_t slowGlassWaits, glassWaitTimeouts;
};

// ---- completion poller: queued binds/execs and in-flight fences advance without an ioctl.
namespace {
// Open renderD130 files. Each one that runs VM_INIT takes one of nv_gsp_live.cpp's kMaxVas
// (64) VAS slots, and Xwayland, Steam and Wine hold several files apiece; 32 would bound VAS
// use below its capacity. A full table refuses the open (counted, logged at powers of two).
constexpr uint32_t kMaxFiles = 128;
uint64_t g_fileOpenRefusals = 0;
NvDrmFile* g_files[kMaxFiles];
KMutex g_filesLock{};
bool g_pollerStarted = false;
IrqSpinLock g_completionLock;
BdwWaitSlots<Process, 1> g_completionWaiter;
bool g_completionIrqActive = false;
uint64_t g_completionWatchdogs = 0;
void SignalCompletionWorkerLocked() {
    g_completionWaiter.Signal([](Process* worker) {
        SchedulerUnblock(worker);
        ApicSendRescheduleIpi(ApicGetId());
    });
}

void WaitForCompletionWorker(uint64_t generation, uint64_t ms, bool inflight) {
    if (!__atomic_load_n(&g_completionIrqActive, __ATOMIC_ACQUIRE)) {
        SchedulerSleepMs(ms);
        return;
    }
    auto* self = ProcessCurrent();
    unsigned slot = 0;
    const auto flags = IrqSpinLockAcquire(&g_completionLock);
    const auto arm = g_completionIrqActive ? g_completionWaiter.Arm(self, generation, slot) : BdwWaitArm::Full;
    IrqSpinLockRelease(&g_completionLock, flags);
    if (arm == BdwWaitArm::Stale) return;
    if (arm == BdwWaitArm::Full) { SchedulerSleepMs(ms); return; }
    self->wakeupTick = ApicTickCount() + ms;
    SchedulerBlock(self);
    const auto disarmFlags = IrqSpinLockAcquire(&g_completionLock);
    if (g_completionWaiter.Disarm(self, slot) && inflight)
        __atomic_fetch_add(&g_completionWatchdogs, uint64_t(1), __ATOMIC_RELAXED);
    IrqSpinLockRelease(&g_completionLock, disarmFlags);
    __atomic_store_n(&self->pendingWakeup, 0, __ATOMIC_RELEASE);
}
KMutex g_memoryOwnersLock{};
nvdrm::MemoryOwner* g_memoryOwners = nullptr;
void PruneMemoryOwners() { // registry lock held
    auto** link = &g_memoryOwners;
    while (auto* owner = *link) {
        if (__atomic_load_n(&owner->refs, __ATOMIC_ACQUIRE) == 1) {
            *link = owner->next;
            nvdrm::MemoryOwnerUnref(owner);
        } else link = &owner->next;
    }
}
void RegisterMemoryOwner(nvdrm::MemoryOwner* owner) {
    KMutexLock(&g_memoryOwnersLock);
    PruneMemoryOwners();
    nvdrm::MemoryOwnerRef(owner);
    owner->next = g_memoryOwners;
    g_memoryOwners = owner;
    KMutexUnlock(&g_memoryOwnersLock);
}
// 1 ms cadence while busy and for kHotMs after (a synchronous submit/wait loop goes idle between
// frames; a 20 ms idle sleep then capped NVK at ~50 fps, offscreen vkcube 27 Nov), 20 ms when cold.
constexpr uint64_t kHotMs = 500;
// Thread groups that began exiting (NvDrmGroupExiting). Posted from the scheduler's
// group-exit and fatal-signal paths, possibly from an ISR with interrupts off, so posting
// is lock-free; the poller applies each notice under the matching files' locks.
struct DyingNotice { uint32_t state; uint32_t tgid; uint64_t group; uint32_t fatal; };   // state 0 free, 1 writing, 2 ready
constexpr uint32_t kDyingSlots = 32;
constexpr uint64_t kDyingKeepMs = 2000;   // a notice whose files stay locked this long is dropped (close still kills)
DyingNotice g_dying[kDyingSlots];
uint64_t g_dyingPosted[kDyingSlots];
void ApplyDyingNotices(NvDrmFile* const* list, uint32_t n, uint64_t nowMs) {
    for (uint32_t k = 0; k < kDyingSlots; ++k) {
        auto& d = g_dying[k];
        if (__atomic_load_n(&d.state, __ATOMIC_ACQUIRE) != 2) continue;
        const uint32_t tgid = d.tgid; const uint64_t group = d.group;
        const bool fatal = __atomic_load_n(&d.fatal, __ATOMIC_ACQUIRE) != 0;
        bool pending = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (__atomic_load_n(&list[i]->core.last_user_tgid, __ATOMIC_RELAXED) != tgid) continue;
            if (!KMutexTryLock(&list[i]->lock)) { pending = true; continue; }
            auto& core = list[i]->core;
            if (core.be && nvdrm::AbandonMatches(core, tgid, group)) {
                const bool first = !core.abandoned;
                nvdrm::Abandon(core, ClockNowNs(1), fatal);
                if (first)
                    KPrintf("nv-drm: pid %u exiting (%s): file %lu abandoned, queued jobs %s, in-flight work signalled after %lu ms\n",
                            tgid, fatal ? "fatal signal" : "exit", (unsigned long)core.capture_file,
                            fatal ? "cancelled" : "kept for the grace", (unsigned long)(nvdrm::kAbandonGraceNs / 1000000));
            }
            KMutexUnlock(&list[i]->lock);
        }
        if (pending && nowMs - g_dyingPosted[k] < kDyingKeepMs) continue;
        if (pending) nvdrm::ExecHealthAdd(nvdrm::g_execHealth.dying_dropped);
        __atomic_store_n(&d.state, 0u, __ATOMIC_RELEASE);
    }
}
// The last external unref can reach zero before removing the registry entry.
bool TryRef(NvDrmFile* f) {
    uint32_t refs = __atomic_load_n(&f->references, __ATOMIC_RELAXED);
    while (refs && !__atomic_compare_exchange_n(&f->references, &refs, refs + 1,
                                                true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return refs != 0;
}
void Poller(void*) {
    uint64_t last_busy = 0;
    for (;;) {
        const uint64_t generation = g_completionWaiter.Generation();
        NvDrmFile* list[kMaxFiles]; uint32_t n = 0;
        KMutexLock(&g_filesLock);
        for (auto* f : g_files) if (f && TryRef(f)) list[n++] = f;
        KMutexUnlock(&g_filesLock);
        bool queued = false, inflight = false;
        ApplyDyingNotices(list, n, ApicTickCount());
        for (uint32_t i = 0; i < n; ++i) {
            // One ioctl may be waiting for work on another file. Keep visiting
            // the other files even when this file is locked.
            if (KMutexTryLock(&list[i]->lock)) {
                if (list[i]->core.be) {
                    if (list[i]->core.abandoned) {
                        nvdrm::PumpAbandoned(list[i]->core, ClockNowNs(1));
                        queued |= nvdrm::AbandonPending(list[i]->core);
                    } else {
                        nvdrm::Pump(list[i]->core);
                    }
                    nvdrm::PumpExec(list[i]->core);
                    queued |= list[i]->core.job_count != 0;
                    for (const auto& channel : list[i]->core.channels) {
                        if (!channel.used) continue;
                        queued |= channel.job_count != 0;
                        inflight |= channel.in_count != 0;
                    }
                    __atomic_store_n(&list[i]->lastPollMs, ApicTickCount(), __ATOMIC_RELAXED);
                }
                KMutexUnlock(&list[i]->lock);
            } else {
                queued = true;
            }
            NvDrmFileUnref(list[i]);
        }
        const uint64_t now = ApicTickCount();
        if (queued || inflight) last_busy = now;
        WaitForCompletionWorker(generation, now - last_busy < kHotMs ? 1 : 20, inflight);
    }
}
bool Register(NvDrmFile* f, bool add) {
    KMutexLock(&g_filesLock);
    bool found = false;
    for (auto*& slot : g_files) {
        if (add ? slot != nullptr : slot != f) continue;
        if (add && !g_pollerStarted) {
            Process* t = KernelThreadCreate("nv_drm_poll", Poller, nullptr);
            if (!t) break;
            g_pollerStarted = true;
            SchedulerAddProcess(t);
        }
        slot = add ? f : nullptr;
        found = true;
        break;
    }
    KMutexUnlock(&g_filesLock);
    return found;
}
}  // namespace

#if defined(BROOK_NV_GSP) && !defined(BROOK_HOST_TEST)
#include "nv_drm_exec_dump_live.inc"
#endif

static void Hex(char* out, uint32_t v) {
    static const char d[] = "0123456789abcdef";
    char t[12]; int n = 0;
    do { t[n++] = d[v & 15]; v >>= 4; } while (v);
    int o = 0; out[o++] = '0'; out[o++] = 'x';
    if (n < 4) for (int i = n; i < 4; ++i) out[o++] = '0';
    while (n) out[o++] = t[--n];
    out[o++] = '\n'; out[o] = 0;
}

// EXEC blocked on a full job queue for over 1 s (nv_drm_core.h ExecFullWaitReport).
static void NvDrmExecFullWaitLog(const nvdrm::ExecFullWaitReport& r) {
    if (r.done)
        KLog("nv-drm: EXEC full-queue wait ended pid=%u (%s) channel=%u hw=%u waited_ms=%lu rc=%ld head=%s fence=%p point=%lu waits=%u inflight=%u",
             r.tgid, r.executable ? r.executable : "?", r.channel, r.hw, (unsigned long)(r.waited_us / 1000), (long)r.rc,
             r.reason, r.fence, (unsigned long)r.fence_point, r.head_waits, r.in_count);
    else
        KLog("nv-drm: EXEC blocked on a full queue pid=%u (%s) channel=%u hw=%u waited_ms=%lu head=%s fence=%p point=%lu waits=%u inflight=%u",
             r.tgid, r.executable ? r.executable : "?", r.channel, r.hw, (unsigned long)(r.waited_us / 1000),
             r.reason, r.fence, (unsigned long)r.fence_point, r.head_waits, r.in_count);
}
void NvDrmPublish(const nvdrm::DeviceInfo& info, const nvdrm::Backend* backend) {
    nvdrm::g_execFullWaitLog = NvDrmExecFullWaitLog;
#if defined(BROOK_NV_GSP) && !defined(BROOK_HOST_TEST)
    if (!g_be) {
        nvdrm::g_execCaptureOps = {
            [] { KMutexLock(&g_execDumpLock); },
            [] { KMutexUnlock(&g_execDumpLock); },
            [] { return ClockNowNs(1) / 1000; },
        };
        __atomic_store_n(&g_execDumpReady, true, __ATOMIC_RELEASE);
    }
#endif
    g_dev = info; g_dev.valid = true;
    if (!g_be) g_be = LockedBackend(backend);   // published once per boot (nv_gsp_live)
    // libdrm drmGetDevices2: literal attribute files, PCI slot of the real GPU (02:00.0).
    const char* ue = "DRIVER=nouveau\nPCI_SLOT_NAME=0000:02:00.0\n";
    uint32_t i = 0; for (; ue[i] && i < sizeof(g_attrUevent) - 1; ++i) g_attrUevent[i] = ue[i]; g_attrUevent[i] = 0;
    Hex(g_attrDevice, info.pci_device); Hex(g_attrSubVendor, 0x19da); Hex(g_attrSubDevice, 0x3500);
    { static const char d[] = "0123456789abcdef"; const char r[] = {'0', 'x', d[(info.revision >> 4) & 15], d[info.revision & 15], '\n', 0};
      memcpy(g_attrRevision, r, sizeof(r)); }   // libdrm parses %x; real sysfs prints two digits
    g_attrs[0] = {"/sys/dev/char/226:130/device/uevent", g_attrUevent};
    g_attrs[1] = {"/sys/dev/char/226:130/device/vendor", "0x10de\n"};
    g_attrs[2] = {"/sys/dev/char/226:130/device/device", g_attrDevice};
    g_attrs[3] = {"/sys/dev/char/226:130/device/subsystem_vendor", g_attrSubVendor};
    g_attrs[4] = {"/sys/dev/char/226:130/device/subsystem_device", g_attrSubDevice};
    g_attrs[5] = {"/sys/dev/char/226:130/device/revision", g_attrRevision};
    g_attrs[6] = {nullptr, nullptr};
    g_marker = MarkerExists("/etc/nv-drm");
    constexpr char completion[] = "nv-drm-completion-irq";
    const auto enabled = BootFeatureOverride(completion, features::Platform::Nvidia);
    g_completionWaitWake = enabled.data ? features::Matches(enabled, "on") :
                                             MarkerExists("/etc/nv-drm-completion-irq");
    if (g_marker) BootFeatureApplied(completion);
    __atomic_store_n(&g_published, true, __ATOMIC_RELEASE);
    KPrintf("nv-drm: renderD130 published (chipset %x, device %x, VRAM %lu MiB, %u GPC / %u TPC)%s\n", info.chipset,
            info.pci_device, (unsigned long)(info.vram_bytes >> 20), info.gpc_count, info.tpc_count,
            g_marker ? "" : " - node off (no /etc/nv-drm)");
}
void NvDrmCompletionIrqSetActive(bool active) {
    const auto flags = IrqSpinLockAcquire(&g_completionLock);
    __atomic_store_n(&g_completionIrqActive, active, __ATOMIC_RELEASE);
    SignalCompletionWorkerLocked();
    IrqSpinLockRelease(&g_completionLock, flags);
}

uint64_t NvDrmCompletionIrqWatchdogs() {
    return __atomic_load_n(&g_completionWatchdogs, __ATOMIC_RELAXED);
}

void NvDrmCompletionIrqNotify() {
    const auto flags = IrqSpinLockAcquire(&g_completionLock);
    if (g_completionIrqActive) SignalCompletionWorkerLocked();
    IrqSpinLockRelease(&g_completionLock, flags);
}

void NvDrmGroupExiting(uint16_t tgid, uint64_t group, bool fatal) {
    if (!tgid || !__atomic_load_n(&g_pollerStarted, __ATOMIC_ACQUIRE)) return;   // no render file was ever opened
    for (auto& d : g_dying)   // a repeated notice (exit_group, then the fatal path) upgrades to fatal
        if (__atomic_load_n(&d.state, __ATOMIC_ACQUIRE) == 2 && d.tgid == tgid && d.group == group) {
            if (fatal) __atomic_store_n(&d.fatal, 1u, __ATOMIC_RELEASE);
            return;
        }
    for (uint32_t k = 0; k < kDyingSlots; ++k) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&g_dying[k].state, &expected, 1u, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        g_dying[k].tgid = tgid; g_dying[k].group = group; g_dying[k].fatal = fatal ? 1 : 0;
        g_dyingPosted[k] = ApicTickCount();
        __atomic_store_n(&g_dying[k].state, 2u, __ATOMIC_RELEASE);
        return;   // the poller visits at least every 20 ms
    }
    nvdrm::ExecHealthAdd(nvdrm::g_execHealth.dying_dropped);
}
nvdrm::ExecHealth NvDrmExecHealth() {
    nvdrm::ExecHealth h;
    auto rd = [](const uint64_t& v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); };
    const auto& g = nvdrm::g_execHealth;
    h.full_waits = rd(g.full_waits); h.full_wait_max_us = rd(g.full_wait_max_us);
    h.full_wait_interrupted = rd(g.full_wait_interrupted); h.ebusy = rd(g.ebusy); h.etime = rd(g.etime);
    h.full_wait_reports = rd(g.full_wait_reports);
    h.abandoned_files = rd(g.abandoned_files); h.killed_queued = rd(g.killed_queued);
    h.killed_inflight = rd(g.killed_inflight); h.dying_dropped = rd(g.dying_dropped);
    return h;
}

void NvDrmRetract() { __atomic_store_n(&g_published, false, __ATOMIC_RELEASE); }
bool NvDrmNodeEnabled() { return __atomic_load_n(&g_published, __ATOMIC_ACQUIRE) && g_marker; }
const char* NvDrmSysAttrContent(const char* path) {
    if (!NvDrmNodeEnabled()) return nullptr;
    for (const Attr* a = g_attrs; a->path; ++a) if (!strcmp(path, a->path)) return a->content;
    return nullptr;
}
bool NvDrmSysIsDir(const char* path) {
    return NvDrmNodeEnabled() && (!strcmp(path, "/sys/dev/char/226:130/device") || !strcmp(path, "/sys/dev/char/226:130/device/drm"));
}

NvDrmFile* NvDrmFileCreate() {
    if (!NvDrmNodeEnabled()) return nullptr;
    auto* f = static_cast<NvDrmFile*>(kmalloc(sizeof(NvDrmFile)));
    if (!f) return nullptr;
    memset(f, 0, sizeof(*f));
    f->references = 1; KMutexInit(&f->lock);
    f->core.Init(&g_dev, g_be);
    const Process* process = ProcessCurrent();
    f->core.memory_owner = nvdrm::MemoryOwnerCreate(process ? process->pid : 0);
    if (!f->core.memory_owner) { f->core.Close(); kfree(f); return nullptr; }
    if (process) {
        f->core.capture_pid = process->tgid ? process->tgid : process->pid;
        f->core.capture_incarnation = process->isThread ? process->leaderIncarnation : process->incarnation;
    }
    f->core.capture_file = f->core.memory_owner->identity;
    RegisterMemoryOwner(f->core.memory_owner);
    if (!Register(f, true)) {
        const auto n = __atomic_add_fetch(&g_fileOpenRefusals, uint64_t(1), __ATOMIC_RELAXED);
        if (!(n & (n - 1)))
            KPrintf("nv-drm: open refused: %u renderD130 files already open (%lu refusals)\n", kMaxFiles, (unsigned long)n);
        f->core.Close();
        kfree(f);
        return nullptr;
    }
    return f;
}
uint32_t NvDrmMemoryOwners(nvdrm::MemoryOwnerSnapshot* out, uint32_t cap,
                          uint32_t offset, uint32_t pid) {
    KMutexLock(&g_memoryOwnersLock);
    PruneMemoryOwners();
    uint32_t total = 0, written = 0;
    for (auto* owner = g_memoryOwners; owner; owner = owner->next) {
        if (pid && owner->pid != pid) continue;
        if (total++ < offset || written >= cap || !out) continue;
        auto& row = out[written++];
        row.pid = owner->pid;
        row.identity = owner->identity;
        row.counters = nvdrm::ReadMemoryOwner(owner);
    }
    KMutexUnlock(&g_memoryOwnersLock);
    return total;
}
uint64_t NvDrmFileOpenRefusals() { return __atomic_load_n(&g_fileOpenRefusals, __ATOMIC_RELAXED); }
uint64_t NvDrmMemoryAllocationFailures() {
    return __atomic_load_n(&nvdrm::g_memory_allocation_failures, __ATOMIC_RELAXED);
}
void NvDrmFileRef(NvDrmFile* f) { if (f) __atomic_fetch_add(&f->references, 1, __ATOMIC_RELAXED); }
void NvDrmFileUnref(NvDrmFile* f) {
    if (f && __atomic_fetch_sub(&f->references, 1, __ATOMIC_ACQ_REL) == 1) {
        Register(f, false);
        KMutexLock(&f->lock);
        auto& core = f->core;
        const uint64_t begin = ClockNowNs(1);
        const bool fatal = core.abandon_fatal;
        const bool hadVas = core.vm_init;
        const bool backingSafe = core.Close();
        KMutexUnlock(&f->lock);
        if (fatal || !backingSafe) {
            static uint64_t reported = 0;
            const auto count = __atomic_add_fetch(&reported, uint64_t(1), __ATOMIC_RELAXED);
            if (count <= 16 || !(count & (count - 1))) {
                const uint64_t end = ClockNowNs(1);
                KPrintf("nv-drm: teardown pid=%u last=%u file=%lu vas=%u had_vas=%u fatal=%u backing=%s us=%lu count=%lu\n",
                        core.capture_pid, core.last_user_tgid, (unsigned long)core.capture_file, core.vas,
                        unsigned(hadVas), unsigned(fatal), backingSafe ? "release-ok" : "retained",
                        (unsigned long)((end >= begin ? end - begin : 0) / 1000), (unsigned long)count);
            }
        }
        kfree(f);
    }
}
bool NvDrmMapBacking(uint32_t domain, uint64_t backing, uint64_t size, uint64_t offset,
                     uint64_t length, uint64_t* phys, MappingBacking** life, bool* wc) {
    if (!length || offset >= size || length > size - offset) return false;
    *wc = (domain & nvdrm::GEM_DOMAIN_VRAM) != 0;
    if (*wc)
        return (domain & nvdrm::GEM_DOMAIN_MAPPABLE) &&
               NvGspMapVisibleVram(backing, size, offset, phys, life);
    const auto* pages = reinterpret_cast<const NvDrmSysPages*>(backing);
    *phys = pages->phys + offset;
    *life = pages->life;
    MappingBackingRef(*life);
    return true;
}

bool NvDrmMapBo(NvDrmFile* f, uint64_t offset, uint64_t length, uint64_t* phys,
                MappingBacking** life, bool* wc) {
    if (!f) return false;
    KMutexLock(&f->lock);
    const uint64_t token = offset & ~0xffffffffull, rel = offset & 0xffffffffull;
    const nvdrm::Bo* b = nvdrm::FindBoByToken(f->core, token);
    // A compressed BO is never CPU-mapped: BAR1 would read and write the compressed bytes.
    const bool ok = b && !b->compressed && NvDrmMapBacking(b->domain, b->backing, b->size, rel, length, phys, life, wc);
    KMutexUnlock(&f->lock);
    return ok;
}
uint32_t NvDrmPageCensus(NvDrmCensusFile* out, uint32_t cap, uint32_t pid, nvdrm::CensusDetail* detail) {
    NvDrmFile* list[kMaxFiles]; uint32_t n = 0, w = 0;
    KMutexLock(&g_filesLock);
    for (auto* f : g_files) if (f && TryRef(f)) list[n++] = f;
    KMutexUnlock(&g_filesLock);
    for (uint32_t i = 0; i < n; ++i) {
        NvDrmCensusFile r{};
        // The VM_BIND lock, one file at a time and never across output. Try-lock: a file whose
        // ioctl holds it for ~50 ms is reported busy rather than stalling the verb.
        bool locked = false;
        for (int k = 0; k < 50 && !(locked = KMutexTryLock(&list[i]->lock)); ++k) SchedulerSleepMs(1);
        if (locked) {
            nvdrm::File& c = list[i]->core;
            r.pid = c.memory_owner ? c.memory_owner->pid : 0;
            r.open = c.be != nullptr;
            if (r.open && (!pid || r.pid == pid)) {
                const uint64_t t0 = ClockNowNs(1);
                nvdrm::CensusFile(c, r.t, pid ? detail : nullptr);
                r.hold_us = (ClockNowNs(1) - t0) / 1000;
            }
            KMutexUnlock(&list[i]->lock);
        } else r.busy = true;
        if ((r.open || r.busy) && (!pid || r.busy || r.pid == pid) && w < cap) out[w++] = r;
        NvDrmFileUnref(list[i]);
    }
    return w;
}
nvdrm::File* NvDrmFileLock(NvDrmFile* f) { KMutexLock(&f->lock); return f->core.be ? &f->core : nullptr; }
void NvDrmFileUnlock(NvDrmFile* f) { KMutexUnlock(&f->lock); }
int64_t NvDrmIoctl(NvDrmFile* f, uint64_t cmd, uint64_t arg) {
    if (!f) return nvdrm::kENOTTY;
    // PRIME and syncobj fds need the process fd table: nv_drm_prime.cpp
    if (nvdrm::IocType(cmd) == 'd') {
        const uint32_t pnr = nvdrm::IocNr(cmd);
        if (pnr == 0x2d || pnr == 0x2e || pnr == 0xc1 || pnr == 0xc2) {
            const int64_t r = NvDrmPrimeIoctl(f, cmd, arg);
            static uint32_t plogged = 0;
            if (r < 0 && plogged < 100) { ++plogged; KPrintf("nv-drm: prime ioctl nr 0x%x -> %ld (%s)\n", pnr, (long)r, f->core.why); f->core.why = ""; }
            return r;
        }
    }
    const uint32_t nr = nvdrm::IocNr(cmd);
    if (nvdrm::IocType(cmd) == 'd' && nr == nvdrm::kDrmCommandBase + nvdrm::NV_EXEC &&
        nvdrm::IocSize(cmd) == sizeof(nvdrm::Exec) && !NvGspFlushVisibleVram()) return -EIO;
    const nvdrm::IoctlLock lockClass = nvdrm::IoctlLockClass(cmd);
    const bool syncWait = lockClass == nvdrm::IoctlLock::Wait;
    const Process* caller = ProcessCurrent();
    const bool trace = syncWait && caller && (!strcmp(caller->exePath, "/boot/VKRENDER.ELF") ||
                                  !strcmp(caller->exePath, "/BOOT/VKRENDER.ELF"));
    struct WaitTiming {
        NvDrmFile* file;
        uint32_t sleeps = 0;
        uint64_t maxSleep = 0, maxPollAge = 0;
        static bool Sleep(void* ctx, uint64_t generation, uint64_t deadline, bool events) {
            Process* self = ProcessCurrent();
            if (!self || HasPendingSignals()) return false;
            const uint64_t begin = ApicTickCount();
            BdwGpuWaiter waiter{};
            const auto arm = events ? GpuRetireEventArm(generation, waiter) : BdwWaitArm::Full;
            if (arm == BdwWaitArm::Stale) return !HasPendingSignals();
            // Arm first, then block. SchedulerUnblock latches a wake if the
            // retirement races ahead of the block. A bounded timeout covers
            // missed notifications and retains the ioctl's absolute deadline.
            self->wakeupTick = events ? WaitWakeupTick(deadline, arm == BdwWaitArm::Armed ? 20 : 1)
                                       : begin + 1;
            SchedulerBlockInterruptible(self);
            if (arm == BdwWaitArm::Armed) BdwGpuEventDisarm(waiter);
            if (auto* t = static_cast<WaitTiming*>(ctx)) {
                const uint64_t now = ApicTickCount();
                const uint64_t polled = __atomic_load_n(&t->file->lastPollMs, __ATOMIC_RELAXED);
                if (now - begin > t->maxSleep) t->maxSleep = now - begin;
                if (polled && now >= polled && now - polled > t->maxPollAge)
                    t->maxPollAge = now - polled;
                ++t->sleeps;
            }
            return !HasPendingSignals();
        }
    } timing{f};
    const nvdrm::UserAccess u{trace ? &timing : nullptr,
        [](void*, void* dst, uint64_t src, uint64_t n) { return CopyFromUser(dst, src, n); },
        [](void*, uint64_t dst, const void* src, uint64_t n) { return CopyToUser(dst, src, n); },
        [](void*) { return ClockNowNs(1); },
        [](void* ctx) { return WaitTiming::Sleep(ctx, 0, 0, false); },
        caller ? caller->exePath : nullptr,
        g_completionWaitWake ? +[](void* ctx, uint64_t generation, uint64_t deadline) {
            return WaitTiming::Sleep(ctx, generation, deadline, true);
        } : nullptr};
    // File-class ioctls that sleep (a synchronous VM_BIND behind queued async binds) release
    // the file lock while blocked, so the poller and other threads keep going (28 Nov).
    nvdrm::UserAccess locked = u;
    locked.ctx = f;
    locked.sleep_retire = nullptr;
    if (caller) {   // EXEC records its thread group as the file's last user (context death)
        locked.tgid = caller->tgid ? caller->tgid : caller->pid;
        locked.group = caller->isThread ? caller->leaderIncarnation : caller->incarnation;
    }
    locked.sleep_tick = [](void* ctx) {
        auto* file = static_cast<NvDrmFile*>(ctx);
        Process* self = ProcessCurrent(); if (!self || HasPendingSignals()) return false;
        KMutexUnlock(&file->lock);
        self->wakeupTick = ApicTickCount() + 1; SchedulerBlockInterruptible(self);
        KMutexLock(&file->lock);
        return !HasPendingSignals(); };
    int64_t r;
    if (lockClass == nvdrm::IoctlLock::None) {
        // Syncobj table and fences are self-locked; never pump without the file lock.
        r = nvdrm::Ioctl(f->core, u, cmd, arg, false);
    }
    else if (syncWait) {
        // Waits sleep without the file lock (GpuSyncTable has its own). Retire finished work
        // first only when the lock is free: the 1 ms poller pumps otherwise, and blocking here
        // queued every waiting thread behind VM_BIND/EXEC (BG3 level load, 27 Nov).
        const uint64_t begin = trace ? ApicTickCount() : 0;
        if (KMutexTryLock(&f->lock)) {
            if (f->core.be) { if (f->core.job_count) nvdrm::Pump(f->core); nvdrm::PumpExec(f->core); }
            KMutexUnlock(&f->lock);
        }
        const uint64_t entered = trace ? ApicTickCount() : 0;
        r = nvdrm::Ioctl(f->core, u, cmd, arg, false);
        if (trace) {
            const uint64_t elapsed = ApicTickCount() - begin;
            // Slow successes are sampled. Preserve the first prolonged
            // timeout even when it falls between samples.
            bool report = false;
            if (r == nvdrm::kETIME && elapsed >= 150) {
                const uint32_t n = __atomic_add_fetch(&f->glassWaitTimeouts, 1u, __ATOMIC_RELAXED);
                report = n <= 4 || !(n & (n - 1));
            } else if (elapsed >= 30) {
                report = __atomic_fetch_add(&f->slowGlassWaits, 1, __ATOMIC_RELAXED) % 20 == 0;
            }
            if (report)
                KPrintf("nv-drm: glass_wait pid=%u ms=%lu entry=%lu sleeps=%u max_sleep=%lu poll_age=%lu rc=%ld\n",
                        f->core.memory_owner ? f->core.memory_owner->pid : 0, elapsed, entered - begin,
                        timing.sleeps, timing.maxSleep, timing.maxPollAge, static_cast<long>(r));
        }
    }
    else if (nvdrm::IocType(cmd) == 'd' && nr == nvdrm::kDrmCommandBase + nvdrm::NV_GEM_CPU_PREP) {
        nvdrm::CpuPrep prep{};
        if (nvdrm::IocSize(cmd) != sizeof(prep)) return nvdrm::kEINVAL;
        if (!u.read(u.ctx, &prep, arg, sizeof(prep))) return nvdrm::kEFAULT;
        nvdrm::CpuPrepFences fences;
        KMutexLock(&f->lock);
        if (f->core.be) {
            nvdrm::Pump(f->core);
            nvdrm::PumpExec(f->core);
        }
        r = nvdrm::SnapshotCpuPrep(f->core, prep, fences);
        KMutexUnlock(&f->lock);
        if (!r) r = nvdrm::WaitCpuPrep(u, prep, fences);
    }
    else {
        KMutexLock(&f->lock);
        r = nvdrm::Ioctl(f->core, locked, cmd, arg);
        if (r == nvdrm::kENOMEM && nr == nvdrm::kDrmCommandBase + nvdrm::NV_GEM_NEW) {
            const auto c = nvdrm::ReadMemoryOwner(f->core.memory_owner);
            // Independent of the generic ioctl log's lifetime quota. Bound a
            // repeated failure storm while retaining the cumulative counters.
            if (c.allocation_failures <= 8 || !(c.allocation_failures & (c.allocation_failures - 1))) {
                nvdrm::MemoryStats stats;
                const bool known = g_be && g_be->memory_stats && g_be->memory_stats(g_be->ctx, &stats);
                KPrintf("nv-drm: ENOMEM owner=%lu pid=%u size=%lu domain=%x failures=%lu bo_vram=%lu bo_gart=%lu stats=%u general_free=%lu bar_free=%lu\n",
                        f->core.memory_owner ? f->core.memory_owner->identity : 0,
                        f->core.memory_owner ? f->core.memory_owner->pid : 0,
                        c.last_failed_size, c.last_failed_domain, c.allocation_failures,
                        c.vram_bytes, c.gart_bytes, unsigned(known), stats.free_bytes, stats.visible_free_bytes);
            }
        }
        KMutexUnlock(&f->lock);
    }
    // M5 bring-up: failing ioctls (except expected waits/busy) go to the kernel log, rate-limited.
    // EXEC is the exception: NVK turns any EXEC error into VK_ERROR_DEVICE_LOST, so its
    // EBUSY/ETIME are counted and logged too (int30j: an unlogged EBUSY lost Xwayland). Its
    // EINTR (a signal while blocked on a full queue; libdrm restarts) is only counted.
    const bool exec = nvdrm::IocType(cmd) == 'd' && nr == nvdrm::kDrmCommandBase + nvdrm::NV_EXEC;
    if (exec && r == nvdrm::kEBUSY) nvdrm::ExecHealthAdd(nvdrm::g_execHealth.ebusy);
    if (exec && r == nvdrm::kETIME) nvdrm::ExecHealthAdd(nvdrm::g_execHealth.etime);
    static uint32_t logged = 0;
    const bool expected = exec ? r == nvdrm::kEINTR : (r == nvdrm::kETIME || r == nvdrm::kEBUSY);
    if (r < 0 && !expected && logged < 400) {
        ++logged;
        KPrintf("nv-drm: ioctl nr 0x%x size %u -> %ld pid=%u tid=%u (%s)\n", nr, nvdrm::IocSize(cmd), (long)r,
                caller?(caller->tgid?caller->tgid:caller->pid):0,caller?caller->pid:0,
                f->core.why?f->core.why:"");
        f->core.why = "";
    }
    return r;
}
}  // namespace brook
