// GSP-RM M1 live path (BROOK_NV_GSP): the gated bridge verbs that run the
// host-tested sequences in nv_gsp/nv_gsp_p3.h on the real card.
//
//   bridge hardware nv-gsp status    read-only: marker, firmware hashes, VT-d,
//                                    PCI command, preflight registers, latches
//   bridge hardware nv-gsp p3        P3: FWSEC-FRTS alone (once per boot)
//   bridge hardware nv-gsp fini      P3b: FWSEC-SB, then booter_unload (once per boot)
//   bridge hardware nv-gsp trace     the BAR0 access log of the last p3/fini
//   bridge hardware nv-gsp p4 [keep-display]   GSP-RM to INIT_DONE; with keep-display the
//                                    nv-aux lock is held across the boot (no compositor
//                                    BAR1 traffic) and BAR1 is identity-mapped before release
//   bridge hardware nv-gsp static [off]        parsed GET_GSP_STATIC_INFO + 1536 raw bytes at off
//   bridge hardware nv-gsp bar1 map [2m]|unmap|status   interim display handover (nv_gsp_bar1.h)
//   bridge hardware nv-gsp p5        M2: RM client/device/channel, NOP + semaphore (nv_gsp_m2.h)
//   bridge hardware nv-gsp gpu stats [on|hw|off|reset]   nv-drm per-channel EXEC timing and
//                                    occupancy estimate (nv_gpu_stats.h; off by default)
//   bridge hardware nv-gsp gpu waits            syncobj waits by process, same switch and window
//   bridge hardware nv-gsp perf clock           the graphics clock only, requested and measured
//                                    (nv_gsp/nv_gpu_clock_read.h; read-only, at most 4 queries/s)
//   bridge hardware nv-gsp perf status          pstate, RM link, power/aux/TDP, plus a `telemetry`
//                                    block: last graphics clock, PMU perfmon util, die temperature, PCIe of the GPU and
//                                    its upstream port, nv-drm VRAM/GART by process (read-only)
//   bridge hardware nv-gsp perf sample [rm on|rm off|status]   the 1 Hz sampler behind
//                                    /proc/brook_gpu (its RM part is off by default)
//   bridge hardware nv-gsp perf levels <level> <domain-hex>   opt-in PERF_GET_LEVEL_INFO_V2 probe
//   bridge hardware nv-gsp clk status           every clock/power/perf GET control the firmware
//                                    exports, each with rm_status and time; absent families
//                                    listed (nv_gsp_clk.h; read-only)
//   bridge hardware nv-gsp vram dump <offset> <bytes> <path>   read-only: VRAM bytes through
//                                    PRAMIN (4-byte aligned, <= 64 MiB, inside VRAM) in ~1 ms
//                                    nv-aux holds, raw to <path>; JSON: bytes, FNV-1a, timings
//   bridge hardware nv-gsp perf hold [on|busy|off|max <min>|bench [min]]   renewable PERF_BOOST
//                                    hold (nv_perf_hold.h; on in display mode unless
//                                    /etc/nv-perf-hold-off), status JSON
// With GSP-RM up, a pre-reset quiesce hook runs the RM fini (UNLOADING_GUEST_DRIVER,
// FWSEC-SB, booter_unload) before nv-disp's quiesce and the FLR, so WPR2 is cleared.
//
// Gates: built only with BROOK_NV_GSP; every verb needs /etc/nv-gsp = "1\n".
// p3 and fini refuse before the first GPU write unless the firmware set named
// by /etc/nv-gsp-firmware matches the pinned sizes and SHA-256 (ChipOps), the
// VBIOS FWSEC image read from PROM matches the one the Linux reference ran,
// and the RunP3 checks pass. Then (in order) the DMA buffer is flushed, PCI bus
// mastering is enabled (command 0x0003 -> 0x0007) and the falcon runs. A
// failure is captured (CPUCTL, mailboxes, 0x1438, WPR2, TRACEPC) and never
// retried in the same boot. The direct nv-disp path and the GOP are not
// touched: only GSP/SEC2 falcon registers are written.
#include "nv_gsp_live.h"
#include "platform/hardware_ids.h"
#include "kernel_constinit.h"
#include "nv_dp_rm.h"
#include "nv_disp_underflow.h"
#include "nv_gsp/nv_gsp_p3.h"
#include "nv_gsp/nv_render_cache.h"
#include "nv_gsp/nv_gsp_rm.h"
#include "nv_gsp/nv_gsp_completion_irq.h"
#include "nv_gsp/nv_gpu_clock_read.h"
#include "nv_gsp/nv_gsp_busy.h"
#include "boot_features.h"
#include "nv_gsp/nv_gsp_bar1.h"
#include "nv_gsp/nv_gsp_m2.h"
#include "nv_gsp/nv_gsp_m3.h"
#include "nv_gsp/nv_gsp_ce_present.h"
#include "nv_gsp/nv_gsp_m4.h"
#include "nv_gsp/nv_zcull_context.h"
#include "desktop_present_policy.h"
#include "nv_gsp/nv_vm_pages.h"
#include "nv_gsp/nv_compression.h"
#include "nv_gsp/nv_mmu_invalidate.h"
#include "nv_gsp/nv_vram_layout.h"
#include "nv_gsp/nak_m4_kernel.h"
#include "nv_disp_live.h"
#include "compositor.h"
#include "desktop_capture_access.h"
#include "stall_watch.h"
#include "nv_drm.h"
#include "nv_drm_slots.h"
#include "nv_gpu_stats.h"
#include "nv_gpu_telemetry.h"
#include "nv_gsp_clk.h"
#include "nv_gsp_boost.h"
#include "nv_perf_hold.h"
#include "nv_vram_recycle.h"
#include "nv_vram_heap.h"
#include "nv_vram_dump.h"
#include "memory/mapping_ranges.h"
#include "memory/mapping_transaction.h"
#include "memory/mapping_fault.h"
#include "platform_power.h"
#include "scheduler.h"
#include "process.h"
#include "serial.h"
#include "pci.h"
#include "ahci_completion.h" // shared PCI MSI capability layout
#include "idt.h"
#include "irq_wrapper.h"
#include "acpi.h"
#include "boot_resource_map.h"
#include "memory/virtual_memory.h"
#include "memory/physical_memory.h"
#include "net.h"
#include "kprintf.h"
#include "tsc_clock.h"
#include "apic.h"
#include "nv_bar1_pool.h"
#include "nv_bar1_fault.h"
#include "string.h"
#include "vfs.h"
#include "shell.h"
#include "../../shared/update/payload.h"

extern "C" void NvGpuMarkEnginesUsed();
namespace brook {
namespace {
using namespace nvgsp;

// ------------------------------------------------------------------ reply
bool g_outQuiet = false;   // the boot-time autostart runs verbs with no bridge client
struct Out {
    char t[6000]; uint32_t n = 0;
    void raw(const char* s) { while (*s && n + 1 < sizeof(t)) t[n++] = *s++; t[n] = 0; }
    void dec(uint64_t v) { char b[24]; int i = 0; do { b[i++] = char('0' + v % 10); v /= 10; } while (v);
        while (i && n + 1 < sizeof(t)) t[n++] = b[--i]; t[n] = 0; }
    void hex(uint64_t v) { raw("\"0x"); char b[17]; int i = 0; do { b[i++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
        while (i && n + 1 < sizeof(t)) t[n++] = b[--i]; t[n] = 0; raw("\""); }
    void str(const char* s) { raw("\""); raw(s); raw("\""); }
    void k(const char* key) { if (n && t[n - 1] != '{' && t[n - 1] != '[') raw(","); raw("\""); raw(key); raw("\":"); }
    void kh(const char* key, uint64_t v) { k(key); hex(v); }
    void kd(const char* key, uint64_t v) { k(key); dec(v); }
    void ks(const char* key, const char* s) { k(key); str(s); }
    void kb(const char* key, bool b) { k(key); raw(b ? "true" : "false"); }
    void send() { raw("}\n"); if (!g_outQuiet) DebugChannelSend(t); }
};

uint64_t NowUs() { return TscClockAvailable() ? TscClockReadNs() / 1000 : ApicTickCount() * 1000; }
// Slow BAR0/PRAMIN reads through Bar0Bus (26 Nov GR idle fault: a host read that stalls ~1 s
// while GR is power-gated). Every read over 1 ms is kept (offset, duration); the drainer logs them.
struct SlowRead { uint32_t off; uint32_t us; uint64_t at_ms; const char* operation; uint32_t ready; };
constexpr uint32_t kSlowReads = 32;
SlowRead g_slowRead[kSlowReads]; uint32_t g_slowReadN = 0, g_slowReadLogged = 0, g_slowReadMaxUs = 0, g_slowReadMaxOff = 0;
inline void NoteSlowRead(uint32_t off, uint64_t us, const char* operation) {
    if (us > g_slowReadMaxUs) { g_slowReadMaxUs = uint32_t(us); g_slowReadMaxOff = off; }
    const uint32_t i = __atomic_fetch_add(&g_slowReadN, 1u, __ATOMIC_RELAXED);
    if (i < kSlowReads) {
        auto& sample = g_slowRead[i];
        sample.off = off; sample.us = uint32_t(us);
        sample.at_ms = NowUs() / 1000; sample.operation = operation;
        __atomic_store_n(&sample.ready, 1u, __ATOMIC_RELEASE);
    }
}

// ------------------------------------------------------------- BAR0 bus
// Single-page UC mappings that are never remapped (the caller may migrate
// between CPUs; invlpg is local), plus a contiguous UC alias for the PROM.
struct Bar0Bus {
    static constexpr uint32_t kSlots = 48;
    uint64_t bar0 = 0;
    VirtualAddress va[kSlots]{};
    uint64_t page[kSlots]{};
    uint32_t used = 0;
    bool failed = false;
    const char* phase = "";
    const char* step = "";
    const char* praminOperation = nullptr;  // set by the current nv-aux lock holder
    // access log for `nv-gsp trace`: consecutive identical reads collapse
    struct Rec { char op; uint32_t off, val, count; const char* phase; const char* step; };
    static constexpr uint32_t kLog = 1024;
    Rec log[kLog];
    uint32_t logN = 0, dropped = 0;
    bool rec = false;
    void Note(char op, uint32_t off, uint32_t v) {
        if (!rec) return;
        // PIO bursts (IMEMD/DMEMD ports) collapse too: count + last value
        const uint32_t port = off & 0xfff;
        if (op == 'W' && (port == 0x184 || port == 0x1c4) && logN && log[logN - 1].op == 'W' && log[logN - 1].off == off) {
            ++log[logN - 1].count; log[logN - 1].val = v; return;
        }
        if (op == 'R' && logN && log[logN - 1].op == 'R' && log[logN - 1].off == off && log[logN - 1].val == v) {
            ++log[logN - 1].count; return;
        }
        if (logN >= kLog) { ++dropped; return; }
        log[logN++] = Rec{op, off, v, 1, phase, step};
    }
    // The PRAMIN window (BAR0 0x700000, 1 MiB) gets one contiguous UC alias: page tables and
    // the CE presenter's back-buffer remaps touch far more of it than the single-page slots hold.
    VirtualAddress pramin{}; bool praminFailed = false;
    volatile uint32_t* MapPramin(uint32_t off) {
        if (!pramin.raw() && !praminFailed) {
            VirtualAddress v = VmmAllocPages(256, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
            praminFailed = !v;
            for (uint32_t i = 0; v && i < 256; ++i) {
                const VirtualAddress pv(v.raw() + i * 4096ull);
                const auto leaf = VmmDetachPage(KernelPageTable, pv); if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
                __asm__ volatile("invlpg (%0)" ::"r"(pv.raw()) : "memory");
                if (!VmmMapPage(KernelPageTable, pv, PhysicalAddress(bar0 + 0x700000 + i * 4096ull),
                                VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU, MemTag::Device, KernelPid)) {
                    praminFailed = true; break; }
            }
            if (!praminFailed) pramin = v;
        }
        if (!pramin.raw()) { failed = true; return nullptr; }
        return reinterpret_cast<volatile uint32_t*>(pramin.raw() + (off - 0x700000));
    }
    volatile uint32_t* Map(uint32_t off) {
        if (off >= 0x700000 && off < 0x800000 && bar0) return MapPramin(off);
        const uint64_t p = (bar0 + off) & ~0xfffull;
        for (uint32_t i = 0; i < used; ++i) if (page[i] == p) return reinterpret_cast<volatile uint32_t*>(va[i].raw() + (off & 0xfff));
        if (used >= kSlots) { failed = true; return nullptr; }
        VirtualAddress v = VmmAllocPages(1, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
        if (!v) { failed = true; return nullptr; }
        const auto leaf = VmmDetachPage(KernelPageTable, v); if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
        __asm__ volatile("invlpg (%0)" ::"r"(v.raw()) : "memory");
        if (!VmmMapPage(KernelPageTable, v, PhysicalAddress(p), VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU,
                        MemTag::Device, KernelPid)) { failed = true; return nullptr; }
        va[used] = v; page[used] = p; ++used;
        return reinterpret_cast<volatile uint32_t*>(v.raw() + (off & 0xfff));
    }
    uint32_t rd32(uint32_t off) {
        volatile uint32_t* r = Map(off);
        const uint64_t t0 = NowUs();
        const uint32_t v = r ? *r : 0xffffffffu;
        const uint64_t dt = NowUs() - t0;
        if (dt > 1000) NoteSlowRead(off, dt, off >= 0x700000 && off < 0x800000 ? praminOperation : nullptr);
        Note('R', off, v); return v;
    }
    void wr32(uint32_t off, uint32_t v) { volatile uint32_t* r = Map(off); Note('W', off, v); if (r) *r = v; }
    void udelay(uint32_t us) { const uint64_t end = NowUs() + us; while (NowUs() < end) __asm__ volatile("pause"); }
    uint64_t now_us() { return NowUs(); }
    void mark(const char* p, const char* s) { phase = p; step = s; }
};
BROOK_CONSTINIT Bar0Bus g_bus{};   // .bss

// ---------------------------------------------------------- live state
struct Gpu { uint8_t bus = 0, dev = 0, fn = 0; uint64_t bar0 = 0; bool ok = false; };
volatile uint32_t g_busy = 0;
struct LiveEvents { uint32_t total = 0, rc = 0, mmu = 0, os_error = 0, libos = 0, other = 0, drains = 0;
                    uint32_t pstate = 0, pstate_changes = 0, pstate_polls = 0, pstate_errors = 0; uint64_t last_ms = 0; };
LiveEvents g_liveEv;
uint32_t g_evPendLost = 0, g_seqRuns = 0, g_seqFails = 0;   // runtime event hook counters
bool g_swgen0Ack = false; uint32_t g_swgen0Acks = 0;   // /etc/nv-gsp-swgen0-ack
constexpr uint32_t kNocatKeep = 8, kNocatBytes = 1280;
uint8_t g_nocat[kNocatKeep][kNocatBytes]; uint32_t g_nocatLen[kNocatKeep], g_nocatN = 0;
// `nv-gsp nocat K`: the K-th newest kept NOCAT record (0 = newest), payload hex.
void NocatVerb(uint32_t k) {
    Out o; o.raw("{\"nv_gsp\":\"nocat\""); o.kd("kept", g_nocatN < kNocatKeep ? g_nocatN : kNocatKeep); o.kd("total", g_nocatN);
    if (k >= kNocatKeep || k >= g_nocatN) { o.ks("error", "no such record"); o.send(); return; }
    const uint32_t slot = (g_nocatN - 1 - k) % kNocatKeep, n = g_nocatLen[slot];
    o.kd("bytes", n); o.k("hex"); o.raw("\"");
    for (uint32_t i = 0; i < n; ++i) { const char* hx = "0123456789abcdef"; char c2[3] = {hx[g_nocat[slot][i] >> 4], hx[g_nocat[slot][i] & 15], 0}; o.raw(c2); }
    o.raw("\""); o.send();
}
extern const nvdrm::Backend g_nvdBackend;   // M5 live backend (below)
// Fault bookkeeping uses a scalar ticket, never a pointer into a slot.
constexpr uint32_t kRenderChanSlots = 32;
using NvdRcLifetimes = nvdrm::RcChannelLifetimes<kRenderChanSlots>;
NvdRcLifetimes g_renderRc;
NvdRcLifetimes::Ticket NvdObserveRmRc(const uint8_t* payload, uint32_t len);
bool g_ceActiveFlag = false;   // mirrors g_cePresentState.active for Status (declared later)
struct AutostartState { const char* status = "not run"; uint64_t start_ms = 0, p4_us = 0, ce_us = 0; } g_autostart;
bool PathExists(const char* path) { auto* f = VfsOpen(path, VFS_O_STREAM); if (!f) return false; VfsRelease(f); return true; }
bool g_p3Done = false, g_finiDone = false, g_p4Done = false;   // latched at arm (the first write)
void StopCompletionIrq();
bool g_rmRunning = false;                    // GSP-RM reached INIT_DONE this boot
uint64_t g_flushPage = 0; uint32_t g_flushRegBefore = 0, g_flushRegAfter = 0;   // SysmemFlushPageInit
DmaBuf g_dma;                                 // 16 contiguous pages, kept for the boot
constexpr uint32_t kDmaPages = 16;
uint8_t* g_rom = nullptr; uint32_t g_romBytes = 0;     // PROM copy (VMALLOC)
constexpr uint32_t kRomMax = 512 * 1024;
uint8_t g_romSha[32]{}; bool g_romRead = false;
uint16_t g_cmdBefore = 0, g_cmdAfter = 0;
uint64_t g_runUs = 0;
// The FWSEC descriptor + ucode span of this card's VBIOS that the 25 Nov
// Linux reference ran (vbios-nouveau.rom 0x3f500..0x4964c, 41292 B), and the
// whole 333824-byte image (sha256 0f94b4a7...). FWSEC must match.
constexpr uint8_t kFwsecSpanSha[32] = {
    0xba,0x96,0xbe,0xce,0xdc,0x9a,0x48,0x23,0xd7,0xf9,0x34,0xc6,0xc0,0x89,0xf3,0x93,
    0x61,0x6e,0x3a,0x46,0x28,0xba,0x4c,0xd9,0xe4,0x51,0xef,0x3f,0xd1,0xd0,0x37,0x91};
constexpr uint8_t kRomSha[32] = {
    0x0f,0x94,0xb4,0xa7,0xc7,0x46,0xdf,0x84,0x3b,0xa4,0x7e,0x6d,0xfe,0x13,0x44,0x3f,
    0xf6,0xf6,0x0a,0xd2,0x46,0xd5,0x7f,0xa0,0x98,0x5c,0x2d,0x8d,0xc3,0xe0,0xba,0x4c};

bool FindGpu(Gpu& g) {
    for (uint32_t i = 0; i < PciBootInventoryCount(); ++i) {
        PciBootEntry e{};
        if (PciBootInventoryRead(i, &e) && e.device.vendorId == 0x10de && e.device.classCode == 0x03 && e.device.fn == 0) {
            g.bus = e.device.bus; g.dev = e.device.dev; g.fn = e.device.fn;
            const uint32_t b0 = PciConfigRead32(g.bus, g.dev, g.fn, 0x10);
            const uint16_t cmd = PciConfigRead16(g.bus, g.dev, g.fn, 4);
            g.bar0 = b0 & ~0xfull;
            BootResourceClassification c{};
            constexpr uint32_t allowed = (1u << uint32_t(MemoryType::Reserved)) | (1u << uint32_t(MemoryType::Mmio));
            g.ok = !(b0 & 1) && g.bar0 && (cmd & 2) && AcpiClassifyBootRange(g.bar0, 16u << 20, c) && !(c.types & ~allowed);
            return g.ok;
        }
    }
    return false;
}

bool MarkerSet(const char* path) {
    auto* f = VfsOpen(path, VFS_O_STREAM); if (!f) return false;
    VnodeStat st{}; uint64_t off = 0; char t[2]{};
    const bool ok = !VfsStat(f, &st) && !st.isDir && st.size == 2 && VfsRead(f, t, 2, &off) == 2 && t[0] == '1' && t[1] == '\n';
    VfsRelease(f); return ok;
}

features::Text NvidiaFlag(const char* name) {
    return BootFeatureOverride(name, features::Platform::Nvidia);
}

bool CompletionIrqRequested() {
    const auto option = NvidiaFlag("nv-drm-completion-irq");
    return option.data ? features::Matches(option, "on") : MarkerSet("/etc/nv-drm-completion-irq");
}

bool ReadBar1PoolMarker(nvdrm::Bar1PoolPrograms& programs) {
    auto* file = VfsOpen("/etc/nv-drm-bar1-pool", VFS_O_STREAM);
    if (!file) return false;
    VnodeStat st{};
    char text[nvdrm::Bar1PoolPrograms::Capacity];
    uint64_t offset = 0;
    const bool ok = !VfsStat(file, &st) && !st.isDir && st.size <= sizeof(text) &&
        (!st.size || VfsRead(file, text, st.size, &offset) == int(st.size)) &&
        programs.Set(text, uint32_t(st.size));
    VfsRelease(file);
    if (!ok) KPrintf("nv-drm: invalid BAR1 pool configuration, marker ignored\n");
    return ok;
}

struct Bar1BootConfig {
    nvdrm::Bar1PoolPrograms programs;
    bool pool = false;
    bool strict = false;
    bool aperture = false;
};
uint32_t FeatureNumber(features::Text text) {
    uint32_t value = 0;
    for (size_t i = 0; i < text.size; ++i) value = value * 10 + uint32_t(text.data[i] - '0');
    return value;
}
Bar1BootConfig Bar1ImageOptions() {
    Bar1BootConfig config{};
    config.pool = ReadBar1PoolMarker(config.programs);
    config.strict = PathExists("/etc/nv-drm-bar1-vram");
    config.aperture = MarkerSet("/etc/nv-drm-bar1-aperture");
    return config;
}
Bar1BootConfig Bar1BootOptions() {
    auto config = Bar1ImageOptions();
    const auto mode = NvidiaFlag("nv-drm-bar1-mode");
    if (mode.data) {
        config.pool = features::Matches(mode, "pool");
        config.aperture = features::Matches(mode, "aperture");
        config.strict = config.aperture || features::Matches(mode, "strict");
    }
    const auto programs = NvidiaFlag("nv-drm-bar1-programs");
    const auto maxBo = NvidiaFlag("nv-drm-bar1-max-bo-kib");
    if (programs.data) {
        char lines[nvdrm::Bar1PoolPrograms::Capacity]{};
        for (size_t i = 0; i < programs.size; ++i) lines[i] = programs.data[i] == ',' ? '\n' : programs.data[i];
        const auto cap = config.programs.max_bo_kib;
        if (!config.programs.Set(lines, uint32_t(programs.size))) config.pool = false;
        config.programs.max_bo_kib = cap;
    }
    if (maxBo.data) {
        const auto cap = FeatureNumber(maxBo);
        if (cap && (cap < nvdrm::Bar1PoolPrograms::MinBoKiB || cap > nvdrm::Bar1PoolPrograms::MaxBoKiB))
            config.pool = false;
        else
            config.programs.max_bo_kib = cap;
    }
    return config;
}

// ------------------------------------------------------------ firmware
// /etc/nv-gsp-firmware: one line, the firmware root (".../lib/firmware"):
// "/boot/nvgsp" when the set rides in the signed initrd, or a /nix/store
// path once the desktop store carries nix/nv-gsp-firmware.nix.
struct FwState {
    char root[160]{};
    bool record = false;
    uint8_t ok[kFwCount]{};          // 1 = size + sha256 match
    uint64_t bytes[kFwCount]{};
    bool all = false;
};
FwState g_fw;
// /etc/nv-gsp-registry: up to 16 "KEY VALUE" lines (value decimal or 0x hex), appended to the
// three default GSP-RM registry keys at P4. Keys: [A-Za-z0-9_], up to 47 chars.
void LoadExtraRegistry() {
    g_extraRegN = 0;
    auto* f = VfsOpen("/etc/nv-gsp-registry", VFS_O_STREAM); if (!f) return;
    uint64_t off = 0; static char t[1024]; __builtin_memset(t, 0, sizeof(t));
    const int n = VfsRead(f, t, sizeof(t) - 1, &off); VfsRelease(f);
    if (n <= 0) return;
    const char* p = t;
    while (*p && g_extraRegN < kMaxExtraReg) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') ++p;
        if (!*p) break;
        if (*p == '#') { while (*p && *p != '\n') ++p; continue; }
        char* k = g_extraRegKeys[g_extraRegN]; uint32_t kl = 0;
        while (((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') && kl < 47) k[kl++] = *p++;
        k[kl] = 0;
        while (*p == ' ' || *p == '\t' || *p == '=') ++p;
        uint32_t v = 0; bool any = false;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { p += 2;
            for (;; ++p) { const char c = *p; uint32_t d;
                if (c >= '0' && c <= '9') d = uint32_t(c - '0'); else if (c >= 'a' && c <= 'f') d = uint32_t(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') d = uint32_t(c - 'A' + 10); else break;
                v = v * 16 + d; any = true; } }
        else for (; *p >= '0' && *p <= '9'; ++p) { v = v * 10 + uint32_t(*p - '0'); any = true; }
        if (kl && any) { g_extraReg[g_extraRegN] = {k, v}; KPrintf("nv-gsp: registry %s = 0x%x\n", k, v); ++g_extraRegN; }
        else KPrintf("nv-gsp: /etc/nv-gsp-registry: bad line ignored\n");
        while (*p && *p != '\n') ++p;
    }
}
bool ReadRecord(char* out, uint32_t cap) {
    auto* f = VfsOpen("/etc/nv-gsp-firmware", VFS_O_STREAM); if (!f) return false;
    uint64_t off = 0; char t[160]{};
    const int n = VfsRead(f, t, sizeof(t) - 1, &off); VfsRelease(f);
    if (n < 3 || t[0] != '/') return false;
    uint32_t i = 0;
    for (; i < uint32_t(n) && t[i] != '\n'; ++i) {
        const char c = t[i];
        const bool okc = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '.' ||
                         c == '-' || c == '_' || c == '+';
        if (!okc || i + 1 >= cap) return false;
        if (c == '.' && i && t[i - 1] == '.') return false;   // no ".."
        out[i] = c;
    }
    if (i == uint32_t(n) || i + 1 != uint32_t(n)) return false;   // exactly one line
    out[i] = 0; return true;
}
void Join(char* out, uint32_t cap, const char* a, const char* b) {
    uint32_t n = 0; for (const char* p = a; *p && n + 1 < cap; ++p) out[n++] = *p;
    if (n + 1 < cap) out[n++] = '/';
    for (const char* p = b; *p && n + 1 < cap; ++p) out[n++] = *p;
    out[n] = 0;
}
// Stream-hash one file; copy it into `dst` when given (cap >= bytes).
bool CheckFile(const ChipOps& c, uint32_t role, uint8_t* dst, uint32_t cap) {
    char path[256]; Join(path, sizeof(path), g_fw.root, c.fw[role].path);
    auto* f = VfsOpen(path, VFS_O_STREAM); if (!f) return false;
    VnodeStat st{}; bool ok = !VfsStat(f, &st) && !st.isDir && st.size == c.fw[role].bytes;
    g_fw.bytes[role] = st.size;
    if (ok && dst && cap < c.fw[role].bytes) ok = false;
    static uint8_t chunk[64 * 1024];
    BrookSha256 h; BrookShaInit(&h);
    uint64_t off = 0, total = 0;
    while (ok) {
        const int n = VfsRead(f, chunk, sizeof(chunk), &off);
        if (n < 0) { ok = false; break; }
        if (!n) break;
        if (total + uint64_t(n) > c.fw[role].bytes) { ok = false; break; }
        if (dst) memcpy(dst + total, chunk, uint32_t(n));
        BrookShaAdd(&h, chunk, BrookUpdateSize(n));
        total += uint64_t(n);
    }
    VfsRelease(f);
    if (!ok || total != c.fw[role].bytes) return false;
    uint8_t d[32]; BrookShaFinish(&h, d);
    return BrookUpdateEqual(d, c.fw[role].sha256, 32);
}
bool VerifyFirmware(const ChipOps& c) {
    g_fw = FwState{};
    g_fw.record = ReadRecord(g_fw.root, sizeof(g_fw.root));
    if (!g_fw.record) return false;
    bool all = true;
    for (uint32_t r = 0; r < kFwCount; ++r) { g_fw.ok[r] = CheckFile(c, r, nullptr, 0) ? 1 : 0; all = all && g_fw.ok[r]; }
    g_fw.all = all;
    return all;
}
uint8_t* LoadFile(const ChipOps& c, uint32_t role) {
    const uint32_t pages = (c.fw[role].bytes + 4095) / 4096;
    VirtualAddress v = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
    if (!v) return nullptr;
    uint8_t* p = reinterpret_cast<uint8_t*>(v.raw());
    if (!CheckFile(c, role, p, pages * 4096)) { VmmFreePages(v, pages); return nullptr; }
    return p;
}

// --------------------------------------------------------------- VBIOS
// The full ROM from the PROM window (BAR0 0x300000, read-only, contiguous UC
// alias), then the image walk; FWSEC must equal the reference image.
bool ReadRom(const Gpu& g) {
    if (g_romRead) return true;
    constexpr uint32_t pages = kRomMax / 4096;
    VirtualAddress alias = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
    VirtualAddress copy = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
    if (!alias || !copy) return false;
    for (uint32_t i = 0; i < pages; ++i) {
        const VirtualAddress v(alias.raw() + i * 4096ull);
        const PhysicalAddress old = VmmVirtToPhys(KernelPageTable, v);
        VmmUnmapPage(KernelPageTable, v); if (old) PmmFreePage(old);
        if (!VmmMapPage(KernelPageTable, v, PhysicalAddress(g.bar0 + 0x300000 + i * 4096ull),
                        VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU, MemTag::Device, KernelPid)) return false;
    }
    const volatile uint32_t* src = reinterpret_cast<const volatile uint32_t*>(alias.raw());
    uint8_t* dst = reinterpret_cast<uint8_t*>(copy.raw());
    for (uint32_t i = 0; i < kRomMax / 4; ++i) { const uint32_t w = src[i]; memcpy(dst + i * 4, &w, 4); }
    if (dst[0] != 0x55 || dst[1] != 0xaa) return false;
    // Extent = end of the last image of the walk.
    Vbios vb;
    if (ParseVbios(Span{dst, kRomMax}, &vb) != FwStatus::Ok || !vb.count) return false;
    const VbiosImage& last = vb.images[vb.count - 1];
    g_romBytes = last.base + last.size;
    if (g_romBytes > kRomMax || g_romBytes < 0x10000) return false;
    g_rom = dst;
    BrookSha256 h; BrookShaInit(&h); BrookShaAdd(&h, dst, g_romBytes); BrookShaFinish(&h, g_romSha);
    g_romRead = true;
    return true;
}
bool FwsecMatches(const FwsecImage& f) {
    const uint8_t* a = g_rom + f.desc_addr;
    const uint8_t* b = f.ucode.p + f.ucode.n;
    if (a < g_rom || b > g_rom + g_romBytes || b <= a) return false;
    uint8_t d[32]; BrookSha256 h; BrookShaInit(&h); BrookShaAdd(&h, a, BrookUpdateSize(b - a)); BrookShaFinish(&h, d);
    return BrookUpdateEqual(d, kFwsecSpanSha, 32);
}

// --------------------------------------------------------------- VT-d
// Read-only: each DRHD's global status (0x1c) bit 31 = translation enabled.
// The falcon DMAs to physical addresses, so translation must be off.
struct Vtd { uint32_t units = 0, enabled = 0, unread = 0; bool table = false; };
Vtd ReadVtd() {
    Vtd v;
    static uint8_t dmar[4096];
    uint32_t bytes = 0;
    if (!AcpiUniqueDmarCopy(dmar, sizeof(dmar), bytes) || bytes < 48) return v;
    v.table = true;
    for (uint32_t o = 48; o + 4 <= bytes;) {
        uint16_t type, len; memcpy(&type, dmar + o, 2); memcpy(&len, dmar + o + 2, 2);
        if (len < 4 || o + len > bytes) break;
        if (type == 0 && len >= 16) {
            uint64_t base; memcpy(&base, dmar + o + 8, 8);
            ++v.units;
            BootResourceClassification c{};
            constexpr uint32_t allowed = (1u << uint32_t(MemoryType::Reserved)) | (1u << uint32_t(MemoryType::Mmio));
            if (!base || (base & 0xfff) || !AcpiClassifyBootRange(base, 4096, c) || !c.types || (c.types & ~allowed)) { ++v.unread; }
            else {
                VirtualAddress w = VmmAllocPages(1, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
                if (!w) { ++v.unread; }
                else {
                    const auto leaf = VmmDetachPage(KernelPageTable, w); if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
                    __asm__ volatile("invlpg (%0)" ::"r"(w.raw()) : "memory");
                    if (VmmMapPage(KernelPageTable, w, PhysicalAddress(base), VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU,
                                   MemTag::Device, KernelPid)) {
                        const uint32_t gsts = reinterpret_cast<volatile uint32_t*>(w.raw())[0x1c / 4];
                        if (gsts & 0x80000000u) ++v.enabled;
                        (void)VmmDetachPage(KernelPageTable, w);
                        __asm__ volatile("invlpg (%0)" ::"r"(w.raw()) : "memory");
                    } else ++v.unread;
                }
            }
        }
        o += len;
    }
    return v;
}

// ---------------------------------------------------------------- DMA
bool EnsureDma() {
    if (g_dma.cpu) return true;
    const PhysicalAddress p = PmmAllocPagesBelow(kDmaPages,1ull<<39,MemTag::Device,KernelPid);
    if (!p) return false;
    // FBIF PHYS_SYS_NCOH: physical addresses; keep well inside the falcon's reach.
    g_dma.cpu = reinterpret_cast<uint8_t*>(PhysToVirt(p).raw());
    g_dma.bus = p.raw();
    g_dma.bytes = kDmaPages * 4096;
    memset(g_dma.cpu, 0, g_dma.bytes);
    return true;
}
// Non-coherent DMA: write the patched image back to memory before the falcon reads it.
void FlushDma() {
    for (size_t o = 0; o < g_dma.bytes; o += 64) __asm__ volatile("clflush (%0)" ::"r"(g_dma.cpu + o) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

// ----------------------------------------------------------- reporting
void Diag(Out& o, const FalconDiag& d) {
    o.k("diag"); o.raw("{");
    o.kh("cpuctl", d.cpuctl); o.kh("mbox0", d.mbox0); o.kh("mbox1", d.mbox1); o.kh("sctl", d.sctl);
    o.kh("dmactl", d.dmactl); o.kh("hwcfg", d.hwcfg); o.kh("frts_err_1438", d.frts_err); o.kh("sb_err_1454", d.sb_err);
    o.kh("wpr2_lo", d.wpr2_lo); o.kh("wpr2_hi", d.wpr2_hi); o.kh("riscv_cpuctl", d.riscv_cpuctl); o.kh("tidx", d.tidx);
    o.k("tracepc"); o.raw("[");
    for (uint32_t i = 0; i < d.trace_n; ++i) { if (i) o.raw(","); o.hex(d.trace[i]); }
    o.raw("]}");
}
void Pre(Out& o, const Preflight& p) {
    o.k("pre"); o.raw("{");
    o.kh("boot0", p.boot0); o.kh("devinit", p.devinit); o.kh("devinit_scratch", p.devinit_scratch);
    o.kh("vga_625f04", p.vga_ws); o.kh("fb_100ce0", p.fb_size_reg); o.kh("wpr2_lo", p.wpr2_lo); o.kh("wpr2_hi", p.wpr2_hi);
    o.kh("gsp_cpuctl", p.gsp_cpuctl); o.kh("sec2_cpuctl", p.sec2_cpuctl); o.kh("riscv_cpuctl", p.gsp_riscv_cpuctl);
    o.ks("status", BootStatusName(p.status));
    o.raw("}");
}
void Layout(Out& o, const FbLayout& L) {
    o.k("layout"); o.raw("{");
    o.kh("fb", L.fb_size); o.kh("vga", L.vga_workspace.addr); o.kh("frts", L.frts.addr); o.kh("frts_size", L.frts.size);
    o.kh("boot", L.boot.addr); o.kh("elf", L.elf.addr); o.kh("heap", L.heap.addr); o.kh("wpr2", L.wpr2.addr);
    o.kh("non_wpr_heap", L.non_wpr_heap.addr); o.kd("reserved_mib", L.reserved_top >> 20);
    o.kh("expect_wpr2_lo", uint32_t((L.frts.addr >> 12) << 4));
    o.kh("expect_wpr2_hi", uint32_t(((L.frts.end() - 0x20000) >> 12) << 4));
    o.raw("}");
}
void Firmware(Out& o, const ChipOps& c) {
    o.k("firmware"); o.raw("{"); o.kb("record", g_fw.record); o.ks("root", g_fw.root); o.kb("all_ok", g_fw.all);
    for (uint32_t r = 0; r < kFwCount; ++r) o.kb(FwRoleName(r), g_fw.ok[r]);
    o.ks("version", c.fw_version); o.raw("}");
}

// Common front: marker, GPU, firmware, VBIOS, VT-d, DMA. Fills P3Inputs.
struct Front { Gpu g; const ChipOps* chip = nullptr; P3Inputs in; Vtd vtd; bool fwsec_ok = false; const char* refuse = nullptr; };
uint8_t* g_acr = nullptr;
bool Prepare(Front& f, bool needUnload, uint8_t** unload) {
    if (!FindGpu(f.g)) { f.refuse = "no NVIDIA display function with BAR0 decode"; return false; }
    g_bus.bar0 = f.g.bar0;
    f.chip = ChipForBoot0(g_bus.rd32(0));
    if (!f.chip) { f.refuse = "unsupported chip"; return false; }
    if (!VerifyFirmware(*f.chip)) { f.refuse = "firmware set missing or hash mismatch"; return false; }
    if (!g_acr && !(g_acr = LoadFile(*f.chip, kFwAcrBl))) { f.refuse = "acr bl load failed"; return false; }
    if (needUnload && !(*unload = LoadFile(*f.chip, kFwBooterUnload))) { f.refuse = "booter_unload load failed"; return false; }
    if (!ReadRom(f.g)) { f.refuse = "PROM read or image walk failed"; return false; }
    {
        Vbios vb; FwsecImage fw;
        if (ParseVbios(Span{g_rom, g_romBytes}, &vb) != FwStatus::Ok || ParseFwsec(vb, &fw) != FwStatus::Ok) {
            f.refuse = "no FWSEC in the PROM image"; return false;
        }
        f.fwsec_ok = FwsecMatches(fw);
        if (!f.fwsec_ok) { f.refuse = "FWSEC image differs from the reference VBIOS"; return false; }
    }
    f.vtd = ReadVtd();
    if (f.vtd.enabled) { f.refuse = "VT-d translation enabled"; return false; }
    if (!EnsureDma()) { f.refuse = "no low contiguous DMA buffer"; return false; }
    f.in.vbios = Span{g_rom, g_romBytes};
    f.in.acr_bl = Span{g_acr, f.chip->fw[kFwAcrBl].bytes};
    // Layout below FRTS needs the ELF/bootloader sizes; P3 itself uses only FRTS.
    f.in.elf_size = 28528288;   // gsp-570.144 .fwimage (pinned file: the M0 parser reads it in P4)
    f.in.boot_size = 0x1000;
    return true;
}
void FrontOut(Out& o, const Front& f) {
    o.kh("bar0", f.g.bar0);
    if (f.chip) { o.ks("chip", f.chip->name); Firmware(o, *f.chip); }
    o.kb("rom_read", g_romRead); o.kd("rom_bytes", g_romBytes);
    o.kb("rom_matches_reference", g_romRead && BrookUpdateEqual(g_romSha, kRomSha, 32));
    o.kb("fwsec_matches_reference", f.fwsec_ok);
    o.k("vtd"); o.raw("{"); o.kb("dmar", f.vtd.table); o.kd("units", f.vtd.units); o.kd("translating", f.vtd.enabled);
    o.kd("unread", f.vtd.unread); o.raw("}");
    if (g_dma.cpu) o.kh("dma", g_dma.bus);
    o.kh("flush_page", g_flushPage); o.kh("flush_reg_before", g_flushRegBefore); o.kh("flush_reg", g_flushRegAfter);
}
// NV_PFB_NISO_FLUSH_SYSMEM_ADDR (0x100c10, address >> 8): the page FB/L2 flushes to sysmem
// target. nouveau programs it before booting GSP-RM on TU102 (nvkm_fb_preinit ->
// gf100_fb_sysmem_flush_page_init, one zeroed GFP_DMA32 page, kept for the driver's life); RM
// does not. Left at 0 (Brook before gsp16n), sysmem flushes went to physical 0: the 26 Nov GR
// idle fault (PCIe Engine NOCAT, PMU halt, Xid 62 ~1 s after GR work) matches that.
void FlushRange(const uint8_t* p, uint32_t n);
bool SysmemFlushPageInit() {
    if (!g_flushPage) {
        const PhysicalAddress p = PmmAllocPagesBelow(1,1ull<<32,MemTag::Device,KernelPid);
        if (!p) return false;
        memset(reinterpret_cast<void*>(PhysToVirt(p).raw()), 0, 4096);
        FlushRange(reinterpret_cast<const uint8_t*>(PhysToVirt(p).raw()), 4096);
        g_flushPage = p.raw();
    }
    g_flushRegBefore = g_bus.rd32(0x100c10);
    g_bus.wr32(0x100c10, uint32_t(g_flushPage >> 8));
    g_flushRegAfter = g_bus.rd32(0x100c10);
    KPrintf("nv-gsp: sysmem flush page %lx (0x100c10 %x -> %x)\n", (unsigned long)g_flushPage, g_flushRegBefore, g_flushRegAfter);
    return g_flushRegAfter == uint32_t(g_flushPage >> 8);
}
// Arm: after every check, before the first write. Latch, flush, bus master.
bool Arm(const Gpu& g, bool* latch) {
    *latch = true;
    NvGpuMarkEnginesUsed();   // the pre-reset GPU reset adds the PMC engine reset (debug_hardware.cpp)
    FlushDma();
    g_cmdBefore = PciConfigRead16(g.bus, g.dev, g.fn, 4);
    if (!(g_cmdBefore & 2)) return false;
    if (!(g_cmdBefore & 4)) PciConfigWrite16(g.bus, g.dev, g.fn, 4, uint16_t(g_cmdBefore | 4));
    g_cmdAfter = PciConfigRead16(g.bus, g.dev, g.fn, 4);
    g_runUs = NowUs();
    return (g_cmdAfter & 6) == 6;
}

void Status() {
    Out o; o.raw("{\"nv_gsp\":\"status\"");
    Front f;
    o.kb("marker", MarkerSet("/etc/nv-gsp"));
    o.kb("p3_done", g_p3Done); o.kb("fini_done", g_finiDone);
    o.ks("autostart", g_autostart.status); o.kb("rm_running", g_rmRunning); o.kb("ce_present", g_ceActiveFlag);
    o.k("rm_events"); o.raw("{"); o.kd("total", g_liveEv.total); o.kd("rc", g_liveEv.rc); o.kd("mmu", g_liveEv.mmu);
    o.kd("os_error", g_liveEv.os_error); o.kd("libos", g_liveEv.libos); o.kd("other", g_liveEv.other); o.kd("drains", g_liveEv.drains);
    o.kd("last_ms", g_liveEv.last_ms); o.kd("seq_runs", g_seqRuns); o.kd("seq_fails", g_seqFails); o.kd("lost", g_evPendLost); o.kd("swgen0_acks", g_swgen0Acks); o.kd("slow_reads", g_slowReadN); o.kd("slow_read_max_us", g_slowReadMaxUs); o.kh("slow_read_max_off", g_slowReadMaxOff); o.kh("pstate", g_liveEv.pstate); o.kd("pstate_polls", g_liveEv.pstate_polls);
    o.kd("pstate_changes", g_liveEv.pstate_changes); o.kd("pstate_errors", g_liveEv.pstate_errors); o.raw("}");
    if (FindGpu(f.g)) {
        g_bus.bar0 = f.g.bar0;
        o.kh("pci_cmd", PciConfigRead16(f.g.bus, f.g.dev, f.g.fn, 4));
        f.chip = ChipForBoot0(g_bus.rd32(0));
        if (f.chip) {
            (void)VerifyFirmware(*f.chip);
            const Preflight p = RunPreflight(g_bus, *f.chip);   // reads only
            Pre(o, p);
            o.kh("frts_err_1438", g_bus.rd32(f.chip->reg_frts_err)); o.kh("sb_err_1454", g_bus.rd32(f.chip->reg_sb_err));
            o.kh("sec2_boot_1180f8", g_bus.rd32(f.chip->reg_booter_boot_status));
        }
        f.vtd = ReadVtd();
    }
    FrontOut(o, f);
    o.send();
}

void P3() {
    Out o; o.raw("{\"nv_gsp\":\"p3\"");
    if (g_p3Done || g_finiDone) { o.ks("refused", "already ran this boot (no retry)"); o.send(); return; }
    Front f;
    if (!Prepare(f, false, nullptr)) { o.ks("refused", f.refuse); FrontOut(o, f); o.send(); return; }
    g_bus.logN = 0; g_bus.dropped = 0; g_bus.rec = true;
    KPrintf("nv-gsp: P3 FWSEC-FRTS starting (dma %lx)\n", (unsigned long)g_dma.bus);
    const P3Result r = RunP3(g_bus, *f.chip, f.in, g_dma, [&] { return Arm(f.g, &g_p3Done); });
    g_bus.rec = false;
    const uint64_t us = g_p3Done ? NowUs() - g_runUs : 0;
    o.ks("stage", r.stage); o.ks("status", BootStatusName(r.status)); o.ks("fw", FwStatusName(r.fw));
    o.kb("wrote", r.wrote); o.kh("pci_cmd_before", g_cmdBefore); o.kh("pci_cmd_after", g_cmdAfter); o.kd("run_us", us);
    Pre(o, r.pre);
    if (r.layout.fb_size) Layout(o, r.layout);
    o.kd("fwsec_version", r.fwsec.version); o.kh("fwsec_ucode_bytes", r.fwsec.ucode.n);
    o.k("run"); o.raw("{"); o.ks("step", r.run.step); o.kh("mbox0", r.run.mbox0); o.kh("mbox1", r.run.mbox1);
    o.kh("err", r.run.err); o.kh("wpr2_lo", r.run.wpr2_lo); o.kh("wpr2_hi", r.run.wpr2_hi); o.raw("}");
    if (r.diag_valid) Diag(o, r.diag);
    o.kd("trace_records", g_bus.logN); o.kd("trace_dropped", g_bus.dropped);
    FrontOut(o, f);
    KPrintf("nv-gsp: P3 %s at %s: mbox0 %x err %x WPR2 %08x/%08x (%lu us)\n", BootStatusName(r.status), r.stage,
            r.run.mbox0, r.run.err, r.run.wpr2_lo, r.run.wpr2_hi, (unsigned long)us);
    o.send();
}

RmFiniResult RmUnload(uint64_t budget_us);   // P4 section below
// Everything the fini needs, prepared once (P4 caches it so the pre-reset hook
// does no VFS reads or hashing): the checked front, booter_unload and its image buffer.
struct FiniCtx { Front f; uint8_t* unload = nullptr; uint8_t* img = nullptr; uint32_t ubytes = 0, pages = 0; bool ready = false; };
FiniCtx g_fc;
bool g_bar1Mapped = false;
// Published once per boot after BAR1 and display admission. Manual BAR1
// reprogramming and RM fini are disabled for that boot.
uint64_t g_visibleBar1 = 0;
uint64_t g_apertureTableEnd = 0;
nvbar1::FaultCounters g_apertureStats{};
bool g_dynamicBar1 = false;
uint64_t g_staticBar1Vram = 0;
uint64_t g_staticBar1Reservation = 0;
uint64_t g_glassExtraReservation = 0;
constexpr uint64_t kApertureHeapBytes = 1ull << 30;
uint64_t EnableVisibleBar1(bool staticPool, bool requestedAperture);
bool NvdMemoryStats(void*, nvdrm::MemoryStats* out);
uint8_t g_nvdPageShift = 12;
bool g_nvdPageExperiment = false;
bool g_nvdGartL2Cache = false;
bool g_nvGlassPriority = false;        // the live policy; nv-gsp glass priority / Settings
bool g_nvGlassImagePriority = false;
// The last live priority change and RM's readback of the Glass group
// (`nv-gsp glass priority status`). Written only under g_busy.
struct GlassPriorityLive {
    glass::LiveResult result = glass::LiveResult::NoChannel;   // last change (SET)
    // The SET of the last change: the failing control and its RM status.
    const char* set_stage = nullptr;
    uint32_t set_status = 0;
    // Our own record: the levels RM last accepted on every Glass group, and
    // whether that came from a live change (else from group creation).
    bool applied_live = false;
    glass::PriorityLevels applied{};
    // The newest readback of the first group, one entry per GET control.
    glass::Readback interleave_rb = glass::Readback::NotRead, timeslice_rb = glass::Readback::NotRead;
    uint32_t interleave_rb_status = 0, timeslice_rb_status = 0;
    uint32_t chid = 0, group = 0, changes = 0, refusals = 0, groups = 0;
    glass::PriorityLevels rm{};
};
GlassPriorityLive g_glassPriorityLive;
// Always-on Glass GPU timeline, guarded by g_gpuStatsLock (a leaf).
glass::Timeline g_glassTimeline;
// `nv-drm-compression` (nv_gsp/nv_compression.h): admitted at publish; the RM probe result and
// the reason are kept for `nv-gsp vm pages`.
bool g_nvdCompression = false;
const char* g_nvdCompressionWhy = "not requested";
nvgsp::CompressionInputs g_nvdCompressionIn;
// Zcull (GET_ZCULL_INFO): the RM reply kept for `nv-gsp drm zcull status`, and the live switch.
bool g_nvdZcull = true;
nvdrm::NvZcullInfo g_nvdZcullInfo{};
bool g_nvdZcullValid = false;
uint32_t g_nvdZcullRmStatus = 0;
// Boot-only opt-in. No live channel can have its mode changed by a verb.
bool g_nvdZcullCtxsw = false;
bool g_nvdZcullCtxswImage = false;
uint64_t g_zcullCtxGeometry = 0;   // atomic size (high word), alignment (low word)
// An uncertain experimental RPC may leave a reply in the shared render
// queue. Until terminal RM shutdown, refuse further render RM transactions;
// the public bare-metal protocol does not establish an echoed sequence.
zcull::TransportGate g_zcullTransport;
uint64_t g_zcullCtxStages[uint32_t(zcull::Stage::Count)]{};
uint64_t g_zcullCtxLive = 0, g_zcullCtxRetry = 0, g_zcullCtxRetained = 0;
zcull::Owners g_zcullCtxOwners;
// Zero is unpublished. Stage+1 occupies the low bits; bit 7 marks a stock retry.
uint8_t g_zcullCtxChannels[kRenderChanSlots]{};
uint64_t g_nvdL2Flushes = 0, g_nvdL2FlushTimeouts = 0, g_nvdCompressionFallbacks = 0;
constexpr uint32_t kRegL2FlushDirty = 0x70010;   // NV_UFLUSH_L2_FLUSH_DIRTY (nouveau gf100_ltc_flush)
// nv-drm GPU statistics (nv_gpu_stats.h): per-channel EXEC timing and occupancy, off unless
// /etc/nv-drm-gpu-stats or `nv-gsp gpu stats on`. The lock is a leaf: taken by the core at
// submit/retire (under a file lock) and here, held for a few stores, never around other locks.
IrqSpinLock g_gpuStatsLock{};
const nvgpustats::Hooks g_gpuStatsHooks{
    [] { return NowUs(); },
    [] { return uint64_t(IrqSpinLockAcquire(&g_gpuStatsLock)); },
    [](uint64_t flags) { IrqSpinLockRelease(&g_gpuStatsLock, flags); }};
// `nv-gsp gpu stats [on|off|reset]`: the switch, a new window, and one JSON object. Rows are
// live channels, those with work in the window first, at most kGpuStatsRows.
// Hardware fence times (nvgpustats::HwFence), guarded by g_gpuStatsLock. With the statistics
// on, NvdChanSubmit asks for the timer on the job's semaphore release (SEM_EXECUTE
// RELEASE_TIMESTAMP: the 64-bit PTIMER time in nanoseconds lands 8 bytes after the payload)
// and reads PTIMER itself; NvdChanCompleted reads both when it first sees a new seqno. Not
// yet run on hardware: `implausible` and the raw `last` triple show whether the clocks agree.
nvgpustats::HwFence g_hwFence[nvgpustats::kMaxChans];
bool g_hwFenceOn = false;   // `nv-gsp gpu stats hw`: separate, so the driver-view statistics do not depend on the release change
uint64_t NvdPtimerNs() {
    for (int tries = 0; tries < 3; ++tries) {
        const uint32_t hi = g_bus.rd32(0x9410), lo = g_bus.rd32(0x9400);
        if (g_bus.rd32(0x9410) == hi) return uint64_t(hi) << 32 | lo;
    }
    return 0;
}
// Engine status at fence signal (nvgpustats::FenceBusy), guarded by g_gpuStatsLock. The engine
// list is RM's device info table (FIFO_TAG = the PFIFO engine status index, RM engine type),
// captured with the first channel's GRCE lookup; until then nothing is read. With the statistics
// on, NvdChanCompleted reads 0x2640 + 8 * tag for every listed engine when it first sees a new
// seqno (layout assumed from nouveau gk104, see nv_gpu_stats.h). Channel contexts are matched by
// chid; RM assigns the TSG ids (implicit TSGs too) and does not tell us, so TSG contexts are
// counted as `tsg` and `solo` instead.
nvgpustats::FenceBusy g_fenceBusy[nvgpustats::kMaxChans];
uint32_t g_engTag[nvgpustats::kFenceEngines], g_engType[nvgpustats::kFenceEngines];
uint32_t g_engN = 0;   // published (release) after g_engTag/g_engType and the page mapping
constexpr uint32_t kEngStatus = 0x2640;
void NvdFenceBusySample(uint32_t chan, uint32_t chid, uint32_t done) {
    auto& fb = g_fenceBusy[chan];
    if (!fb.Fresh(done)) return;
    const uint32_t n = __atomic_load_n(&g_engN, __ATOMIC_ACQUIRE);
    if (!n) return;
    uint32_t raw[nvgpustats::kFenceEngines];
    for (uint32_t i = 0; i < n; ++i) raw[i] = g_bus.rd32(kEngStatus + g_engTag[i] * 8);
    const bool solo = nvgpustats::g_stats.Solo(chan);   // takes g_gpuStatsLock itself
    const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
    fb.Sample(done, chid, nvgpustats::kNoTsg, raw, n, solo);
    IrqSpinLockRelease(&g_gpuStatsLock, irq);
}
void NvdFenceBusyRebase() {
    const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
    for (auto& f : g_fenceBusy) f.Rebase();
    IrqSpinLockRelease(&g_gpuStatsLock, irq);
}
// Boot and diagnostic callers hold g_busy across policy changes.
void NvdSetGpuStats(bool enabled, bool hardwareTimestamps = false) {
    auto& stats = nvgpustats::g_stats;
    __atomic_store_n(&g_hwFenceOn, hardwareTimestamps, __ATOMIC_RELEASE);
    if (enabled && !stats.Enabled()) NvdFenceBusyRebase();
    stats.SetEnabled(enabled);
}

constexpr uint32_t kGpuStatsRows = 6;    // ~720 bytes a row at worst (with "fence"); Out holds 6000
void NvdGpuStatsVerb(const char* arg) {
    auto& stats = nvgpustats::g_stats;
    stats.SetHooks(&g_gpuStatsHooks);
    if (!strcmp(arg, "on") || !strcmp(arg, "off") || !strcmp(arg, "hw")) {
        NvdSetGpuStats(strcmp(arg, "off") != 0, !strcmp(arg, "hw"));
    }
    else if (!strcmp(arg, "reset")) {
        stats.Reset();
        const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
        for (auto& h : g_hwFence) h.Reset();
        for (auto& f : g_fenceBusy) f.Reset();
        IrqSpinLockRelease(&g_gpuStatsLock, irq);
    }
    else if (*arg) { DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"gpu stats expects on, hw, off or reset\"}\n"); return; }
    static nvgpustats::Snapshot snap;   // verbs are serialised (g_busy); too large for the stack
    stats.Sample(&snap);
    Out o;
    o.raw("{\"nv_gsp\":\"gpu_stats\"");
    o.ks("scope", "driver estimate from EXEC submit and completion times, not a hardware counter; "
                  "gpu_us includes waiting for a timeslice and ends when the 1 ms poller or an ioctl retires the job; hw splits it at the semaphore release using the GPU timer (newest release only)");
    o.kb("enabled", snap.enabled);
    o.kb("hw_stamps", __atomic_load_n(&g_hwFenceOn, __ATOMIC_ACQUIRE));
    o.kd("window_ms", snap.window_us / 1000);
    o.kd("any_active_us", snap.any_active_us); o.kd("any_active_permille", nvgpustats::Permille(snap.any_active_us, snap.window_us));
    o.kd("contended_us", snap.contended_us); o.kd("contended_permille", nvgpustats::Permille(snap.contended_us, snap.window_us));
    o.kd("active_channels", snap.active_chans);
    o.k("hist_upper_us"); o.raw("[");
    for (uint32_t b = 0; b + 1 < nvgpustats::kHistBuckets; ++b) { if (b) o.raw(","); o.dec(nvgpustats::HistUpperUs(b)); }
    o.raw("]");
    {   // engines read for "fence" (index = position here): [FIFO tag, RM engine type]
        const uint32_t n = __atomic_load_n(&g_engN, __ATOMIC_ACQUIRE);
        o.k("fence_engines"); o.raw("[");
        for (uint32_t i = 0; i < n; ++i) { o.raw(i ? ",[" : "["); o.dec(g_engTag[i]); o.raw(","); o.dec(g_engType[i]); o.raw("]"); }
        o.raw("]");
        o.ks("fence_match", "chid");   // TSG ids are RM's and unknown here: TSG contexts count as tsg, not busy
    }
    o.k("channels"); o.raw("[");
    uint32_t rows = 0, omitted = 0;
    for (uint32_t pass = 0; pass < 2; ++pass) {
        for (const auto& c : snap.chan) {
            if (!c.live || (c.jobs || c.in_flight ? pass != 0 : pass != 1)) continue;
            if (rows == kGpuStatsRows) { ++omitted; continue; }
            o.raw(rows++ ? ",{" : "{");
            o.kd("chid", c.chid); o.kd("pid", c.pid); o.kb("glass_priority", c.glass);
            o.kd("jobs", c.jobs); o.kd("in_flight", c.in_flight); o.kd("peak", c.peak);
            auto span = [&](const char* key, const nvgpustats::Interval& v) {
                o.k(key); o.raw("{"); o.kd("avg", v.Avg(c.jobs)); o.kd("max", v.max); o.raw("}"); };
            span("queue_us", c.queue); span("gpu_us", c.gpu); span("total_us", c.total);
            o.k("hist"); o.raw("[");
            for (uint32_t b = 0; b < nvgpustats::kHistBuckets; ++b) { if (b) o.raw(","); o.dec(c.hist[b]); }
            o.raw("]");
            o.kd("active_us", c.active_us); o.kd("occupancy_permille", nvgpustats::Permille(c.active_us, snap.window_us));
            {   // hardware split of gpu_us: submit -> semaphore release (GPU timer) -> first read by the driver
                const uint32_t slot = uint32_t(&c - snap.chan);
                const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
                const uint64_t n = g_hwFence[slot].samples, bad = g_hwFence[slot].implausible;
                const nvgpustats::Interval gpu = g_hwFence[slot].gpu, notice = g_hwFence[slot].notice;
                const uint64_t raw[3] = {g_hwFence[slot].last_submit_ns, g_hwFence[slot].last_stamp_ns, g_hwFence[slot].last_notice_ns};
                IrqSpinLockRelease(&g_gpuStatsLock, irq);
                o.k("hw"); o.raw("{"); o.kd("samples", n); o.kd("implausible", bad);
                o.k("gpu_us"); o.raw("{"); o.kd("avg", gpu.Avg(n)); o.kd("max", gpu.max); o.raw("}");
                o.k("notice_us"); o.raw("{"); o.kd("avg", notice.Avg(n)); o.kd("max", notice.max); o.raw("}");
                o.k("last_ns"); o.raw("["); o.dec(raw[0]); o.raw(","); o.dec(raw[1]); o.raw(","); o.dec(raw[2]); o.raw("]}");
            }
            {   // engine status when the driver first saw each new seqno (nvgpustats::FenceBusy)
                const uint32_t slot = uint32_t(&c - snap.chan);
                const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
                const nvgpustats::FenceBusy fb = g_fenceBusy[slot];
                IrqSpinLockRelease(&g_gpuStatsLock, irq);
                o.k("fence"); o.raw("{"); o.kd("n", fb.sampled); o.kd("busy", fb.busy); o.kd("any", fb.any_busy);
                o.kd("tsg", fb.tsg_busy); o.kd("solo", fb.solo_busy); o.kd("bad", fb.bad);
                o.k("eng"); o.raw("[");
                for (uint32_t e = 0; e < nvgpustats::kFenceEngCounted; ++e) { if (e) o.raw(","); o.dec(fb.eng[e]); }
                o.raw("]"); o.kh("raw", fb.last_raw); o.kd("raw_eng", fb.last_eng); o.raw("}");
            }
            o.raw("}");
        }
    }
    o.raw("]");
    o.kd("omitted", omitted);
    o.send();
}
// `nv-gsp gpu waits`: syncobj waits by process for the same window (nvgpustats::WaitRow).
void NvdGpuWaitsVerb() {
    static nvgpustats::Snapshot snap;   // verbs are serialised (g_busy)
    nvgpustats::g_stats.SetHooks(&g_gpuStatsHooks);
    nvgpustats::g_stats.Sample(&snap);
    Out o;
    o.raw("{\"nv_gsp\":\"gpu_waits\"");
    o.ks("scope", "syncobj wait ioctls by process; completion is polled (1 ms poller or an ioctl's pump) and the waiter "
                  "rechecks after each 1 ms sleep, so last_sleep_us bounds completion seen by the driver -> waiter");
    o.kb("enabled", snap.enabled); o.kd("window_ms", snap.window_us / 1000); o.kd("unlisted", snap.wait_unlisted);
    o.k("hist_upper_us"); o.raw("[");
    for (uint32_t b = 0; b + 1 < nvgpustats::kHistBuckets; ++b) { if (b) o.raw(","); o.dec(nvgpustats::HistUpperUs(b)); }
    o.raw("]");
    o.k("processes"); o.raw("[");
    bool first = true;
    for (const auto& r : snap.wait) {
        if (!r.used) continue;
        o.raw(first ? "{" : ",{"); first = false;
        o.kd("pid", r.pid); o.kd("waits", r.waits); o.kd("ok", r.ok); o.kd("timeouts", r.timeouts); o.kd("errors", r.errors);
        o.kd("immediate", r.immediate); o.kd("no_fence", r.missing); o.kd("timeline", r.timeline);
        o.kd("slept", r.slept); o.kd("sleeps", r.sleeps);
        o.k("wait_us"); o.raw("{"); o.kd("avg", r.dur.Avg(r.waits)); o.kd("max", r.dur.max); o.raw("}");
        o.k("longest_sleep_us"); o.raw("{"); o.kd("avg", r.longest_sleep.Avg(r.slept)); o.kd("max", r.longest_sleep.max); o.raw("}");
        o.k("last_sleep_us"); o.raw("{"); o.kd("avg", r.last_sleep.Avg(r.slept)); o.kd("max", r.last_sleep.max); o.raw("}");
        o.k("hist"); o.raw("[");
        for (uint32_t b = 0; b < nvgpustats::kHistBuckets; ++b) { if (b) o.raw(","); o.dec(r.hist[b]); }
        o.raw("]}");
    }
    o.raw("]");
    o.send();
}
bool FiniReady(Out* o) {
    if (g_fc.ready) return true;
    Front f; uint8_t* unload = nullptr;
    if (!Prepare(f, true, &unload)) { if (o) { o->ks("refused", f.refuse); FrontOut(*o, f); } return false; }
    const uint32_t ubytes = f.chip->fw[kFwBooterUnload].bytes, pages = (ubytes + 4095) / 4096;
    VirtualAddress img = VmmAllocPages(pages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
    if (!img) { if (o) o->ks("refused", "no booter image buffer"); return false; }
    g_fc.f = f; g_fc.unload = unload; g_fc.img = reinterpret_cast<uint8_t*>(img.raw()); g_fc.ubytes = ubytes; g_fc.pages = pages;
    g_fc.ready = true;
    return true;
}
bool CePresentStop(bool wait_lock, uint32_t* freed);   // CE present section below
uint32_t GrStopLive(bool terminal, bool* refused = nullptr);   // GR section below
struct FiniOutcome { bool rm = false; RmFiniResult rmf; FiniResult r; };
FiniOutcome FiniCore(uint64_t rm_budget_us) {
    FiniOutcome x;
    x.rm = g_rmRunning;
    if (x.rm) {   // GSP-RM is up (p4 this boot): UNLOADING_GUEST_DRIVER first, then the P3b sequence
        uint32_t ceFreed = 0;
        if (!CePresentStop(rm_budget_us > 2000000, &ceFreed)) {
            x.rmf.stage = x.r.stage = "ce-drain";
            x.rmf.status = x.r.status = BootStatus::Timeout;
            return x;
        }
        StopCompletionIrq();
        NvDrmRetract();   // renderD130 refuses new opens before RM goes away
        (void)GrStopLive(true);                                       // GR scrubber WAR teardown + free (nouveau order)
        g_finiDone = true;
        x.rmf = RmUnload(rm_budget_us);
        g_rmRunning = false;
        g_bar1Mapped = false;    // RM unload returns BAR1 to physical mode
    }
    if (!(x.rm && x.rmf.status != BootStatus::Ok))
        x.r = RunFini(g_bus, *g_fc.f.chip, g_fc.f.in, Span{g_fc.unload, g_fc.ubytes}, g_dma, g_fc.img, g_fc.pages * 4096,
                      [&] { return Arm(g_fc.f.g, &g_finiDone); }, !x.rm);
    return x;
}
void Fini() {
    Out o; o.raw("{\"nv_gsp\":\"fini\"");
    if (__atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE) || g_staticBar1Reservation) {
        o.ks("refused", "BAR1 is owned by renderD130 for this boot"); o.send(); return;
    }
    if (g_finiDone) { o.ks("refused", "already ran this boot (no retry)"); o.send(); return; }
    if (!FiniReady(&o)) { o.send(); return; }
    const Front& f = g_fc.f;
    g_bus.logN = 0; g_bus.dropped = 0; g_bus.rec = true;
    KPrintf("nv-gsp: P3b fini (FWSEC-SB, booter_unload) starting\n");
    const FiniOutcome x = FiniCore(5000000);
    const FiniResult& r = x.r;
    g_bus.rec = false;
    if (x.rm) {
        o.k("rm_unload"); o.raw("{"); o.ks("stage", x.rmf.stage); o.ks("status", BootStatusName(x.rmf.status));
        o.kd("q", uint32_t(x.rmf.q)); o.kb("halted", x.rmf.halted); o.kh("mbox0", x.rmf.mbox0_after); o.raw("}");
    }
    const uint64_t us = g_finiDone ? NowUs() - g_runUs : 0;
    o.ks("stage", r.stage); o.ks("status", BootStatusName(r.status)); o.ks("fw", FwStatusName(r.fw)); o.kb("wrote", r.wrote);
    o.kh("pci_cmd_before", g_cmdBefore); o.kh("pci_cmd_after", g_cmdAfter); o.kd("run_us", us);
    o.kh("wpr2_lo_before", r.wpr2_lo_before); o.kh("wpr2_hi_before", r.wpr2_hi_before);
    o.k("sb"); o.raw("{"); o.ks("step", r.sb.step); o.kh("mbox0", r.sb.mbox0); o.kh("err", r.sb.err);
    o.kh("wpr2_lo", r.sb.wpr2_lo); o.kh("wpr2_hi", r.sb.wpr2_hi); o.raw("}");
    o.k("unload"); o.raw("{"); o.ks("step", r.unload.step); o.kh("debug", r.unload.debug); o.kh("mbox0", r.unload.mbox0);
    o.kh("mbox1", r.unload.mbox1); o.kh("wpr2_lo", r.unload.wpr2_lo); o.kh("wpr2_hi", r.unload.wpr2_hi); o.raw("}");
    o.kh("bar1_block_after", g_bus.rd32(f.chip->reg_bar1_block));
    if (r.diag_valid) Diag(o, r.diag);
    o.kd("trace_records", g_bus.logN);
    FrontOut(o, f);
    KPrintf("nv-gsp: P3b %s at %s: SB err %x, unload mbox0 %x, WPR2 %08x/%08x -> %08x/%08x\n", BootStatusName(r.status),
            r.stage, r.sb.err, r.unload.mbox0, r.wpr2_lo_before, r.wpr2_hi_before, r.unload.wpr2_lo, r.unload.wpr2_hi);
    o.send();
}

volatile bool g_clockReadsStopped = false;   // set once, for good: a clock read ends at its next look
// Longer than any clock read takes once it is told to stop, and short beside the 5 s reset watchdog.
constexpr uint32_t kQuiesceBusyWaits = 100, kQuiesceBusyWaitMilliseconds = 1;
// Kernel code is not preempted, so a holder asleep on this CPU runs again only if we sleep too.
// The panic and stall-watchdog resets arrive with interrupts off and other CPUs parked: no waiting.
bool QuiesceSleep() {
    uint64_t flags;
    constexpr uint64_t interruptsEnabled = 1u << 9;   // RFLAGS.IF
    __asm__ volatile("pushfq; popq %0" : "=r"(flags) :: "memory");
    if (!(flags & interruptsEnabled) || !SchedulerIsRunning() || !ProcessCurrent()) return false;
    SchedulerSleepMs(kQuiesceBusyWaitMilliseconds);
    return true;
}

// Pre-reset quiesce (registered once GSP-RM reached INIT_DONE). Runs before
// nv-disp's quiesce and the GPU FLR (hooks run newest first): RM fini while
// BAR1/display are as RM left them; afterwards BAR1 is physical again, so the
// nv-disp teardown through BAR1 works as before P4. Serial output only; no
// VFS; skipped when a verb still holds the GPU after a short wait.
void GspRmQuiesceForReset() {
    if (!g_rmRunning || g_finiDone || !g_fc.ready) return;
    __atomic_store_n(&g_clockReadsStopped, true, __ATOMIC_RELEASE);
    if (!TakeBusyWithin(g_busy, kQuiesceBusyWaits, QuiesceSleep)) { SerialPuts("nv-gsp: pre-reset RM fini skipped (verb busy)\n"); return; }
    PlatformPowerExtendResetWatchdog(5000);   // RM unload (1.5 s budget) + FWSEC-SB + booter_unload
    SerialPuts("nv-gsp: pre-reset RM fini (UNLOADING_GUEST_DRIVER, FWSEC-SB, booter_unload)\n");
    g_bus.rec = false;
    const FiniOutcome x = FiniCore(1500000);
    SerialPrintf("nv-gsp: pre-reset RM unload %s (mbox0 %x), fini %s at %s, WPR2 %08x/%08x\n", BootStatusName(x.rmf.status),
                 x.rmf.mbox0_after, BootStatusName(x.r.status), x.r.stage, g_bus.rd32(kRegWpr2Lo), g_bus.rd32(kRegWpr2Hi));
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
}
bool g_quiesceHooked = false;

// ------------------------------------------------------------------ P4
// GSP-RM to INIT_DONE. All sysmem comes from contiguous PMM runs (direct
// map, physical = bus address); nothing is freed while RM may use it.
struct RmState {
    RmObjects objs;
    RpcChannel* ch = nullptr;
    uint8_t* rx = nullptr;
    uint32_t rxcap = 0;
    // every region handed to the GPU, for the one-time flush after building
    static constexpr uint32_t kMaxRegions = 8192;
    DmaRegion regions[kMaxRegions];
    uint32_t nregions = 0;
    bool overflow = false;
    uint64_t wait_deadline_us = 0;
    uint32_t waits = 0;
};
RmState* g_rm = nullptr;
bool RmAlloc(uint32_t bytes, DmaRegion* r) {
    const uint32_t pages = (bytes + 4095) / 4096;
    const PhysicalAddress p = PmmAllocPagesBelow(pages,1ull<<39,MemTag::Device,KernelPid);
    if (!p) return false;
    r->cpu = reinterpret_cast<uint8_t*>(PhysToVirt(p).raw());
    r->bus = p.raw();
    r->bytes = pages * 4096;
    memset(r->cpu, 0, r->bytes);
    if (g_rm->nregions < RmState::kMaxRegions) g_rm->regions[g_rm->nregions++] = *r; else g_rm->overflow = true;
    return true;
}
// The channel method buffer, sysmem: optionally naturally aligned to its power-of-two size, as
// Linux dma_alloc_coherent gives nouveau (26 Nov A/B; RmAlloc alone is only page aligned).
bool g_mthdbufAlign = false;
bool MthdbufAlloc(uint32_t bytes, M2Sys* m) {
    uint32_t al = 0x1000; while (al < bytes) al <<= 1;
    DmaRegion d;
    if (!RmAlloc(g_mthdbufAlign ? bytes + al : bytes, &d)) return false;
    const uint64_t bus = g_mthdbufAlign ? (d.bus + al - 1) & ~uint64_t(al - 1) : d.bus;
    m->cpu = d.cpu + (bus - d.bus); m->bus = bus; m->bytes = bytes;
    // one PmmAllocPages run: physically contiguous by construction (frames bus, bus+0x1000, ...)
    KPrintf("nv-gsp: method buffer %lx..%lx (%u B, %s)\n", (unsigned long)bus, (unsigned long)(bus + bytes - 1), bytes,
            g_mthdbufAlign ? "size-aligned" : "page-aligned");
    return true;
}
void FlushRange(const uint8_t* p, uint32_t n) {
    for (uint32_t o = 0; o < n; o += 64) __asm__ volatile("clflush (%0)" ::"r"(p + o) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}
struct RmSync {   // CPU writes -> memory before a doorbell / boot step (cmdq region)
    void operator()() { if (g_rm && g_rm->objs.q.base) FlushRange(g_rm->objs.q.cmdq(), kQueueBytes); }
};
struct RmWait {   // msgq poll: drop stale lines, short pause, bounded by the deadline
    bool operator()() {
        ++g_rm->waits;
        FlushRange(g_rm->objs.q.msgq(), kQueueBytes);
        g_bus.udelay(20);
        return NowUs() < g_rm->wait_deadline_us;
    }
};
RmSync g_rmSync;
using LiveRmApi = RmApi<RmWait, GspDoorbell<Bar0Bus, RmSync>>;

RmFiniResult RmUnload(uint64_t budget_us) {
    RmWait w; g_rm->wait_deadline_us = NowUs() + budget_us;
    return RunRmUnload(g_bus, *ChipForBoot0(g_bus.rd32(0)), g_rm->ch, g_rm->rx, g_rm->rxcap, w, g_rmSync);
}
bool PciIdentityOf(const Gpu& g, PciIdentity* p) {
    p->bar0 = g.bar0;
    const uint32_t b1l = PciConfigRead32(g.bus, g.dev, g.fn, 0x14), b1h = PciConfigRead32(g.bus, g.dev, g.fn, 0x18);
    const uint32_t b3l = PciConfigRead32(g.bus, g.dev, g.fn, 0x1c), b3h = PciConfigRead32(g.bus, g.dev, g.fn, 0x20);
    p->bar1 = (uint64_t(b1h) << 32) | (b1l & ~0xfu);
    p->bar3 = (uint64_t(b3h) << 32) | (b3l & ~0xfu);
    const uint32_t id = PciConfigRead32(g.bus, g.dev, g.fn, 0), ss = PciConfigRead32(g.bus, g.dev, g.fn, 0x2c);
    p->vendor = uint16_t(id); p->device = uint16_t(id >> 16);
    p->subvendor = uint16_t(ss); p->subdevice = uint16_t(ss >> 16);
    p->revision = uint8_t(PciConfigRead32(g.bus, g.dev, g.fn, 8));
    p->bus = g.bus; p->dev = g.dev; p->fn = g.fn;
    return p->bar1 && p->bar3 && p->vendor == 0x10de;
}
template <class T> T* NewIn(uint64_t bytes) {
    VirtualAddress v = VmmAllocPages((bytes + 4095) / 4096, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
    if (!v) return nullptr;
    memset(reinterpret_cast<void*>(v.raw()), 0, size_t(bytes));
    return reinterpret_cast<T*>(v.raw());
}

// ------------------------------------------------- static info, BAR1 handover
uint64_t g_bar1Phys = 0;
StaticInfo g_static;

// GET_ZCULL_INFO source, as nouveau r570_gr_get_ctxbufs_and_zcull_info: RM's GR zcull geometry
// plus the GRAPHICS_ZCULL context-buffer size/alignment, both static RM info on the internal
// subdevice (no GR context needed). Caller holds the nv-aux lock. A failed or unusable reply
// leaves zcull unpublished (NVK keeps it off). Stock channels retain the RM default.
// The separate, boot-opt-in ctxsw path consumes the validated size/alignment only
// after a render channel has been promoted and before it can be scheduled.
void ZcullQuery(LiveRmApi& api, nvdrm::DeviceInfo& d) {
    namespace g = rm570::gr;
    g::GET_ZCULL_INFO_PARAMS z = {};
    g_nvdZcullValid = false;
    __atomic_store_n(&g_zcullCtxGeometry, uint64_t(0), __ATOMIC_RELEASE);
    if (!api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, g::NV2080_CTRL_CMD_GR_GET_ZCULL_INFO,
                     &z, sizeof(z))) {
        g_nvdZcullRmStatus = api.status;
        KPrintf("nv-drm: zcull info query failed (rm 0x%x); zcull stays off\n", api.status);
        return;
    }
    static g::GET_CONTEXT_BUFFERS_INFO_PARAMS ctx;
    __builtin_memset(&ctx, 0, sizeof(ctx));
    const bool ctx_ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice,
                                    g::NV2080_CTRL_CMD_INTERNAL_STATIC_KGR_GET_CONTEXT_BUFFERS_INFO, &ctx, sizeof(ctx));
    nvdrm::NvZcullInfo& o = g_nvdZcullInfo;
    o = {z.widthAlignPixels, z.heightAlignPixels, z.pixelSquaresByAliquots, z.aliquotTotal,
         z.zcullRegionByteMultiplier, z.zcullRegionHeaderSize, z.zcullSubregionHeaderSize, z.subregionCount,
         z.subregionWidthAlignPixels, z.subregionHeightAlignPixels,
         ctx_ok ? ctx.engine[0][g::CTX_GRAPHICS_ZCULL].size : 0u,
         ctx_ok ? ctx.engine[0][g::CTX_GRAPHICS_ZCULL].alignment : 0u};
    g_nvdZcullRmStatus = 0;
    g_nvdZcullValid = nvdrm::ZcullInfoUsable(o);
    d.zcull = o;
    d.has_zcull = g_nvdZcullValid;
    if (g_nvdZcullValid)
        __atomic_store_n(&g_zcullCtxGeometry, (uint64_t(o.ctxsw_size) << 32) | o.ctxsw_align, __ATOMIC_RELEASE);
    if (!g_nvdZcullValid) KPrintf("nv-drm: zcull info from RM is not usable; zcull stays off\n");
}
uint8_t g_staticRaw[kStaticInfoBytes];
bool g_staticValid = false;
nvdrm::VramHeap g_heap;
IrqSpinLock g_heapLock{};
VramLayout g_vramLayout;
bool g_vramLayoutReady = false;
uint64_t g_userVramBytes = 0;
uint64_t g_nvdGartBytes = 0;
struct GlassGartAudit {
    uint64_t allocs = 0, frees = 0, allocated = 0, freed = 0, peak = 0;
};
GlassGartAudit g_glassGart;
IrqSpinLock g_glassGartLock{};
Bar1Map g_bar1;
constexpr uint64_t kBar1Bytes = nvbar1::kApertureBytes;   // TU104 BAR1 without ReBAR (design §3.3); checked against the boot map
void StaticJson(Out& o, const StaticInfo& s) {
    o.k("static"); o.raw("{");
    char u[42]; FormatUuid(s.uuid, u);
    o.ks("uuid", s.uuid_ok ? u : "?"); o.kh("gid_flags", s.gid_flags); o.ks("name", s.name); o.ks("short_name", s.short_name);
    o.kh("fb_length", s.fb_length); o.kd("fb_bus_width", s.fb_bus_width); o.kd("fb_ram_type", s.fb_ram_type);
    o.kd("l2_cache", s.l2_cache); o.kh("bar1_pde", s.bar1_pde); o.kh("bar2_pde", s.bar2_pde);
    o.kh("h_internal_client", s.h_internal_client); o.kh("h_internal_device", s.h_internal_device);
    o.kh("h_internal_subdevice", s.h_internal_subdevice); o.kb("split_vas", s.split_vas); o.kb("uefi", s.uefi);
    o.kb("efi_init", s.efi_init); o.kb("vbios_valid", s.vbios_valid);
    o.kh("fw_non_wpr_heap_offset", s.fw_non_wpr_heap_offset); o.kh("fw_frts_offset", s.fw_frts_offset);
    o.kh("usable_lo", s.usable_lo); o.kh("usable_hi", s.usable_hi);
    o.k("fb_regions"); o.raw("[");
    for (uint32_t i = 0; i < s.fb_regions; ++i) {
        const FbRegion& f = s.fb[i];
        if (i) o.raw(",");
        o.raw("{"); o.kh("base", f.base); o.kh("limit", f.limit); o.kh("reserved", f.reserved); o.kh("perf", f.performance);
        o.kb("comp", f.compressed); o.kb("iso", f.iso); o.kb("prot", f.prot); o.raw("}");
    }
    o.raw("]}");
}
void Bar1Json(Out& o, const Bar1Map& m) {
    o.k("bar1"); o.raw("{"); o.ks("stage", m.stage); o.ks("status", m.status); o.kh("block", m.block); o.kh("inst", m.inst);
    o.kh("inst_pdb_raw", m.inst_pdb_raw); o.kh("pdb", m.pdb);
    o.k("pd3_old"); o.raw("["); for (uint32_t i = 0; i < 4; ++i) { if (i) o.raw(","); o.hex(m.pd3_old[i]); } o.raw("]");
    o.kb("rm_tree", m.rm_tree); o.kb("rm_tree_sys", m.rm_tree_sys); o.kd("rm_valid", m.rm_valid);
    o.k("rm_first"); o.raw("[");
    for (uint32_t i = 0; i < m.rm_valid && i < 4; ++i) { if (i) o.raw(","); o.raw("["); o.hex(m.rm_first_va[i]); o.raw(","); o.hex(m.rm_first_pte[i]); o.raw("]"); }
    o.raw("]"); o.kh("pd3_new", m.pd3_new); o.kd("tables", m.tables); o.kd("ptes", m.ptes); o.kd("page_shift", m.page_shift);
    o.kb("committed", m.committed); o.kb("invalidated", m.invalidated); o.kd("probes", m.probes); o.kd("probes_equal", m.probes_equal);
    o.k("probe"); o.raw("[");
    for (uint32_t i = 0; i < 3; ++i) { if (i) o.raw(","); o.raw("["); o.hex(m.probe_va[i]); o.raw(","); o.hex(m.probe_pramin[i]);
        o.raw(","); o.hex(m.probe_bar1[i]); o.raw("]"); }
    o.raw("]}");
}
// One UC page of BAR1, remapped per read (never freed; the first RAM leaf is released).
VirtualAddress g_bar1ProbeVa{};
bool Bar1Read(uint64_t off, uint32_t* v) {
    if (!g_bar1Phys || off > kBar1Bytes - kBar1HostOverfetchGuard - 4) return false;
    if (!g_bar1ProbeVa) {
        VirtualAddress va = VmmAllocPages(1, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
        if (!va) return false;
        const auto leaf = VmmDetachPage(KernelPageTable, va); if (leaf) PmmFreePage(VmmLeafPhysical(leaf));
        g_bar1ProbeVa = va;
    } else (void)VmmDetachPage(KernelPageTable, g_bar1ProbeVa);
    __asm__ volatile("invlpg (%0)" ::"r"(g_bar1ProbeVa.raw()) : "memory");
    if (!VmmMapPage(KernelPageTable, g_bar1ProbeVa, PhysicalAddress((g_bar1Phys + off) & ~0xfffull),
                    VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU, MemTag::Device, KernelPid)) return false;
    *v = reinterpret_cast<volatile uint32_t*>(g_bar1ProbeVa.raw() + (off & 0xfff))[0];
    return true;
}
// BAR1 page-table pages (27 Nov fix): VRAM from a reserved client FB arena that
// GSP-RM's static info marks client-usable (checked in Bar1MapLocked), below the GR arena; the
// old sysmem tree stays selectable with /etc/nv-gsp-bar1-sysmem-tables for A/B.
constexpr uint64_t kBar1PtLo = kBar1Tables.lo, kBar1PtHi = kBar1Tables.hi;
struct Bar1PageAlloc {
    bool vram = true;
    uint64_t next = kBar1PtLo;
    bool operator()(uint64_t* bus, uint8_t** cpu) {
        if (vram) { if (next + 0x1000 > kBar1PtHi) return false; *bus = next; *cpu = nullptr; next += 0x1000; return true; }
        DmaRegion d; if (!RmAlloc(0x1000, &d)) return false; *bus = d.bus; *cpu = d.cpu; return true; }
    void flush(uint8_t* p) { FlushRange(p, 0x1000); }
};
// nv_snap PRAMIN reader (nv_disp_live.cpp); callers hold the nv-aux lock, which serialises PRAMIN.
uint32_t DispPraminRd(uint64_t vram) {
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0)); if (!c) return 0xffffffffu;
    Pramin<Bar0Bus> pr(g_bus, *c); const uint32_t v = pr.rd32(vram); pr.Restore(); return v;
}
// Caller holds the nv-aux lock (no compositor BAR1/PRAMIN traffic).
bool Bar1MapLocked(uint8_t shift) {
    if (!g_rmRunning || !g_staticValid || g_bar1Mapped) return false;
    BootResourceClassification bc{};
    constexpr uint32_t allowed = (1u << uint32_t(MemoryType::Reserved)) | (1u << uint32_t(MemoryType::Mmio));
    if (!g_bar1Phys || !AcpiClassifyBootRange(g_bar1Phys, kBar1Bytes, bc) || (bc.types & ~allowed)) {
        g_bar1 = Bar1Map{}; g_bar1.status = "BAR1 range not MMIO in the boot map"; return false;
    }
    Bar1PageAlloc pa;
    pa.vram = !PathExists("/etc/nv-gsp-bar1-sysmem-tables");
    if (pa.vram && !VramRangeIsClient(g_static, kBar1PtLo, kBar1PtHi)) {
        g_bar1 = Bar1Map{}; g_bar1.status = "BAR1 table arena not in a client FB region"; return false;
    }
    KPrintf("nv-gsp: BAR1 identity tables in %s\n", pa.vram ? "VRAM (client FB arena 0x10ff00000)" : "sysmem (A/B)");
    uint64_t back = 0x4343000;
#if defined(BROOK_NV_DISPLAY)
    if (VmmNvStaticBar1Prepared(g_bar1Phys)) back = 2 * nvbar1::kScanoutSlot;
#endif
    const uint64_t probes[3] = {0x0, back, 0xff13000};   // GOP, CPU-visible back slot, instmem
    g_bar1 = MapBar1Identity(g_bus, *ChipForBoot0(g_bus.rd32(0)), pa, g_static.bar1_pde, kBar1Bytes, probes, 3,
                             [](uint64_t off, uint32_t* v) { return Bar1Read(off, v); }, shift);
    g_apertureTableEnd = pa.vram && shift == 16 && g_bar1.ok() && g_bar1.invalidated
        ? pa.next : 0;
    g_bar1Mapped = g_bar1.committed;
    if (g_bar1Mapped) NvDispSetBar1Diag(DispPraminRd, g_bar1.pdb, g_bar1.pd3_new);   // nv_snap: PD3[0] + ring via PRAMIN
    KPrintf("nv-gsp: BAR1 identity map %s at %s (RM PD3[0] %lx -> %lx, %u ptes, probes %u/%u)\n", g_bar1.status, g_bar1.stage,
            (unsigned long)g_bar1.pd3_old[0], (unsigned long)g_bar1.pd3_new, g_bar1.ptes, g_bar1.probes_equal, g_bar1.probes);
    return g_bar1.ok();
}

void P4(bool keepDisplay) {
    Out o; o.raw("{\"nv_gsp\":\"p4\"");
    if (g_p3Done || g_p4Done || g_finiDone) { o.ks("refused", "a falcon run already happened this boot (no retry)"); o.send(); return; }
    Front f; uint8_t* unloadBlob = nullptr;
    if (!Prepare(f, true, &unloadBlob)) { o.ks("refused", f.refuse); FrontOut(o, f); o.send(); return; }
    const ChipOps& c = *f.chip;
    PciIdentity pci;
    if (!PciIdentityOf(f.g, &pci)) { o.ks("refused", "PCI identity/BARs"); o.send(); return; }
    g_bar1Phys = pci.bar1;
    if (!g_fc.ready) {   // cache the fini inputs now (the pre-reset hook must not touch the VFS)
        const uint32_t ubytes = c.fw[kFwBooterUnload].bytes, upages = (ubytes + 4095) / 4096;
        VirtualAddress uimg = VmmAllocPages(upages, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
        if (!uimg) { o.ks("refused", "no booter image buffer"); o.send(); return; }
        g_fc.f = f; g_fc.unload = unloadBlob; g_fc.img = reinterpret_cast<uint8_t*>(uimg.raw());
        g_fc.ubytes = ubytes; g_fc.pages = upages; g_fc.ready = true;
    }
    // firmware: the ELF (28.5 MB), the RISC-V bootloader and booter_load, hash-checked again on load
    uint8_t* elfBlob = LoadFile(c, kFwGsp);
    uint8_t* rblBlob = LoadFile(c, kFwBootloader);
    uint8_t* loadBlob = LoadFile(c, kFwBooterLoad);
    if (!elfBlob || !rblBlob || !loadBlob) { o.ks("refused", "firmware load failed"); o.send(); return; }
    GspElf elf; RiscvBootloader rbl; BooterImage booter;
    if (ParseGspElf(Span{elfBlob, c.fw[kFwGsp].bytes}, &elf) != FwStatus::Ok ||
        ParseRiscvBootloader(Span{rblBlob, c.fw[kFwBootloader].bytes}, &rbl) != FwStatus::Ok ||
        ParseBooter(Span{loadBlob, c.fw[kFwBooterLoad].bytes}, &booter) != FwStatus::Ok) {
        o.ks("refused", "firmware parse failed"); o.send(); return;
    }
    uint8_t* bimg = NewIn<uint8_t>(booter.image.n);
    if (!g_rm) g_rm = NewIn<RmState>(sizeof(RmState));
    if (!bimg || !g_rm || !BuildBooterImage(booter, bimg, booter.image.n)) { o.ks("refused", "no memory"); o.send(); return; }
    g_rm->ch = NewIn<RpcChannel>(sizeof(RpcChannel));
    g_rm->rxcap = 2 * kMaxElemBytes;
    g_rm->rx = NewIn<uint8_t>(g_rm->rxcap);
    if (!g_rm->ch || !g_rm->rx) { o.ks("refused", "no memory"); o.send(); return; }
    f.in.elf_size = elf.fwimage.n;
    f.in.boot_size = rbl.payload.n;
    auto prepare = [&](const FbLayout& L) -> const char* {
        auto alloc = [](uint32_t bytes, DmaRegion* r) { return RmAlloc(bytes, r); };
        if (const char* e = BuildRmObjects(alloc, elf, rbl, L, &g_rm->objs)) return e;
        if (g_rm->overflow) return "region list overflow";
        for (uint32_t i = 0; i < g_rm->nregions; ++i) FlushRange(g_rm->regions[i].cpu, g_rm->regions[i].bytes);
        return nullptr;
    };
    g_bus.logN = 0; g_bus.dropped = 0; g_bus.rec = true;
    KPrintf("nv-gsp: P4 GSP-RM boot starting (FWSEC-FRTS, booter_load, INIT_DONE)\n");
    RmWait wait;
    g_rm->wait_deadline_us = ~0ull;
    uint64_t armUs = 0;
    auto arm = [&] {
        if (!Arm(f.g, &g_p4Done)) return false;
        if (!SysmemFlushPageInit()) return false;
        armUs = NowUs();
        g_rm->wait_deadline_us = armUs + 15000000;   // INIT_DONE took ~0.9 s after booter under Linux
        return true;
    };
    // keep-display: no compositor/nv-disp BAR1 traffic from the boot until BAR1 is remapped
    NvAuxLock* lock = keepDisplay ? NvAuxSharedLock() : nullptr;
    if (lock) NvAuxAcquire(lock);
    const uint64_t lockUs = NowUs();
    LoadExtraRegistry();
    g_grSkipScrubber = PathExists("/etc/nv-gsp-no-scrubber");
    g_swgen0Ack = PathExists("/etc/nv-gsp-swgen0-ack");
    g_sysInfoPrimary = PathExists("/etc/nv-gsp-primary");
    if (g_sysInfoPrimary) KPrintf("nv-gsp: SET_SYSTEM_INFO bIsPrimary=1 (/etc/nv-gsp-primary)\n");
    if (g_swgen0Ack) KPrintf("nv-gsp: SWGEN0 ack in the event drainer (/etc/nv-gsp-swgen0-ack)\n");
    if (g_grSkipScrubber) KPrintf("nv-gsp: GR scrubber channel skipped (/etc/nv-gsp-no-scrubber)\n");
    static P4Result r;
    r = RunP4(g_bus, c, f.in, g_dma, pci, booter, bimg, &g_rm->objs, g_rm->ch, g_rm->rx, g_rm->rxcap,
              prepare, arm, wait, g_rmSync);
    g_bus.rec = false;
    g_rmRunning = r.init_done;
    if (r.static_ok) {
        g_static = r.si;
        memcpy(g_staticRaw, r.static_raw, kStaticInfoBytes);
        g_staticValid = true;
        g_vramLayoutReady = BuildVramLayout(g_static, g_heap, g_vramLayout);
        KPrintf("nv-drm: RM VRAM layout %s, client %lu MiB, fixed exclusions %lu MiB, engine arenas %lu MiB\n",
                g_vramLayoutReady ? "ready" : "refused",
                (unsigned long)(g_vramLayout.rm_client_bytes >> 20),
                (unsigned long)(g_vramLayout.fixed_client_bytes >> 20),
                (unsigned long)((kGrArenaBytes + kCeArenaBytes) >> 20));
    }
    bool mapped = false;
    // 27 Nov split: keep-display boot without patching RM's BAR1 page directory (/etc/nv-gsp-no-bar1-identity)
    if (lock && r.init_done && r.si.ok && PathExists("/etc/nv-gsp-no-bar1-identity"))
        KPrintf("nv-gsp: keep-display P4 without the BAR1 identity map (/etc/nv-gsp-no-bar1-identity)\n");
    else if (lock && r.init_done && r.si.ok) mapped = Bar1MapLocked(16);
    if (lock) NvAuxRelease(lock);
    const uint64_t heldUs = lock ? NowUs() - lockUs : 0;
    if (r.init_done && !g_quiesceHooked) g_quiesceHooked = PlatformPowerAddQuiesce(GspRmQuiesceForReset);
    o.ks("stage", r.stage); o.ks("status", BootStatusName(r.status)); o.kd("q", uint32_t(r.q)); o.kb("wrote", r.p3.wrote);
    o.kh("pci_cmd_before", g_cmdBefore); o.kh("pci_cmd_after", g_cmdAfter);
    Pre(o, r.p3.pre);
    if (r.p3.layout.fb_size) Layout(o, r.p3.layout);
    o.k("fwsec"); o.raw("{"); o.ks("step", r.p3.run.step); o.kh("mbox0", r.p3.run.mbox0); o.kh("err", r.p3.run.err);
    o.kh("wpr2_lo", r.p3.run.wpr2_lo); o.kh("wpr2_hi", r.p3.run.wpr2_hi); o.raw("}");
    o.k("booter"); o.raw("{"); o.ks("step", r.booter.step); o.kh("debug", r.booter.debug); o.kh("mbox0", r.booter.mbox0);
    o.kh("mbox1", r.booter.mbox1); o.kh("wpr2_lo", r.booter.wpr2_lo); o.kh("wpr2_hi", r.booter.wpr2_hi);
    o.kd("t_us", r.t_booter_us); o.raw("}");
    o.k("rm"); o.raw("{"); o.kb("init_done", r.init_done); o.kd("t_init_done_us", r.t_init_done_us);
    o.kd("seq_runs", r.seq_runs); o.ks("seq_status", SeqStatusName(r.seq.status)); o.kd("seq_commands", r.seq.commands);
    o.kd("seq_fail_index", r.seq.fail_index); o.kd("events", r.events); o.kd("nocat", r.nocat);
    o.kd("libos_print", r.libos_print); o.kd("other_events", r.other_events); o.kh("last_other_fn", r.last_other_fn);
    o.kd("waits", g_rm->waits); o.kd("static_len", r.static_len); o.kb("static_ok", r.static_ok);
    o.k("static_head"); o.raw("\""); for (uint32_t i = 0; i < 32; ++i) { const char* hx = "0123456789abcdef";
        char b[3] = {hx[r.static_head[i] >> 4], hx[r.static_head[i] & 15], 0}; o.raw(b); } o.raw("\"");
    o.kd("sysmem_kib", g_rm->objs.dma_bytes >> 10); o.kh("libos", g_rm->objs.libos.bus); o.kh("meta", g_rm->objs.meta.bus);
    o.kh("shm", g_rm->objs.shm.bus); o.raw("}");
    if (r.si.ok) StaticJson(o, r.si);
    o.kh("bar1_block", g_bus.rd32(c.reg_bar1_block)); o.kh("bar2_block", g_bus.rd32(c.reg_bar2_block));
    o.kb("keep_display", keepDisplay); o.kd("lock_held_us", heldUs); o.kb("pre_reset_hook", g_quiesceHooked);
    if (lock) { o.kb("bar1_mapped", mapped); Bar1Json(o, g_bar1); }
    o.kh("mbox0_now", g_bus.rd32(c.gsp_falcon + kFMbox0)); o.kh("riscv_cpuctl_now", g_bus.rd32(c.gsp_riscv + kRiscvCpuctl));
    if (r.diag_valid) Diag(o, r.diag);
    o.kd("trace_records", g_bus.logN); o.kd("trace_dropped", g_bus.dropped);
    FrontOut(o, f);
    KPrintf("nv-gsp: P4 %s at %s: booter mbox0 %x, WPR2 %08x/%08x, INIT_DONE %d at %lu us, seq %s, static %u B\n",
            BootStatusName(r.status), r.stage, r.booter.mbox0, r.booter.wpr2_lo, r.booter.wpr2_hi, r.init_done ? 1 : 0,
            (unsigned long)r.t_init_done_us, SeqStatusName(r.seq.status), r.static_len);
    o.send();
}

// `static [off]`: the parsed reply and 1536 raw bytes from `off` (decimal).
void StaticVerb(uint32_t off) {
    Out o; o.raw("{\"nv_gsp\":\"static\"");
    if (!g_staticValid || off >= kStaticInfoBytes) { o.ks("error", "no static info this boot (run p4) or offset past 0x678"); o.send(); return; }
    o.kd("offset", off); o.kd("bytes", kStaticInfoBytes);
    const uint32_t n = kStaticInfoBytes - off < 1536 ? kStaticInfoBytes - off : 1536;
    o.k("hex"); o.raw("\"");
    for (uint32_t i = 0; i < n; ++i) { const char* hx = "0123456789abcdef"; char c2[3] = {hx[g_staticRaw[off + i] >> 4], hx[g_staticRaw[off + i] & 15], 0}; o.raw(c2); }
    o.raw("\"");
    o.send();
    Out p; p.raw("{\"nv_gsp\":\"static_parsed\""); StaticJson(p, g_static); p.send();
}
// `bar1 map|unmap|status` (mode 1/2/0).
void Bar1Verb(int mode, uint8_t shift) {
    Out o; o.raw("{\"nv_gsp\":\"bar1\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    if (mode == 1) {
        if (g_bar1Mapped) { o.ks("refused", "already mapped"); }
        else { NvAuxAcquire(lock); (void)Bar1MapLocked(shift); NvAuxRelease(lock); }
    } else if (mode == 2) {
        if (__atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE) || g_staticBar1Reservation)
            o.ks("refused", "BAR1 is owned by renderD130 for this boot");
        else if (!g_bar1Mapped) o.ks("refused", "not mapped");
        else { NvAuxAcquire(lock); const bool ok = UnmapBar1Identity(g_bus, *c, g_bar1); NvAuxRelease(lock);
               g_bar1Mapped = false; o.kb("unmapped", ok); }
    }
    o.kb("mapped", g_bar1Mapped); o.kh("bar1_block", g_bus.rd32(c->reg_bar1_block)); o.kh("bar2_block", g_bus.rd32(c->reg_bar2_block));
    Bar1Json(o, g_bar1);
    if (__atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE) && g_dynamicBar1) {
        o.k("aperture"); o.raw("{");
        o.kd("faults", __atomic_load_n(&g_apertureStats.faults, __ATOMIC_RELAXED));
        o.kd("hits", __atomic_load_n(&g_apertureStats.hits, __ATOMIC_RELAXED));
        o.kd("retargets", __atomic_load_n(&g_apertureStats.retargets, __ATOMIC_RELAXED));
        o.kd("revocations", __atomic_load_n(&g_apertureStats.revocations, __ATOMIC_RELAXED));
        o.kd("busy", __atomic_load_n(&g_apertureStats.busy, __ATOMIC_RELAXED));
        o.kd("quarantined", __atomic_load_n(&g_apertureStats.quarantined, __ATOMIC_RELAXED));
        o.raw("}");
    }
    o.send();
}

// ------------------------------------------------------------------ P5 (M2)
bool g_p5Done = false;
uint64_t g_m3Scratch = 0;
M3Buf g_m3Staging[2];
CePresent g_cePresentState;   // `ce-present on`: the kept CE channel
CePresent g_ceCaptureState;   // separate GP FIFO, semaphore and VAS for static-pool readback
constexpr uint32_t kCeCaptureClient = m2h::kClient + 1, kCeCaptureChid = 5;
constexpr uint64_t kCeCaptureArena = 2ull << 20;
const char* Find(const char* h, const char* n) {
    for (; *h; ++h) { uint32_t i = 0; while (n[i] && h[i] == n[i]) ++i; if (!n[i]) return h; }
    return nullptr;
}
struct PraminIo {   // VramIo over the BAR0 window (nv_gsp_bar1.h Pramin)
    Pramin<Bar0Bus>& p;
    uint32_t rd32(uint64_t a) { return p.rd32(a); }
    void wr32(uint64_t a, uint32_t v) { p.wr32(a, v); }
};
// M3 buffers: contiguous, 2 MiB aligned (one PTE per 2 MiB), never freed (once per boot).
bool M3Sys(uint64_t bytes, M3Buf* b) {
    const uint64_t pages = (bytes + 0x1fffff) / 4096 + 512;
    const PhysicalAddress p = PmmAllocPagesBelow(pages,1ull<<39,MemTag::Device,KernelPid);
    if (!p) return false;
    const uint64_t a = (p.raw() + 0x1fffff) & ~0x1fffffull;
    if (a + bytes > (1ull << 39)) return false;
    b->bus = a; b->cpu = reinterpret_cast<uint8_t*>(PhysToVirt(PhysicalAddress(a)).raw());
    b->bytes = (bytes + 0x1fffff) & ~0x1fffffull;
    return true;
}
void RateJson(Out& o, const char* k, const M3Rate& r) {
    o.k(k); o.raw("{"); o.kd("bytes", r.bytes); o.kd("best_us", r.best_us); o.kd("avg_us", r.n ? r.sum_us / r.n : 0);
    o.kd("n", r.n); o.kd("mb_per_s", r.mbps()); o.raw("}");
}
void P5(uint32_t chid, bool dev, bool m3 = false) {
    Out o; o.raw("{\"nv_gsp\":\"p5\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    if (g_p5Done) { o.ks("refused", "already ran this boot (done, or objects left behind)"); o.send(); return; }
    if (g_cePresentState.k.kept) { o.ks("refused", "ce-present holds the M2 handles (ce-present off first)"); o.send(); return; }
    M3Plan pl; M3Result m3r;
    if (m3) {
        const uint64_t surf = uint64_t(pl.width) * pl.bpp * pl.height;
        // Pin both surfaces for the boot because a timed-out CE can still
        // have them mapped. Retry before submit reuses the same buffers.
        const auto irq = IrqSpinLockAcquire(&g_heapLock);
        const bool reserved = g_vramLayoutReady && surf <= kM3SurfaceBytes &&
            (g_m3Scratch || g_heap.AllocHigh(2 * kM3SurfaceBytes, kArenaAlignment, &g_m3Scratch));
        IrqSpinLockRelease(&g_heapLock, irq);
        if (!reserved) { o.ks("refused", "no M3 VRAM"); o.send(); return; }
        for (auto& buf : g_m3Staging) {
            if (!buf.cpu && !M3Sys(surf, &buf)) { o.ks("refused", "no M3 sysmem"); o.send(); return; }
        }
        pl.s = g_m3Staging[0]; pl.r = g_m3Staging[1];
        pl.v1 = g_m3Scratch; pl.v2 = pl.v1 + kM3SurfaceBytes;
    }
    M2Inputs in;
    in.si = g_static;
    in.vram_lo = kP5Arena.lo; in.vram_hi = kP5Arena.hi;
    in.chid = chid; in.parent_device = dev;
    auto sys = [](M2Sys* m) { DmaRegion d; if (!RmAlloc(0x1000, &d)) return false; m->cpu = d.cpu; m->bus = d.bus; m->bytes = d.bytes; return true; };
    if (!sys(&in.gpfifo) || !sys(&in.push) || !sys(&in.sem)) { o.ks("refused", "no sysmem"); o.send(); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);                       // PRAMIN is shared with nv-disp
    Pramin<Bar0Bus> pr(g_bus, *c);
    PraminIo vio{pr};
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    auto mthd = [](uint32_t bytes, M2Sys* m) { DmaRegion d; if (!RmAlloc(bytes, &d)) return false;
        m->cpu = d.cpu; m->bus = d.bus; m->bytes = d.bytes; return true; };
    const uint64_t fenceEnd = NowUs() + 2000000;
    auto fence = [&] { FlushRange(in.sem.cpu, 64); g_bus.udelay(5); return NowUs() < fenceEnd; };
    struct SubmitSync { M2Inputs& in; void operator()() {
        FlushRange(in.gpfifo.cpu, 0x1000); FlushRange(in.push.cpu, 0x1000); FlushRange(in.sem.cpu, 0x1000); } } ss{in};
    auto flush = [](uint8_t* p, uint64_t n) { FlushRange(p, uint32_t(n)); };
    M3Extra<decltype(flush)> ex{pl, m3r, flush};
    KPrintf("nv-gsp: P5 (M2 objects, NOP + semaphore%s) starting\n", m3 ? ", M3 copy engine" : "");
    const M2Result m = m3 ? RunM2(g_bus, *c, vio, in, g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, mthd, fence, ss, ex)
                          : RunM2(g_bus, *c, vio, in, g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, mthd, fence, ss);
    pr.Restore();
    NvAuxRelease(lock);
    // a clean failure (everything freed, no doorbell rung) may be retried with other options
    g_p5Done = m.ok() || m.freed != m.allocated || m.token;
    o.kd("chid", chid); o.kb("parent_device", dev); o.kb("latched", g_p5Done);
    o.ks("stage", m.stage); o.ks("status", m.status); o.kh("rm_status", m.rm_status); o.kh("rpc_result", m.rpc_result);
    o.kd("q", uint32_t(m.q)); o.kh("ce_engine", m.ce_engine); o.kd("runlist", m.runlist); o.kd("devinfo_entries", m.devinfo_entries);
    o.kh("mthdbuf_size", m.mthdbuf_size); o.kh("inst", m.inst); o.kh("userd", m.userd); o.kh("pd3", m.pd3);
    o.kd("pt_pages", m.pt_pages); o.kd("ptes", m.ptes); o.kh("token", m.token); o.kh("token_rm", m.token_rm);
    o.kb("token_ctrl_ok", m.token_ctrl_ok); o.kb("schedule_on_tsg", m.schedule_on_tsg);
    o.kd("allocated", m.allocated); o.kd("freed", m.freed);
    o.kb("fence_ok", m.fence_ok); o.kh("sem_value", m.sem_value); o.kd("fence_us", m.fence_us); o.kd("gp_get", m.gp_get);
    o.k("events"); o.raw("{"); o.kd("total", m.ev.total); o.kd("rc", m.ev.rc); o.kd("mmu_fault", m.ev.mmu_fault);
    o.kd("os_error", m.ev.os_error); o.kd("post_event", m.ev.post_event); o.kd("nocat", m.ev.nocat); o.kd("other", m.ev.other);
    o.kh("last_other_fn", m.ev.last_other_fn);
    o.k("last_rc"); o.raw("\""); for (uint32_t i = 0; i < 32; ++i) { const char* hx = "0123456789abcdef";
        char b[3] = {hx[m.ev.last_rc[i] >> 4], hx[m.ev.last_rc[i] & 15], 0}; o.raw(b); } o.raw("\"");
    o.raw("}");
    if (m3) {
        o.k("m3"); o.raw("{"); o.ks("status", m3r.status); o.ks("step", m3r.step); o.kb("object", m3r.object);
        o.kh("rm_status", m3r.rm_status); o.kd("ptes", m3r.ptes); o.kh("s_bus", pl.s.bus); o.kh("r_bus", pl.r.bus);
        o.kh("v1", pl.v1); o.kh("v2", pl.v2); o.kd("width", pl.width); o.kd("height", pl.height);
        RateJson(o, "sysmem_to_vram", m3r.s2v); RateJson(o, "vram_to_sysmem", m3r.v2s); RateJson(o, "vram_to_vram", m3r.v2v);
        RateJson(o, "vram_rect", m3r.rect); RateJson(o, "present_rect", m3r.present);
        o.kb("verify_full", m3r.verify_full); o.kb("verify_rect", m3r.verify_rect);
        if (m3r.mismatch_at != ~0ull) { o.kh("mismatch_at", m3r.mismatch_at); o.kh("got", m3r.mismatch_got); o.kh("want", m3r.mismatch_want); }
        o.kd("events_rc", m3r.events_rc); o.kd("events_mmu", m3r.events_mmu); o.raw("}");
    }
    o.kh("mbox0_now", g_bus.rd32(c->gsp_falcon + kFMbox0)); o.kh("riscv_cpuctl_now", g_bus.rd32(c->gsp_riscv + kRiscvCpuctl));
    KPrintf("nv-gsp: P5 %s at %s (rm 0x%x): fence %d value %x in %lu us, ce %x runlist %u token %x\n", m.status, m.stage,
            m.rm_status, m.fence_ok ? 1 : 0, m.sem_value, (unsigned long)m.fence_us, m.ce_engine, m.runlist, m.token);
    o.send();
}

// ------------------------------------------------------------------ CE present (head 0)
// `ce-present on`: a kept TURING_DMA_COPY_A channel (RunM2 + CeExtra; its own VRAM arena at
// 4 GiB + 128 MiB), then nv-disp's head-0 presents kick copies through g_ceOps (CeKickHook/CeWaitHook). `off` and every
// RM fini (verb or pre-reset) clear the hook under the nv-aux lock first, then free the objects.
uint32_t g_ceOnUs = 0; const char* g_ceOnStatus = "never"; const ChipOps* g_ceChip = nullptr;
struct CeHookSync {
    CePresent& channel;
    void operator()() {
        FlushRange(channel.in.gpfifo.cpu, 0x1000);
        FlushRange(channel.in.push.cpu, 0x1000);
    }
};
// Kernel VA -> physical. The direct map (2 MiB pages, where nv-disp's contiguous shadow
// lives) is linear; VMALLOC pages go through the page tables.
uint64_t CeV2P(uintptr_t a) {
    if (a >= DIRECT_MAP_BASE && a < VMALLOC_BASE) return VirtToPhys(VirtualAddress(a)).raw();
    const PhysicalAddress p = VmmVirtToPhys(KernelPageTable, VirtualAddress(a));
    return p ? p.raw() : 0;
}
int CeKickChannel(CePresent& channel, const NvCeJob& job, uint64_t* bytes, uint32_t* ticket) {
    const ChipOps* c = g_ceChip;
    if (!c || !g_rmRunning) return 0;
    Pramin<Bar0Bus> pr(g_bus, *c);
    PraminIo vio{pr};
    CeHookSync sync{channel};
    const bool rec = g_bus.rec; g_bus.rec = false;
    const int r = CePresentKick(g_bus, *c, vio, channel, job, CeV2P, sync, bytes, ticket);
    g_bus.rec = rec;
    pr.Restore();
    return r;
}
int CeKickHook(const NvCeJob& job, uint64_t* bytes, uint32_t* ticket) {   // nv-aux lock held
    if (job.readback_phys) return 0;
    const int r = CeKickChannel(g_cePresentState, job, bytes, ticket);
    if (r < 0) { g_cePresentState.active = false; g_ceActiveFlag = false; KPrintf("nv-gsp: CE present kick failed (%s)\n", g_cePresentState.last_error); }
    return r;
}
int CeWaitHook(uint32_t ticket, uint32_t budget_us) {   // nv-aux lock held
    if (!g_rmRunning) return -1;
    const int r = CePresentWait(g_bus, g_cePresentState, ticket, budget_us, [] { __asm__ volatile("pause"); });
    if (r < 0) {
        g_cePresentState.active = false; g_ceActiveFlag = false;
        const CeTimeout& t = g_cePresentState.last_timeout;
        KPrintf("nv-gsp: CE present wait failed (%s) at %lu ms: kick age %lu us, poll gap %lu us, spin %lu us, "
                "sem 0x%x want 0x%x, %u polls, job %lu B\n", g_cePresentState.last_error, (unsigned long)(t.at_us / 1000),
                (unsigned long)t.kick_age_us, (unsigned long)t.poll_gap_us, (unsigned long)t.spin_us, t.sem, t.want, t.polls,
                (unsigned long)t.job_bytes);
        StallWatchTrigger("ce timeout");
    }
    return r;
}
const NvCeOps g_ceOps{CeKickHook, CeWaitHook};
int CeCaptureKickHook(const NvCeJob& job, uint64_t* bytes, uint32_t* ticket) {
    if (!job.readback_phys) return 0;
    return CeKickChannel(g_ceCaptureState, job, bytes, ticket);
}
int CeCaptureWaitHook(uint32_t ticket, uint32_t budget_us) {
    if (!g_rmRunning) return -1;
    const int r = CePresentWait(g_bus, g_ceCaptureState, ticket, budget_us, [] { __asm__ volatile("pause"); });
    if (r < 0) g_ceCaptureState.active = false;
    return r;
}
const NvCeOps g_ceCaptureOps{CeCaptureKickHook, CeCaptureWaitHook};

static_assert(kCeVramMaxBytes == nvbar1::kGlassExtraLimit, "the CE window must reach the extra Glass slots");
// `nv-glass-extra-scanout` (static BAR1): the extra Glass slots live in [kApertureBytes,
// kGlassExtraLimit), so the CE VRAM window has to reach that far before the VA bind.
uint64_t CeVramWindowBytes() {
#if defined(BROOK_NV_DISPLAY)
    if (features::Matches(NvidiaFlag("nv-glass-extra-scanout"), "on") && VmmNvStaticBar1Prepared(g_bar1Phys))
        return kCeVramMaxBytes;
#endif
    return kCeVramBytes;
}
M2Result CeStartChannel(CePresent& cp, const ChipOps& chip, uint64_t lo, uint64_t hi,
                        uint32_t client, uint32_t chid) {
    cp.in = M2Inputs{};
    cp.in.keep = &cp.k; cp.in.si = g_static; cp.in.client = client; cp.in.chid = chid;
    cp.in.vram_lo = lo; cp.in.vram_hi = hi;
    auto dma = [](uint32_t bytes, M2Sys* page) {
        DmaRegion region;
        if (!RmAlloc(bytes, &region)) return false;
        *page = {region.cpu, region.bus, region.bytes};
        return true;
    };
    if (!dma(0x1000, &cp.in.gpfifo) || !dma(0x1000, &cp.in.push) || !dma(0x1000, &cp.in.sem)) {
        M2Result failure;
        failure.status = "no sysmem";
        return failure;
    }
    Pramin<Bar0Bus> pr(g_bus, chip);
    PraminIo vio{pr};
    RmWait wait;
    g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, chip, g_rmSync};
    const uint64_t fenceEnd = NowUs() + 2000000;
    auto fence = [&] { FlushRange(cp.in.sem.cpu, 64); g_bus.udelay(5); return NowUs() < fenceEnd; };
    CeHookSync sync{cp};
    CeExtra extra;
    extra.vram_bytes = CeVramWindowBytes();
    const M2Result result = RunM2(g_bus, chip, vio, cp.in, g_rm->ch, g_rm->rx, g_rm->rxcap,
                                 wait, bell, dma, fence, sync, extra);
    pr.Restore();
    cp.active = result.ok() && cp.k.kept;
    cp.vram_mapped = cp.active ? extra.vram_bytes : kCeVramBytes;
    cp.broken = !cp.active;
    return result;
}

// Clear the hook (nv-aux lock: no present is mid-submission afterwards), then free the objects
// while RM runs. wait_lock=false (pre-reset): try the lock for 100 ms.
bool CePresentStop(bool wait_lock, uint32_t* freed) {
    *freed = 0;
    if (!g_cePresentState.k.kept && !g_ceCaptureState.k.kept && !g_cePresentState.active) return true;
    NvAuxLock* lock = NvAuxSharedLock();
    bool held = false;
    if (wait_lock) { NvAuxAcquire(lock); held = true; }
    else { const uint64_t end = NowUs() + 100000; while (!(held = NvAuxTryAcquire(lock)) && NowUs() < end) __asm__ volatile("pause"); }
    if (!held) return false;
#if defined(BROOK_NV_DISPLAY)
    NvDispSetCeStopPendingLocked(true);
    const uint64_t drain = NowUs() + kCeBudgetUs + 10000;
    while (!NvDispDrainCePresentLocked()) {
        if (NowUs() >= drain) {
            NvDispSetCeStopPendingLocked(false);
            NvAuxRelease(lock);
            return false;
        }
        NvAuxRelease(lock);
        const uint64_t check = NowUs() + 10;
        while (NowUs() < check) __asm__ volatile("pause" ::: "memory");
        NvAuxAcquire(lock);
    }
    NvDispSetCeReadback(nullptr);
#endif
    NvDispSetCePresent(nullptr);
#if defined(BROOK_NV_DISPLAY)
    NvDispSetCeStopPendingLocked(false);
#endif
    g_ceCaptureState.active = false;
    if (g_ceCaptureState.inflight) g_ceCaptureState.broken = true;
    g_cePresentState.active = false; g_ceActiveFlag = false;
    NvAuxRelease(lock);
    if ((g_cePresentState.k.kept || g_ceCaptureState.k.kept) && g_rmRunning && g_rm) {
        RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
        const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
        GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
        alignas(8) static uint8_t scratch[kRmApiBuf];
        RmApi<RmWait, GspDoorbell<Bar0Bus, RmSync>> api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
        const uint32_t captureObjects = g_ceCaptureState.k.nlive;
        *freed = M2FreeKept(g_ceCaptureState.k, api);
        if (*freed != captureObjects) g_ceCaptureState.broken = true;
        *freed += M2FreeKept(g_cePresentState.k, api);
    }
    g_cePresentState.k.kept = false;
    return held;
}
void CeStatsJson(Out& o) {
    const CePresent& cp = g_cePresentState; const CeStats& st = cp.st;
    o.kb("active", cp.active); o.kb("kept", cp.k.kept); o.kb("broken", cp.broken); o.ks("last_error", cp.last_error);
    o.ks("on_status", g_ceOnStatus); o.kd("on_us", g_ceOnUs);
    o.ks("autostart", g_autostart.status); o.kd("autostart_p4_us", g_autostart.p4_us); o.kd("autostart_ce_us", g_autostart.ce_us);
    o.kd("frames", st.frames); o.kd("rects", st.rects); o.kd("bytes", st.bytes); o.kd("submits", st.submits);
    o.kd("avg_us", st.submits ? st.us_sum / st.submits : 0); o.kd("max_us", st.us_max);
    o.kd("remaps", st.remaps); o.kd("remap_us_max", st.remap_us_max); o.kd("map_pages", st.map_pages);
    { const CeTimeout& t = cp.last_timeout;
      o.k("last_timeout"); o.raw("{"); o.kd("at_ms", t.at_us / 1000); o.kd("kick_age_us", t.kick_age_us); o.kd("poll_gap_us", t.poll_gap_us);
      o.kd("spin_us", t.spin_us); o.kh("sem", t.sem); o.kh("want", t.want); o.kd("polls", t.polls); o.kd("job_bytes", t.job_bytes); o.raw("}"); }
    o.kd("refused", st.refused); o.kd("timeouts", st.timeouts); o.kd("slot", cp.slot); o.kb("big_pages", cp.big);
    o.kb("capture_active", g_ceCaptureState.active && !g_ceCaptureState.broken);
    o.kd("capture_timeouts", g_ceCaptureState.st.timeouts);
    o.kd("wait_us_sum", st.wait_us_sum); o.kd("waits_blocked", st.waits_blocked); o.kd("inflight", cp.inflight);
    o.kh("bb_lo", cp.bb_lo); o.kh("bb_hi", cp.bb_hi); o.kd("pt_pages", cp.k.pt_pages); o.kd("ptes", cp.k.ptes);
    o.kh("arena_next", cp.k.arena.next);
}
void CePresentVerb(int mode) {   // 1 on, 2 off, 0 status
    Out o; o.raw("{\"nv_gsp\":\"ce_present\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (mode == 1) {
        if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
        if (!g_bar1Mapped) { o.ks("refused", "BAR1 is not identity-mapped (p4 keep-display)"); o.send(); return; }
        if (!g_vramLayoutReady) { o.ks("refused", "no validated CE VRAM arena"); o.send(); return; }
        if (g_cePresentState.k.kept || g_cePresentState.broken) { o.ks("refused", "already on, or failed this boot"); o.send(); return; }
        CePresent& cp = g_cePresentState;
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        const uint64_t t0 = NowUs();
#if defined(BROOK_NV_DISPLAY)
        const bool separateCapture = VmmNvStaticBar1Prepared(g_bar1Phys);
#else
        const bool separateCapture = false;
#endif
        const uint64_t presentEnd = g_vramLayout.ce.hi - (separateCapture ? kCeCaptureArena : 0);
        const M2Result m = CeStartChannel(cp, *c, g_vramLayout.ce.lo, presentEnd, m2h::kClient, kM2Chid);
        g_ceOnUs = uint32_t(NowUs() - t0);
        g_ceOnStatus = m.status;
        if (m.ok() && cp.k.kept) {
            // touch every BAR0 page the hook uses, so it never adds a Bar0Bus slot at present time
            (void)g_bus.rd32(c->reg_fb_flush); (void)g_bus.rd32(c->reg_mmu_inval_trigger);
            (void)g_bus.rd32(c->reg_mmu_inval_pdb_lo); (void)g_bus.rd32(c->usermode);
            g_ceChip = c; cp.active = true; g_ceActiveFlag = true; NvDispSetCePresent(&g_ceOps);
        }
#if defined(BROOK_NV_DISPLAY)
        if (cp.active && separateCapture && !g_ceCaptureState.broken) {
            g_ceCaptureState = CePresent{};
            const M2Result capture = CeStartChannel(g_ceCaptureState, *c, presentEnd, g_vramLayout.ce.hi,
                                                    kCeCaptureClient, kCeCaptureChid);
            if (g_ceCaptureState.active) NvDispSetCeReadback(&g_ceCaptureOps);
            KPrintf("nv-gsp: isolated BAR1 capture CE %s at %s (chid %u)\n",
                    capture.status, capture.stage, kCeCaptureChid);
        }
#endif
        NvAuxRelease(lock);
        o.ks("stage", m.stage); o.ks("status", m.status); o.kh("rm_status", m.rm_status); o.kh("ce_engine", m.ce_engine);
        o.kd("runlist", m.runlist); o.kh("token", m.token); o.kd("allocated", m.allocated); o.kd("freed", m.freed);
        o.kb("fence_ok", m.fence_ok); o.kd("events_rc", m.ev.rc); o.kd("events_mmu", m.ev.mmu_fault);
        KPrintf("nv-gsp: CE present on: %s at %s (%u us)\n", m.status, m.stage, g_ceOnUs);
    } else if (mode == 2) {
        uint32_t freed = 0;
        const bool held = CePresentStop(true, &freed);
        o.kb("lock_held", held); o.kd("freed", freed);
    }
    CeStatsJson(o);
    o.send();
}

// LOGINIT/LOGINTR/LOGRM: the put pointer and 1536 raw bytes at `off`
// (libos-encoded records; decode host-side against the ELF's log sections).
void Log(const char* which, uint32_t off) {
    Out o; o.raw("{\"nv_gsp\":\"log\"");
    const int id = !strcmp(which, "init") ? kLogInit : !strcmp(which, "intr") ? kLogIntr : !strcmp(which, "rm") ? kLogRm : -1;
    if (id < 0 || !g_rm || !g_rm->objs.log[id].cpu || off >= kLogBytes) { o.ks("error", "Expected init|intr|rm <offset> after p4"); o.send(); return; }
    const DmaRegion& b = g_rm->objs.log[id];
    FlushRange(b.cpu, kLogBytes);
    uint64_t put; memcpy(&put, b.cpu, 8);
    o.ks("buffer", which); o.kd("put", put); o.kd("offset", off);
    const uint32_t n = kLogBytes - off < 1536 ? kLogBytes - off : 1536;
    o.k("hex"); o.raw("\"");
    for (uint32_t i = 0; i < n; ++i) { const char* hx = "0123456789abcdef"; char c2[3] = {hx[b.cpu[off + i] >> 4], hx[b.cpu[off + i] & 15], 0}; o.raw(c2); }
    o.raw("\"");
    o.send();
}

// One JSON line per record, in the M0 raw-log schema (scripts/nv_gsp_trace_diff.py
// --brook); repeated identical reads carry "count".
void Trace(uint32_t from) {
    for (uint32_t i = from; i < g_bus.logN && i < from + 400; ++i) {
        const auto& a = g_bus.log[i];
        Out o; o.raw("{\"op\":\""); char op[2] = {a.op, 0}; o.raw(op); o.raw("\",\"off\":"); o.dec(a.off);
        o.raw(",\"val\":"); o.dec(a.val); o.raw(",\"phase\":"); o.str(a.phase); o.raw(",\"step\":"); o.str(a.step);
        if (a.count > 1) { o.raw(",\"count\":"); o.dec(a.count); }
        o.send();
    }
    Out o; o.raw("{\"nv_gsp\":\"trace\""); o.kd("records", g_bus.logN); o.kd("from", from);
    o.kd("dropped", g_bus.dropped); o.send();
}

}  // namespace

// Busy permille of the busiest non-Glass channel since the previous call, for the desktop load
// word (Glass rain). Only while the nv-drm statistics are on; Glass's own channels are left out
// so the effect cannot feed itself. Compositor thread only (static state).
bool NvGpuLoadPermille(uint64_t nowMs, uint32_t& permille) {
    static nvgpustats::Snapshot snap;   // too large for the stack
    static uint64_t prevWindow = 0, prevActive[nvgpustats::kMaxChans] = {}, prevAt = 0;
    static bool primed = false;
    if (!nvgpustats::g_stats.Enabled()) { primed = false; return false; }
    nvgpustats::g_stats.Sample(&snap);
    if (!snap.enabled) { primed = false; return false; }
    const bool ok = primed && snap.window_us > prevWindow && nowMs - prevAt < 5000;
    const uint64_t window = ok ? snap.window_us - prevWindow : 0;
    uint64_t busiest = 0;
    for (uint32_t i = 0; i < nvgpustats::kMaxChans; ++i) {
        const auto& c = snap.chan[i];
        const uint64_t active = c.active_us >= prevActive[i] ? c.active_us - prevActive[i] : 0;
        if (ok && c.live && !c.glass && active > busiest) busiest = active;
        prevActive[i] = c.active_us;
    }
    prevWindow = snap.window_us; prevAt = nowMs; primed = true;
    if (!ok) return false;
    permille = static_cast<uint32_t>(nvgpustats::Permille(busiest, window));
    return true;
}

namespace {
void AutostartRun(bool display, bool dispRm = false);
void AutostartHeadlessThread(void*) {
    SchedulerSleepMs(10000);   // root filesystem, USB system and network first
    AutostartRun(false);
}
void AutostartDispRmThread(void*) { AutostartRun(false, true); }
}  // namespace
#if defined(BROOK_NV_DISPLAY)
void NvGspPrepareStaticBar1(const BootProtocol* boot) {
    const auto config = Bar1BootOptions();
    if (config.pool && !config.strict && !config.aperture &&
        !NvDispRmRequested() && !PathExists("/etc/nv-gsp-no-ce-present"))
        VmmPrepareNvStaticBar1(boot);
}
#endif
void NvGspAutostart() { AutostartRun(true); }
// Headless boot (no GOP, BootTimingHeadless): GSP-RM still boots, with a plain p4 (no heads to
// keep) and no CE present; the GPU works without displays and RM's power management still
// applies. Runs on its own thread so it never delays the boot.
void NvGspAutostartHeadless() {
    Process* t = KernelThreadCreate("nv_gsp_auto", AutostartHeadlessThread, nullptr, 3);
    if (t) SchedulerAddProcess(t); else KPrintf("nv-gsp: headless autostart thread failed\n");
}
void NvGspAutostartDispRm() {
    Process* t = KernelThreadCreate("nv_gsp_auto", AutostartDispRmThread, nullptr, 3);
    if (t) SchedulerAddProcess(t); else KPrintf("nv-gsp: RM display autostart thread failed\n");
}
namespace {
// ---- RM async events outside RPCs (26 Nov): every 500 ms, when no verb runs and the nv-aux
// lock is free, drain the message queue and log each event with its tick. RC (exceptType =
// Xid), MMU fault and OS error records are decoded; LIBOS prints are only counted. With
// /etc/nv-gsp-pstate-poll, GET_CURRENT_PSTATE every 5 s on RM's internal subdevice, logged on
// change (off by default until it is shown safe on its own).
void TelemetryStart(bool forced);   // the 1 Hz telemetry sampler (below, with `perf status`)
struct NoWait { bool operator()() { return false; } };
// Events captured under the nv-aux lock (RPC waits and the drainer), logged by the drainer later.
constexpr uint32_t kEvPend = 16, kEvPendBytes = 1536;   // NOCAT records are 1244 B
alignas(8) uint8_t g_evPend[kEvPend][kEvPendBytes];
uint32_t g_evPendLen[kEvPend], g_evPendN = 0;
NvdRcLifetimes::Ticket g_evPendRc[kEvPend];
constexpr uint32_t kDpDisplayObject = 0x00730000;
constexpr uint32_t kDpHpdObject = 0x007e0000, kDpIrqObject = 0x007e0001;
bool g_dispObjectAllocated = false;   // NVC570 (NvGspDispControlLocked)
bool g_dpDisplayAllocated = false, g_dpHpdSubscribed = false, g_dpIrqSubscribed = false;
uint32_t g_dpEventMask = 0, g_dpPlugMask = 0;
// nv-disp's once-a-second work (`nv-disp underflow watch on`): called by the drainer below with
// the nv-aux lock and g_busy held, so it may issue RM controls (NvGspDispControlLocked).
void (*volatile g_secondHook)() = nullptr;

void RuntimeEvent(const uint8_t* m, uint32_t len) {   // nv-aux lock held
    const uint32_t fn = Get32(m + offsetof(rm570::rpc_message_header_v, function));
    if (fn == rm570::NV_VGPU_MSG_EVENT_POST_EVENT && len >= kRpcHdr) {
        uint32_t plug = 0;
        g_dpEventMask |= nvdisp::DpRmEventMask(m + kRpcHdr, len - kRpcHdr, g_static.h_internal_client,
                                            g_dpHpdSubscribed ? kDpHpdObject : 0,
                                            g_dpIrqSubscribed ? kDpIrqObject : 0, &plug);
        g_dpPlugMask |= plug;
    }
    if (fn == rm570::NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER && g_rm && len > kRpcHdr) {
        // GSP-RM asks the CPU to run a register sequence (nouveau r535_gsp_msg_run_cpu_sequencer)
        const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
        if (c) {
            SeqBus<Bar0Bus> sb{g_bus, GspCoreOps<Bar0Bus>{g_bus, *c, g_rm->objs.libos.bus, g_rm->objs.app_version}};
            const SeqResult r = RunSequencer(sb, m + kRpcHdr, len - kRpcHdr);
            ++g_seqRuns; if (r.status != SeqStatus::Ok) ++g_seqFails;
        }
    }
    if (fn == rm570::NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT) { ++g_liveEv.libos; return; }
    if (g_evPendN >= kEvPend) { ++g_evPendLost; return; }
    const uint32_t keep = len < kEvPendBytes ? len : kEvPendBytes;
    __builtin_memcpy(g_evPend[g_evPendN], m, keep);
    g_evPendLen[g_evPendN] = keep;
    g_evPendRc[g_evPendN] = fn == rm570::NV_VGPU_MSG_EVENT_RC_TRIGGERED && keep >= kRpcHdr
        ? NvdObserveRmRc(m + kRpcHdr, keep - kRpcHdr) : NvdRcLifetimes::Ticket{};
    ++g_evPendN;
}
void FaultShadowDrain();
void LogEvent(const uint8_t* m, uint32_t len, NvdRcLifetimes::Ticket ticket) {
    namespace rm = rm570;
    const uint32_t fn = Get32(m + offsetof(rm::rpc_message_header_v, function));
    const uint8_t* p = m + kRpcHdr;
    const uint32_t n = len > kRpcHdr ? len - kRpcHdr : 0;
    auto u32 = [&](uint32_t off) { return off + 4 <= n ? Get32(p + off) : 0u; };
    const unsigned long ms = (unsigned long)(NowUs() / 1000);
    ++g_liveEv.total; g_liveEv.last_ms = ms;
    switch (fn) {
        case rm::NV_VGPU_MSG_EVENT_RC_TRIGGERED:
            ++g_liveEv.rc;
            KPrintf("nv-gsp: RM event at %lu ms: RC Xid %u engine %u chid %u level %u scope %u fault %x:%08x type %u\n", ms,
                    u32(16), u32(0), u32(4), u32(12), u32(20), u32(32), u32(28), u32(36));
            // The observed chid may have been destroyed and reused since
            // RuntimeEvent. Do not mark a newer lifetime.
            if (!g_renderRc.Apply(ticket)) {
                KPrintf("nv-gsp: RC retirement skipped engine=%u chid=%u reason=%s\n",
                        u32(0), u32(4), ticket.generation ? "stale" : "unmatched");
            }
            StallWatchTrigger("rm rc");
            break;
        case rm::NV_VGPU_MSG_EVENT_MMU_FAULT_QUEUED: ++g_liveEv.mmu; KPrintf("nv-gsp: RM event at %lu ms: MMU fault queued\n", ms); FaultShadowDrain(); break;
        case rm::NV_VGPU_MSG_EVENT_OS_ERROR_LOG: {
            ++g_liveEv.os_error;
            char text[97]; uint32_t i = 0;
            for (; i < 96 && 12 + i < n && p[12 + i]; ++i) text[i] = (p[12 + i] >= 32 && p[12 + i] < 127) ? char(p[12 + i]) : '.';
            // (the string is 256 bytes; the first 96 are logged)
            text[i] = 0;
            KPrintf("nv-gsp: RM event at %lu ms: OS error Xid %u runlist %u chid %u: %s\n", ms, u32(0), u32(4), u32(8), text);
            break;
        }
        case rm::NV_VGPU_MSG_EVENT_UCODE_LIBOS_PRINT: ++g_liveEv.libos; break;
        case rm::NV_VGPU_MSG_EVENT_GSP_POST_NOCAT_RECORD: {
            // NV2080CtrlNocatJournalInsertRecord (ctrl2080nvd.h): flags@0, timestamp@8, recType@16,
            // bugcheck@20, source[65]@24, subsystem@92, errorCode@96, faultingEngine[65]@104,
            // tdrReason@172, diagBufferLen@176, diagBuffer[1024]@180
            ++g_liveEv.other;
            auto str = [&](uint32_t off, char* out, uint32_t cap) {
                uint32_t i = 0;
                for (; i + 1 < cap && off + i < n && p[off + i]; ++i) out[i] = (p[off + i] >= 32 && p[off + i] < 127) ? char(p[off + i]) : '.';
                out[i] = 0; };
            char src[66], eng[66];
            str(24, src, sizeof(src)); str(104, eng, sizeof(eng));
            const uint32_t rec = n > 16 ? p[16] : 0, diag = u32(176);
            KPrintf("nv-gsp: RM event at %lu ms: NOCAT type %u bugcheck %x source \"%s\" subsystem %u error %x:%08x engine \"%s\" tdr %u diag %u B\n",
                    ms, rec, u32(20), src, u32(92), u32(100), u32(96), eng, u32(172), diag);
            for (uint32_t o = 0; o < 128 && o < diag && 180 + o + 16 <= n; o += 16)
                KPrintf("nv-gsp:   diag+%02x %08x %08x %08x %08x\n", o, u32(180 + o), u32(184 + o), u32(188 + o), u32(192 + o));
            {   // keep the last 8 records whole for `nv-gsp nocat N` (diag is a protobuf register dump)
                const uint32_t slot = g_nocatN++ % kNocatKeep, keep = n < kNocatBytes ? n : kNocatBytes;
                __builtin_memcpy(g_nocat[slot], p, keep); g_nocatLen[slot] = keep;
            }
            break;
        }
        default: ++g_liveEv.other; KPrintf("nv-gsp: RM event at %lu ms: function 0x%x (%u bytes)\n", ms, fn, len); break;
    }
}
void EventThread(void*) {
    uint32_t ticks = 0;
    alignas(8) static uint8_t buf[kMaxRpcBytes];
    constexpr uint32_t kPend = 16, kPendBytes = 1536;   // NOCAT records are 1244 B; RC/OS error are small
    alignas(8) static uint8_t pend[kPend][kPendBytes];
    static uint32_t pend_len[kPend];
    static NvdRcLifetimes::Ticket pend_rc[kPend];
    uint32_t npend = 0;
    for (;;) {
        SchedulerSleepMs(500);
        ++ticks;
        if (!g_rmRunning || !g_rm || !g_rm->ch || g_finiDone) continue;
        if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) continue;   // a verb is talking to RM
        NvAuxLock* lock = NvAuxSharedLock();
        if (!NvAuxTryAcquire(lock)) { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); continue; }
        if (g_rmRunning) {
            // A/B (/etc/nv-gsp-swgen0-ack): ack the GSP falcon's SWGEN0 "message queued" interrupt
            // each drain, as nouveau's r535_gsp_intr does (IRQSTAT 0x110008, IRQSCLR 0x110004).
            if (g_swgen0Ack && (g_bus.rd32(0x110008) & 0x40)) { g_bus.wr32(0x110004, 0x40); ++g_swgen0Acks; }
            FlushRange(g_rm->objs.q.msgq(), kQueueBytes);
            NoWait nw;
            // copy events out under the lock (bounded), log them after releasing it: serial
            // KPrintf of long records under the spinlock stalled the system ~1 s (26 Nov)
            for (int i = 0; i < 16 && g_rm->ch->MsgPending(); ++i) {
                uint32_t len = 0;
                if (g_rm->ch->Recv(buf, sizeof(buf), &len, 0, nw) != QStatus::Ok) break;
                RuntimeEvent(buf, len);
                FlushRange(g_rm->objs.q.msgq(), kQueueBytes);
            }
            npend = g_evPendN < kPend ? g_evPendN : kPend;
            for (uint32_t i = 0; i < npend; ++i) {
                __builtin_memcpy(pend[i], g_evPend[i], g_evPendLen[i]);
                pend_len[i] = g_evPendLen[i];
                pend_rc[i] = g_evPendRc[i];
            }
            g_evPendN = 0;
            ++g_liveEv.drains;
            if (ticks % 10 == 0 && g_staticValid && PathExists("/etc/nv-gsp-pstate-poll")) {
                const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
                RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
                GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
                alignas(8) static uint8_t scratch[kRmApiBuf];
                LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
                uint32_t ps = 0;
                ++g_liveEv.pstate_polls;
                if (api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20802068u, &ps, sizeof(ps))) {
                    if (ps != g_liveEv.pstate) {
                        KPrintf("nv-gsp: pstate mask 0x%x -> 0x%x at %lu ms\n", g_liveEv.pstate, ps, (unsigned long)(NowUs() / 1000));
                        g_liveEv.pstate = ps; ++g_liveEv.pstate_changes;
                    }
                } else ++g_liveEv.pstate_errors;
                g_liveEv.total += api.ev.total; g_liveEv.rc += api.ev.rc; g_liveEv.mmu += api.ev.mmu_fault;
            }
            if (ticks % 2 == 0 && g_staticValid)
                if (void (*hook)() = __atomic_load_n(&g_secondHook, __ATOMIC_ACQUIRE)) hook();
        }
        NvAuxRelease(lock);
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < npend; ++i) LogEvent(pend[i], pend_len[i], pend_rc[i]);
        npend = 0;
        const uint32_t claimed = __atomic_load_n(&g_slowReadN, __ATOMIC_RELAXED);
        for (const uint32_t n = claimed < kSlowReads ? claimed : kSlowReads; g_slowReadLogged < n; ++g_slowReadLogged) {
            const SlowRead& sr = g_slowRead[g_slowReadLogged];
            if (!__atomic_load_n(&sr.ready, __ATOMIC_ACQUIRE)) break;
            KPrintf("nv-gsp: slow BAR0 read 0x%x took %u us at %lu ms (%s)\n", sr.off, sr.us,
                    (unsigned long)sr.at_ms, sr.operation ? sr.operation : "unlabelled");
        }
    }
}
void EventThreadStart() {
    static bool started = false;
    if (started) return;
    started = true;
    Process* t = KernelThreadCreate("nv_gsp_ev", EventThread, nullptr, 2);
    if (t) SchedulerAddProcess(t); else KPrintf("nv-gsp: event thread failed\n");
}
}  // namespace

namespace {
void PerfHoldBoot();
bool g_imageGpuStats;
// dispRm (/etc/nv-disp-rm boot): no direct heads (display stays false for the fence and CE
// present), but P4 runs keep-display so BAR1 is identity-mapped and the GOP software path keeps
// reaching VRAM. The compositor's scanout lock is held across P4 instead of the presenter's
// nv-aux deferral: no CPU write reaches BAR1 while RM switches it to virtual mode.
void AutostartRun(bool display, bool dispRm) {
    if (!MarkerSet("/etc/nv-gsp")) { g_autostart.status = "no /etc/nv-gsp"; return; }
    // 27 Nov display A/B split: nv-disp keeps driving the heads, but GSP-RM boots as if headless
    // (plain p4: no keep-display, no BAR1 identity map, no CE present, no head-0 fence).
    if (display && PathExists("/etc/nv-gsp-headless-p4")) { KPrintf("nv-gsp: autostart headless p4 with nv-disp running (/etc/nv-gsp-headless-p4)\n"); display = false; }
    if (PathExists("/etc/nv-gsp-no-autostart")) { g_autostart.status = "opted out"; KPrintf("nv-gsp: autostart off (/etc/nv-gsp-no-autostart)\n"); return; }
    if (display || dispRm) SchedulerSleepMs(3000);   // let the desktop settle after the head bring-up
    bool got = false;
    for (int i = 0; i < 100 && !(got = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)); ++i) SchedulerSleepMs(100);
    if (!got) { g_autostart.status = "busy (a verb held the GPU)"; return; }
    g_autostart.start_ms = NowUs() / 1000;
    g_outQuiet = true;
    uint64_t t0 = NowUs();
    // Fence head-0 flips across the RM bring-up and CE present on (26 Nov: window 0 was re-armed
    // with a foreign ISO ctxdma 0xfb000000 while flips ran, and head 0 died with an exception).
    const NvHead0Arm before = display ? NvDispHead0Fence(true, "p4 start") : NvHead0Arm{};
    if (dispRm) CompositorLockScanoutForDisplayChange();
    P4(display || dispRm);   // keep-display only when heads are lit (or the firmware's are kept)
    if (dispRm) CompositorUnlockScanoutForDisplayChange();
    g_autostart.p4_us = NowUs() - t0;
    if (dispRm) {
        g_autostart.status = !g_rmRunning ? "p4 failed (no RM)" : g_bar1Mapped ? "rm (RM display boot, BAR1 identity)"
                                                                               : "rm (RM display boot), BAR1 NOT mapped";
        if (g_rmRunning && g_bar1Mapped) BootFeatureApplied("nv-disp-rm");
        if (g_rmRunning && !g_bar1Mapped)
            KPrintf("nv-gsp: RM display boot without the BAR1 identity map: GOP framebuffer writes no longer reach VRAM\n");
    } else if (!display) g_autostart.status = g_rmRunning ? "rm (headless)" : "p4 failed (no RM)";
    else if (g_rmRunning && g_bar1Mapped && PathExists("/etc/nv-gsp-no-ce-present")) {
        g_autostart.status = "rm up, CE present off (/etc/nv-gsp-no-ce-present)";   // 27 Nov display A/B split
    } else if (g_rmRunning && g_bar1Mapped) {
        t0 = NowUs(); CePresentVerb(1); g_autostart.ce_us = NowUs() - t0;
        g_autostart.status = g_cePresentState.active ? "rm + ce present" : "rm up, ce present failed (CPU copies)";
    } else g_autostart.status = g_rmRunning ? "rm up, BAR1 not mapped (no CE)" : "p4 failed (no RM)";
    if (display) {
        const NvHead0Arm after = NvDispHead0Fence(false, "rm + ce up");
        if (before.live && (after.iso != before.iso || after.offset != before.offset || !after.live))
            KPrintf("nv-gsp: head 0 window ARM changed across the RM bring-up: iso %x -> %x, offset %x -> %x, live %d -> %d\n",
                    before.iso, after.iso, before.offset, after.offset, before.live ? 1 : 0, after.live ? 1 : 0);
    }
    if (g_rmRunning && g_vramLayoutReady) {
        PerfHoldBoot();   // on (display mode) unless /etc/nv-perf-hold-off
        constexpr char statsFlag[] = "nv-drm-gpu-stats";
        const auto stats = BootFeatureRuntimeInitial(statsFlag, features::Platform::Nvidia);
        g_imageGpuStats = MarkerSet("/etc/nv-drm-gpu-stats");
        const bool enabled = stats.data ? features::Matches(stats, "on") : g_imageGpuStats;
        nvgpustats::g_stats.SetHooks(&g_gpuStatsHooks);
        if (stats.data || enabled) NvdSetGpuStats(enabled);
        if (stats.data && nvgpustats::g_stats.Enabled() == enabled) BootFeatureApplied(statsFlag);
        if (stats.data || enabled)
            KPrintf("nv-drm: GPU statistics %s (%s); read with `nv-gsp gpu stats`\n",
                    enabled ? "on" : "off", stats.data ? "features" : "/etc/nv-drm-gpu-stats");
    }
    g_outQuiet = false;
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    if (g_rmRunning) {
        g_rmEventHook = RuntimeEvent;
        EventThreadStart();
        TelemetryStart(false);   // opt out: /etc/nv-gsp-no-telemetry
    }
    if (g_rmRunning && g_vramLayoutReady) {
        // M5.1: publish the device for renderD130 (Mesa NVK). Classes: what nouveau lists for a
        // TU104 channel (3D, compute, copy, 2D, inline-to-memory). GPC/TPC: RTX 2080 (6 / 46);
        // TODO read them from RM (GR info) once a safe control is chosen.
        nvdrm::DeviceInfo d;
        const uint32_t boot0 = g_bus.rd32(0);
        d.chipset = uint16_t((boot0 >> 20) & 0x1ff); d.revision = uint8_t(boot0 & 0xff); d.pci_device = platform::Tu104Device;
        d.vram_bytes = g_static.fb_length;
        // GR geometry from RM, as nouveau r570 does (GPU_GET_FERMI_GPC_INFO / _TPC_INFO on the internal
        // subdevice): GRAPH_UNITS = gpcs | tpcs << 8. 27 Nov: we hard-coded 46 "TPCs"; the RTX 2080 has
        // 46 SMs = 23 TPCs, and NVK sizes SLM and per-TPC state from this.
        {
            uint32_t gpcs = 0, tpcs = 0; bool ok = false;
            const ChipOps* cc = ChipForBoot0(g_bus.rd32(0));
            bool busy = false;
            for (int i = 0; i < 50 && !(busy = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)); ++i) SchedulerSleepMs(10);
            if (cc && g_staticValid && busy) {
                NvAuxLock* lk = NvAuxSharedLock(); NvAuxAcquire(lk);
                RmWait wait; g_rm->wait_deadline_us = NowUs() + 2000000;
                GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *cc, g_rmSync};
                alignas(8) static uint8_t scratch[kRmApiBuf];
                LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
                uint32_t gm = 0;
                ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20800137u, &gm, sizeof(gm));
                for (uint32_t g = 0; ok && g < 32; ++g) if (gm & (1u << g)) {
                    struct { uint32_t gpcId, tpcMask; } t = {g, 0};
                    ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20800138u, &t, sizeof(t));
                    tpcs += __builtin_popcount(t.tpcMask); ++gpcs;
                }
                // Compression admission input (any outcome is fine: off unless it passes).
                auto& in = g_nvdCompressionIn;
                in.rm = {};
                in.rm_ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice,
                                       nvgsp::rm570::NV2080_CTRL_CMD_INTERNAL_MEMSYS_GET_STATIC_CONFIG,
                                       &in.rm, sizeof(in.rm));
                (void)g_bus.Map(kRegL2FlushDirty);   // map now, under the nv-aux lock: Bar0Bus::Map is not locked
                NvAuxRelease(lk);
                if (in.rm_ok)
                    KPrintf("nv-gsp: memsys static config: comptag 1:1 %u 1:4 %u raw %u, compbit backing %s, "
                            "post-L2 compression %s, compr page %u (shift %u), L2 %lu KiB, LTC %u x %u LTS\n",
                            in.rm.bOneToOneComptagLineAllocation, in.rm.bUseOneToFourComptagLineAllocation,
                            in.rm.bUseRawModeComptaglineAllocation, in.rm.bDisableCompbitBacking ? "off" : "on",
                            in.rm.bDisablePostL2Compression ? "off" : "on", in.rm.comprPageSize, in.rm.comprPageShift,
                            (unsigned long)(in.rm.l2CacheSize >> 10), in.rm.ltcCount, in.rm.ltsPerLtcCount);
                else KPrintf("nv-gsp: memsys static config query failed (rm 0x%x)\n", api.status);
                if (ok) KPrintf("nv-drm: GR units from RM: gpc mask %x, %u GPC, %u TPC\n", gm, gpcs, tpcs);
                ZcullQuery(api, d);
            }
            if (busy) __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
            if (!ok || !gpcs || !tpcs) { gpcs = 6; tpcs = 23; KPrintf("nv-drm: GR units query failed; using RTX 2080 defaults 6 GPC / 23 TPC\n"); }
            g_nvdZcull = !MarkerSet("/etc/nv-drm-no-zcull");
            constexpr char ctxswFlag[] = "nv-drm-zcull-ctxsw";
            const auto requestedCtxsw = NvidiaFlag(ctxswFlag);
            g_nvdZcullCtxswImage = MarkerSet("/etc/nv-drm-zcull-ctxsw");
            const bool ctxswEnabled = !BootFeaturesStatus().safe &&
                features::ResolveBootSwitch(requestedCtxsw, g_nvdZcullCtxswImage);
            __atomic_store_n(&g_nvdZcullCtxsw, ctxswEnabled, __ATOMIC_RELEASE);
            d.zcull_enabled = &g_nvdZcull;
            if (d.has_zcull)
                KPrintf("nv-drm: zcull %s: align %ux%u px, %u aliquots of %u px^2 (%u B), %u subregions, ctxsw %u B\n",
                        g_nvdZcull ? "on" : "off (/etc/nv-drm-no-zcull)", d.zcull.width_align_pixels,
                        d.zcull.height_align_pixels, d.zcull.aliquot_total, d.zcull.pixel_squares_by_aliquots,
                        d.zcull.zcull_region_byte_multiplier, d.zcull.subregion_count, d.zcull.ctxsw_size);
            d.gpc_count = uint8_t(gpcs); d.tpc_count = uint16_t(tpcs);
        }
        const uint32_t cls[] = {0xc597, 0xc5c0, 0xc5b5, 0x902d, 0xa140};
        for (uint32_t i = 0; i < 5; ++i) d.classes[i] = cls[i];
        d.nclasses = 5;
        const char chip[] = "TU104", name[] = "NVIDIA GeForce RTX 2080";
        __builtin_memcpy(d.chip, chip, sizeof(chip)); __builtin_memcpy(d.name, name, sizeof(name));
        const auto bar1 = Bar1BootOptions();
        d.bar1_pool_programs = bar1.programs;
        const bool staticPool = bar1.pool;
        const bool legacyBar = bar1.strict;
        const bool aperture = bar1.aperture;
        const bool staticEligible = staticPool && display && !dispRm && !legacyBar && !aperture;
        d.legacy_mappable_gart = !legacyBar;
        if (staticEligible || legacyBar) {
            // Exclude concurrent debug verbs while qualifying the live BAR.
            bool locked = false;
            for (int i = 0; i < 50 && !(locked = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)); ++i)
                SchedulerSleepMs(10);
            if (locked) {
                d.bar1_bytes = EnableVisibleBar1(staticEligible, aperture);
                __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
            }
        }
        d.fixed_bar_gart_overflow = staticEligible && d.bar1_bytes == nvbar1::kStaticBytes;
        if (d.fixed_bar_gart_overflow) {
            d.legacy_mappable_gart = false;
            BootFeatureApplied("nv-drm-bar1-programs");
            BootFeatureApplied("nv-drm-bar1-max-bo-kib");
        }
        const auto mode = NvidiaFlag("nv-drm-bar1-mode");
        if ((features::Matches(mode, "legacy") && !d.bar1_bytes) ||
            (features::Matches(mode, "strict") && d.bar1_bytes && !g_dynamicBar1) ||
            (features::Matches(mode, "pool") && d.fixed_bar_gart_overflow) ||
            (features::Matches(mode, "aperture") && g_dynamicBar1))
            BootFeatureApplied("nv-drm-bar1-mode");
        if (staticPool && !d.fixed_bar_gart_overflow) {
            d.bar1_pool_programs = {};
            KPrintf("nv-drm: /etc/nv-drm-bar1-pool not admitted (%s)\n",
                    staticEligible ? "aperture qualification failed" : "conflicting display or BAR1 mode");
        }
        KPrintf("nv-drm: BAR1 host-visible %lu MiB, VRAM|MAPPABLE policy %s\n",
                (unsigned long)(d.bar1_bytes >> 20),
                d.legacy_mappable_gart ? "legacy GART compatibility" :
                d.fixed_bar_gart_overflow ? "fixed VRAM, GART overflow if requested" : "strict VRAM");
        if (d.fixed_bar_gart_overflow && d.bar1_pool_programs.max_bo_kib)
            KPrintf("nv-drm: BAR1 pool maximum BO %u KiB\n", d.bar1_pool_programs.max_bo_kib);
        // Turing uses a fixed 64 KiB LPT geometry even in the 2 MiB mode.
        if (const auto* ops = ChipForBoot0(boot0);
            ops && VmPages<M2PtMem<PraminIo>>::Supported(*ops->gmmu)) {
            const auto pages = NvidiaFlag("nv-drm-pages");
            if (pages.data) {
                g_nvdPageShift = features::Matches(pages, "2m") ? 21 : features::Matches(pages, "64k") ? 16 : 12;
                g_nvdPageExperiment = true;
                BootFeatureApplied("nv-drm-pages");
            } else if (MarkerSet("/etc/nv-drm-pages-2m")) { g_nvdPageShift = 21; g_nvdPageExperiment = true; }
            else if (MarkerSet("/etc/nv-drm-pages-64k")) { g_nvdPageShift = 16; g_nvdPageExperiment = true; }
            else g_nvdPageExperiment = MarkerSet("/etc/nv-drm-pages-4k");
        }
        d.vm_max_page_shift = g_nvdPageShift;
        d.tu102_page_experiment = g_nvdPageExperiment;
        {   // Compression needs the large-page bindings and RM's 1:1 comptag policy.
            const auto compression = NvidiaFlag("nv-drm-compression");
            auto& in = g_nvdCompressionIn;
            in.requested = compression.data ? features::Matches(compression, "on") : MarkerSet("/etc/nv-drm-compression");
            in.chipset = d.chipset;
            in.page_experiment = g_nvdPageExperiment;
            in.max_page_shift = g_nvdPageShift;
            const char* refusal = nvgsp::CompressionRefusal(in);
            g_nvdCompression = d.compression = !refusal;
            g_nvdCompressionWhy = refusal ? refusal : "admitted";
            if (compression.data && (g_nvdCompression || !in.requested)) BootFeatureApplied("nv-drm-compression");
            if (in.requested)
                KPrintf("nv-drm: compression %s%s%s\n", g_nvdCompression ? "on (TU10x 1:1 comptag lines, kinds 0x08-0x0e on 64 KiB/2 MiB VRAM leaves)" : "off: ",
                        g_nvdCompression ? "" : refusal, compression.data ? "" : " (/etc/nv-drm-compression)");
        }
        const auto tiling = NvidiaFlag("nv-drm-tiled-bo");
        d.tiled_bos = tiling.data ? features::Matches(tiling, {"on", 2}) : MarkerSet("/etc/nv-drm-tiled-bo");
        // The DRI3 flag alone no longer turns tiling on: only an admitted DRI3 profile does.
        d.tiled_bos_admitted = !tiling.data && BootFeatureXwaylandDri3Requested() ?
            ShellXwaylandDri3Admission() : nullptr;
        if (tiling.data) BootFeatureApplied("nv-drm-tiled-bo");
        if (d.tiled_bos) KPrintf("nv-drm: tiled BOs reported (HAS_VMA_TILEMODE): NVK exposes DRM format modifiers\n");
        else if (d.tiled_bos_admitted) KPrintf("nv-drm: tiled BOs follow Xwayland DRI3 admission\n");
        constexpr char priority[] = "nv-glass-priority";
        // Live since T34: the saved value (or the marker) is only the initial policy.
        const auto requestedPriority = BootFeatureRuntimeInitial(priority, features::Platform::Nvidia);
        g_nvGlassImagePriority = MarkerSet("/etc/nv-glass-priority");
        g_nvGlassPriority = features::ResolveBootSwitch(requestedPriority, g_nvGlassImagePriority);
        // NVK's ordinary VRAM heap excludes the separate BAR-backed type.
        const auto irq = IrqSpinLockAcquire(&g_heapLock);
        g_userVramBytes = g_heap.Total() - kCeArenaBytes - kGrArenaBytes -
                          (g_dynamicBar1 ? kApertureHeapBytes : 0) - g_staticBar1Reservation - g_glassExtraReservation;
        d.vram_user = g_userVramBytes;
        const auto largest = g_heap.LargestFree();
        IrqSpinLockRelease(&g_heapLock, irq);
        KPrintf("nv-drm: VRAM heap %lu MiB general / %lu MiB BAR, largest ordinary extent %lu MiB\n",
                (unsigned long)(d.vram_user >> 20), (unsigned long)(d.bar1_bytes >> 20),
                (unsigned long)(largest >> 20));
        const auto gartL2 = NvidiaFlag("nv-drm-gart-l2cache");
        const bool tu104 = d.chipset == 0x164;
        g_nvdGartL2Cache = d.gart_l2_cache = tu104 && (!gartL2.data || features::Matches(gartL2, "on"));
        if (tu104) BootFeatureApplied("nv-drm-gart-l2cache");
        if (d.gart_l2_cache) KPrintf("nv-drm: GART L2 caching enabled with EXEC cache maintenance\n");
        NvDrmPublish(d, &g_nvdBackend);
        // Admission records the installed boot policy. Actual per-channel RM
        // acceptance is separately reported by the ctxsw status verb.
        if (NvDrmNodeEnabled()) {
            const auto requested = NvidiaFlag("nv-drm-zcull-ctxsw");
            zcull::Layout layout;
            if (features::Matches(requested, "off") ||
                (features::Matches(requested, "on") && g_nvdZcullCtxsw && g_nvdZcull && d.has_zcull &&
                 zcull::Plan(d.zcull.ctxsw_size, d.zcull.ctxsw_align, 0, zcull::kMaxBytes, layout)))
                BootFeatureApplied("nv-drm-zcull-ctxsw");
        }
        if (requestedPriority.data && NvDrmNodeEnabled()) BootFeatureApplied(priority);
#if defined(BROOK_NV_DISPLAY)
        if (NvDrmNodeEnabled() && NvDispGlassBootProvisioned() && !NvDispGlassBootEnabled())
            BootFeatureApplied("nv-glass");
        // Light present (nv_glass_light.h): RAM policy, the saved value is the initial state;
        // unset it is on (20 Dec, T37 evidence), except on a safe boot.
        constexpr char light[] = "nv-glass-light-present";
        const auto requestedLight = BootFeatureRuntimeInitial(light, features::Platform::Nvidia);
        const bool lightOn = requestedLight.data ? features::Matches(requestedLight, "on") : !BootFeaturesStatus().safe;
        DesktopPresentLightSet(lightOn);
        if (requestedLight.data && NvDrmNodeEnabled()) BootFeatureApplied(light);
#endif
    }
    KPrintf("nv-gsp: autostart %s (p4 %lu us, ce %lu us)\n", g_autostart.status, (unsigned long)g_autostart.p4_us,
            (unsigned long)g_autostart.ce_us);
    if (display) {   // a delayed re-arm (RM work after INIT_DONE) shows up here
        const NvHead0Arm a0 = NvDispHead0Arm();
        SchedulerSleepMs(2000);
        const NvHead0Arm a1 = NvDispHead0Arm();
        KPrintf("nv-gsp: head 0 check +2 s: live %d, iso %x -> %x (flips move the offset)\n", a1.live ? 1 : 0, a0.iso, a1.iso);
    }
}
}  // namespace

namespace {
// ------------------------------------------------------------------ M4: GR
// `gr golden` (once per boot, after p4): context-buffer info, the golden context (TURING_A on
// an RM-managed-VAS channel), the TU10x scrubber. VRAM from the reserved GR arena.
GrState g_gr; GrResult g_grLast; bool g_grTried = false;
uint32_t GrStopLive(bool terminal, bool* refused) {
    if (refused) *refused = false;
    if (!g_gr.up || !g_rmRunning || !g_rm) return 0;
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    if (!g_zcullCtxOwners.MayReset(terminal)) {
        if (refused) *refused = true;
        NvAuxRelease(lock);
        return 0;
    }
    Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    GrResult r;
    const uint32_t f = GrStop(g_bus, *c, vio, api, g_gr, r);
    pr.Restore();
    NvAuxRelease(lock);
    return f;
}
void GrJson(Out& o, const GrResult& r) {
    o.ks("stage", r.stage); o.ks("status", r.status); o.kh("rm_status", r.rm_status); o.kh("rpc_result", r.rpc_result);
    o.kd("q", uint32_t(r.q)); o.kb("golden_ok", r.golden_ok); o.kb("scrubber_ok", r.scrubber_ok);
    o.kd("golden_entries", r.golden_entries); o.kd("scrubber_entries", r.scrubber_entries);
    o.kd("allocated", r.allocated); o.kd("freed", r.freed); o.kh("vram_used", r.vram_used);
    o.kd("events_total", r.ev.total); o.kd("events_rc", r.ev.rc); o.kd("events_mmu", r.ev.mmu_fault);
    o.kh("last_other_fn", r.ev.last_other_fn);
    o.k("bufs"); o.raw("[");
    for (uint32_t i = 0; i < r.bufs.n; ++i) {
        const GrBuf& b = r.bufs.b[i];
        if (i) o.raw(",");
        o.raw("{"); o.kd("id", b.id); o.kh("size", b.size); o.kd("page", b.page); o.kd("align", b.align);
        o.kb("global", b.global); o.kb("init", b.init); o.kb("ro", b.ro); o.kh("vram", b.vram); o.raw("}");
    }
    o.raw("]");
    o.k("raw_sizes"); o.raw("[");
    for (uint32_t i = 0; i < rm570::gr::kEngineIdCount; ++i) { if (i) o.raw(","); o.dec(r.bufs.raw_sizes[i]); }
    o.raw("]");
}
// `perf status|boost|clear`: RM perf controls on the scrubber scope's subdevice (needs `gr golden`).
// status = GET_CURRENT_PSTATE only. boost is accepted by RM but did not leave P8 on 26 Nov.
// boost = NV2080_CTRL_CMD_PERF_BOOST's GSP half (INTERNAL_PERF_BOOST_SET_2X), BOOST_TO_MAX for
// 60 s: RM's own DVFS policy within the board's stock limits; it expires by itself, `perf clear` ends it.
// `nv-gsp fault dump`: TU102 MMU fault state (nouveau tu102 fault regs): both fault buffers'
// LO/HI/GET/PUT/SIZE (0xb83000 + 0x20*i), the info-fault latch (0xb83080-0xb83094), and the
// newest non-replayable entries when that buffer is in VRAM (gv100 entry layout, 32 B).
// Read-only; PRAMIN under the nv-aux lock.
void FaultDump() {
    Out o; o.raw("{\"nv_gsp\":\"fault\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c) { o.ks("refused", "no GPU"); o.send(); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    uint32_t b[2][5];
    for (int i = 0; i < 2; ++i) for (int k = 0; k < 5; ++k) b[i][k] = g_bus.rd32(0xb83000 + 0x20 * i + 4 * k);
    uint32_t info[6]; for (int k = 0; k < 6; ++k) info[k] = g_bus.rd32(0xb83080 + 4 * k);
    struct E { uint32_t w[8]; } ent[8]; uint32_t ne = 0;
    {   // buffer 1 = non-replayable: LO bits 1:0 aperture (0 VRAM), PUT/GET in entries
        const uint64_t base = (uint64_t(b[1][1]) << 32) | (b[1][0] & ~0xfffu);
        const uint32_t size = b[1][4] & 0xfffff, put = b[1][3] & 0xfffff;
        if ((b[1][0] & 3) == 0 && base && size) {
            Pramin<Bar0Bus> pr(g_bus, *c);
            for (uint32_t k = 0; k < 8 && k < size; ++k) {
                const uint32_t idx = (put + size - 1 - k) % size;
                for (int w = 0; w < 8; ++w) ent[ne].w[w] = pr.rd32(base + uint64_t(idx) * 32 + 4 * w);
                ++ne;
            }
            pr.Restore();
        }
    }
    NvAuxRelease(lock);
    for (int i = 0; i < 2; ++i) {
        o.k(i ? "nonreplay" : "replay"); o.raw("{"); o.kh("lo", b[i][0]); o.kh("hi", b[i][1]); o.kh("get", b[i][2]);
        o.kh("put", b[i][3]); o.kh("size", b[i][4]); o.raw("}");
    }
    o.k("info"); o.raw("{"); o.kh("addr_lo", info[0]); o.kh("addr_hi", info[1]); o.kh("info0", info[2]); o.kh("inst_hi", info[3]);
    o.kh("info1", info[4]); o.kh("valid", info[5]); o.raw("}");
    o.k("entries"); o.raw("[");
    for (uint32_t k = 0; k < ne; ++k) {
        const uint32_t* w = ent[k].w;
        if (k) o.raw(",");
        o.raw("{"); o.kh("inst", (uint64_t(w[1]) << 32) | w[0]); o.kh("addr", (uint64_t(w[3]) << 32) | w[2]);
        o.kh("engine", w[6] & 0xff); o.kh("valid", w[7] >> 31); o.kh("gpc", (w[7] >> 24) & 0x1f); o.kh("hub", (w[7] >> 20) & 1);
        o.kh("access", (w[7] >> 16) & 0xf); o.kh("client", (w[7] >> 8) & 0x7f); o.kh("reason", w[7] & 0x1f); o.raw("}");
    }
    o.raw("]"); o.send();
}
// Client shadow non-replayable fault buffer (27 Nov, NVK Xid 44 decode), as CPU-RM's
// kgmmuClientShadowFaultBufferRegister: GMMU_GET_STATIC_INFO sizes, a Queue page (capacity @0,
// msgSize @24, getIdx @64, putIdx @128; containers/queue.h) and the packet pages, registered with
// INTERNAL_GMMU_REGISTER_CLIENT_SHADOW_FAULT_BUFFER. GSP-RM then copies each non-replayable fault
// (NVC369_BUF_ENTRY, 32 B) into it and posts MMU_FAULT_QUEUED; LogEvent decodes new entries.
uint8_t* g_fsQueue = nullptr; uint8_t* g_fsBuf = nullptr; uint32_t g_fsCap = 0;
inline uint64_t FsGet64(const uint8_t* p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
inline void FsPut64(uint8_t* p, uint64_t v) { __builtin_memcpy(p, &v, 8); }
void FaultShadowOn() {
    Out o; o.raw("{\"nv_gsp\":\"fault shadow\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM not running"); o.send(); return; }
    if (g_fsQueue) { o.ks("status", "already on"); o.send(); return; }
    struct Sizes { uint32_t rsize, rmeta, nsize, nmeta; } sz = {};
    struct Reg { uint64_t queuePhys; uint32_t size, metaSize; uint64_t pte[3000]; uint32_t type, pad; uint64_t sharedPhys; };
    static Reg reg; __builtin_memset(&reg, 0, sizeof(reg));
    static_assert(sizeof(Reg) == 24032, "REGISTER_CLIENT_SHADOW_FAULT_BUFFER_PARAMS");
    NvAuxLock* lock = NvAuxSharedLock(); NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[32768];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch); api.bufcap = sizeof(scratch);
    const char* st = "ok";
    bool ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20800a59u, &sz, sizeof(sz));
    if (!ok) st = "GMMU_GET_STATIC_INFO";
    DmaRegion q{}, b{};
    const uint32_t pages = ((sz.nsize + 4095) / 4096) + ((sz.nmeta + 4095) / 4096);
    if (ok && (!sz.nsize || pages > 3000)) { ok = false; st = "bad sizes"; }
    if (ok && (!RmAlloc(4096, &q) || !RmAlloc(pages * 4096, &b))) { ok = false; st = "sysmem"; }
    if (ok) {
        g_fsCap = sz.nsize / 32;
        FsPut64(q.cpu + 0, g_fsCap); FsPut64(q.cpu + 24, 32); FsPut64(q.cpu + 64, 0); FsPut64(q.cpu + 128, 0);
        FlushRange(q.cpu, 4096); FlushRange(b.cpu, pages * 4096);
        reg.queuePhys = q.bus; reg.size = sz.nsize; reg.metaSize = sz.nmeta; reg.type = 0;   // NON_REPLAYABLE
        for (uint32_t i = 0; i < pages; ++i) reg.pte[i] = b.bus + uint64_t(i) * 4096;
        ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20800a9du, &reg, sizeof(reg));
        if (!ok) st = "REGISTER_CLIENT_SHADOW_FAULT_BUFFER";
    }
    const uint32_t rm = api.status, qs = uint32_t(api.q);
    NvAuxRelease(lock);
    if (ok) { g_fsQueue = q.cpu; g_fsBuf = b.cpu; }
    o.ks("status", st); o.kh("rm_status", rm); o.kd("queue", qs); o.kd("nr_size", sz.nsize); o.kd("nr_meta", sz.nmeta);
    o.kd("capacity", g_fsCap); o.kh("queue_phys", q.bus); o.kh("buf_phys", b.bus); o.send();
    KPrintf("nv-gsp: client shadow fault buffer: %s (rm 0x%x), %u entries\n", st, rm, g_fsCap);
}
void FaultShadowDrain() {   // drainer context; sysmem only
    if (!g_fsQueue) return;
    FlushRange(g_fsQueue, 192);
    uint64_t get = FsGet64(g_fsQueue + 64); const uint64_t put = FsGet64(g_fsQueue + 128);
    {   // raw view (first decode of this buffer layout): queue words and any non-empty slot among the first 16
        KPrintf("nv-gsp: shadow queue cap %lx msg %lx get %lx put %lx [8] %lx [16] %lx\n", (unsigned long)FsGet64(g_fsQueue),
                (unsigned long)FsGet64(g_fsQueue + 24), (unsigned long)get, (unsigned long)put,
                (unsigned long)FsGet64(g_fsQueue + 8), (unsigned long)FsGet64(g_fsQueue + 16));
        FlushRange(g_fsBuf, 16 * 32);
        for (uint32_t k = 0; k < 16; ++k) {
            const uint8_t* e = g_fsBuf + k * 32; uint32_t any = 0; for (int w = 0; w < 8; ++w) any |= Get32(e + 4 * w);
            if (any) KPrintf("nv-gsp: shadow slot %u: %08x %08x %08x %08x %08x %08x %08x %08x\n", k, Get32(e), Get32(e + 4), Get32(e + 8),
                             Get32(e + 12), Get32(e + 16), Get32(e + 20), Get32(e + 24), Get32(e + 28));
        }
    }
    for (uint32_t n = 0; get != put && n < 16; ++n) {
        const uint8_t* e = g_fsBuf + (get % g_fsCap) * 32;
        FlushRange(e, 32);
        const uint32_t w0 = Get32(e), w1 = Get32(e + 4), w2 = Get32(e + 8), w3 = Get32(e + 12), w6 = Get32(e + 24), w7 = Get32(e + 28);
        KPrintf("nv-gsp: MMU FAULT va %08x%08x inst %08x%08x (ap %u) engine 0x%x fault_type 0x%x client 0x%x access 0x%x "
                "mmu_client_type %u gpc %u replayable %u valid %u\n",
                w3, w2 & ~0xfffu, w1, w0 & ~0xfffu, (w0 >> 8) & 3, w6 & 0x1ff, w7 & 0x1f, (w7 >> 8) & 0x7f, (w7 >> 16) & 0xf,
                (w7 >> 20) & 1, (w7 >> 24) & 0x1f, (w7 >> 7) & 1, w7 >> 31);
        ++get;
    }
    FsPut64(g_fsQueue + 64, get); FlushRange(g_fsQueue + 64, 8);
}
// NV2080_CTRL_CMD_BUS_GET_INFO_V2 (0x20801823): {u32 busInfoListSize; {u32 index, data}[52]} (420 B).
// Indices: 7 PCIE_GPU_LINK_CTRL_STATUS (speed 19:16, 1/2/3 = 2.5/5/8 GT/s; width 25:20),
// 3 PCIE_GPU_LINK_CAPS, 0x2d PCIE_GEN_INFO.
struct PerfBusInfo { uint32_t v[3] = {~0u, ~0u, ~0u}; };
template <class Api> bool PerfBusInfoRead(Api& api, uint32_t hc, uint32_t hs, PerfBusInfo& out) {
    struct { uint32_t n; struct { uint32_t index, data; } e[52]; } b;
    static_assert(sizeof(b) == 420, "BUS_GET_INFO_V2_PARAMS");
    __builtin_memset(&b, 0, sizeof(b));
    b.n = 3; b.e[0].index = 7; b.e[1].index = 3; b.e[2].index = 0x2d;
    if (!api.Control(hc, hs, 0x20801823u, &b, sizeof(b))) return false;
    for (int i = 0; i < 3; ++i) out.v[i] = b.e[i].data;
    return true;
}
// `perf watch <ms> <s>` (phase 2): a sampler thread, every <ms> (>= 100): GET_CURRENT_PSTATE +
// BUS_GET_INFO_V2 index 7 on RM's internal subdevice, plus the GPU's PCIe LnkSta from config space
// (no RM). Logs every change with a timestamp and a summary at the end. Read-only. Skips a sample
// when a verb holds the GPU (g_busy) or the nv-aux lock is taken.
struct PerfWatch { volatile bool running = false; uint32_t period_ms = 250, dur_ms = 15000;
    uint32_t samples = 0, skipped = 0, errors = 0, changes = 0, p_counts[16] = {}, gts_counts[4] = {}; };
PerfWatch g_perfWatch;
uint16_t GpuLnkSta(const Gpu& g) {
    if (!g.ok) return 0xffff;
    if (!(PciConfigRead16(g.bus, g.dev, g.fn, 6) & 0x10)) return 0xffff;
    uint8_t o = PciConfigRead8(g.bus, g.dev, g.fn, 0x34) & 0xfc;
    for (unsigned k = 0; o >= 0x40 && k < 48; ++k) { if (PciConfigRead8(g.bus, g.dev, g.fn, o) == 0x10) return PciConfigRead16(g.bus, g.dev, g.fn, uint8_t(o + 0x12));
        o = PciConfigRead8(g.bus, g.dev, g.fn, uint8_t(o + 1)) & 0xfc; }
    return 0xffff;
}
void PerfWatchThread(void*) {
    PerfWatch& w = g_perfWatch;
    const uint64_t t0 = NowUs();
    uint32_t lastPs = ~0u, lastLink = ~0u; uint16_t lastSta = 0xffff;
    Gpu gpu{}; gpu.ok = FindGpu(gpu);
    KPrintf("nv-gsp: perf watch start: every %u ms for %u ms\n", w.period_ms, w.dur_ms);
    while (NowUs() - t0 < uint64_t(w.dur_ms) * 1000) {
        SchedulerSleepMs(w.period_ms);
        if (!g_rmRunning || !g_rm || g_finiDone) break;
        const uint16_t sta = GpuLnkSta(gpu);
        if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) { ++w.skipped; continue; }
        NvAuxLock* lock = NvAuxSharedLock();
        if (!NvAuxTryAcquire(lock)) { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); ++w.skipped; continue; }
        const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
        RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
        GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
        alignas(8) static uint8_t scratch[kRmApiBuf];
        LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
        uint32_t ps = ~0u; PerfBusInfo bi;
        const bool pok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20802068u, &ps, sizeof(ps));
        const bool bok = PerfBusInfoRead(api, g_static.h_internal_client, g_static.h_internal_subdevice, bi);
        g_liveEv.total += api.ev.total; g_liveEv.rc += api.ev.rc; g_liveEv.mmu += api.ev.mmu_fault;
        NvAuxRelease(lock);
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
        ++w.samples; if (!pok || !bok) ++w.errors;
        if (pok) for (uint32_t b = 0; b < 16; ++b) if (ps & (1u << b)) ++w.p_counts[b];
        const uint32_t gts = (sta & 0xf) < 4 ? (sta & 0xf) : 0; ++w.gts_counts[gts];
        const uint32_t link = bok ? bi.v[0] : ~0u;
        if (ps != lastPs || link != lastLink || sta != lastSta) {
            ++w.changes;
            KPrintf("{\"perf_watch\":%lu,\"pstate\":\"%x\",\"rm_link\":\"%x\",\"lnksta\":\"%x\",\"gts\":%u,\"width\":%u,\"ok\":%d%d}\n",
                    (unsigned long)((NowUs() - t0) / 1000), ps, link, sta, sta & 0xf, (sta >> 4) & 0x3f, pok ? 1 : 0, bok ? 1 : 0);
            lastPs = ps; lastLink = link; lastSta = sta;
        }
    }
    KPrintf("{\"perf_watch_done\":1,\"samples\":%u,\"skipped\":%u,\"errors\":%u,\"changes\":%u,\"P0\":%u,\"P5\":%u,\"P8\":%u,\"gen1\":%u,\"gen2\":%u,\"gen3\":%u}\n",
            w.samples, w.skipped, w.errors, w.changes, w.p_counts[0], w.p_counts[5], w.p_counts[8], w.gts_counts[1], w.gts_counts[2], w.gts_counts[3]);
    w.running = false;
}
void PerfWatchVerb(uint32_t ms, uint32_t secs) {
    Out o; o.raw("{\"nv_gsp\":\"perf watch\"");
    if (!g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    if (g_perfWatch.running) { o.ks("refused", "a perf watch is running"); o.send(); return; }
    if (ms < 100) ms = 100; if (secs == 0 || secs > 600) secs = 15;
    g_perfWatch = PerfWatch{}; g_perfWatch.period_ms = ms; g_perfWatch.dur_ms = secs * 1000; g_perfWatch.running = true;
    Process* t = KernelThreadCreate("nv_perf_watch", PerfWatchThread, nullptr, 2);
    if (t) SchedulerAddProcess(t); else { g_perfWatch.running = false; o.ks("refused", "thread start failed"); o.send(); return; }
    o.kd("period_ms", ms); o.kd("seconds", secs); o.ks("output", "kernel log: perf_watch lines on change, perf_watch_done at the end"); o.send();
}
// ---- 29 Nov read-only telemetry (nv_gpu_telemetry.h): pstate, PMU perfmon utilisation, RM link,
// die temperature, PCIe link of both ends, nv-drm VRAM/GART placement, graphics clock.
// Upstream port of the GPU: the type-1 function on bus 0 whose secondary bus is the GPU's.
struct PciFn { uint8_t bus = 0, dev = 0, fn = 0; bool ok = false; };
uint8_t PcieCapOf(uint8_t b, uint8_t d, uint8_t f) {
    if (!(PciConfigRead16(b, d, f, 6) & 0x10)) return 0;
    uint8_t o = PciConfigRead8(b, d, f, 0x34) & 0xfc;
    for (unsigned k = 0; o >= 0x40 && k < 48; ++k) { if (PciConfigRead8(b, d, f, o) == 0x10) return o; o = PciConfigRead8(b, d, f, uint8_t(o + 1)) & 0xfc; }
    return 0;
}
nvtelem::PcieLink ReadPcieLink(const PciFn& p) {
    if (!p.ok) return {};
    const uint8_t c = PcieCapOf(p.bus, p.dev, p.fn);
    if (!c) return {};
    return nvtelem::DecodePcie(PciConfigRead32(p.bus, p.dev, p.fn, uint8_t(c + 0x0c)), PciConfigRead16(p.bus, p.dev, p.fn, uint8_t(c + 0x12)),
                               PciConfigRead16(p.bus, p.dev, p.fn, uint8_t(c + 0x30)));
}
struct TelemetryPci { PciFn gpu, port; bool looked = false; };
TelemetryPci g_telemPci;
const TelemetryPci& TelemetryPciFns() {   // callers hold g_busy; the first one fills it
    TelemetryPci& t = g_telemPci;
    if (t.looked) return t;
    TelemetryPci n;
    for (uint32_t i = 0; i < PciBootInventoryCount() && !n.gpu.ok; ++i) {
        PciBootEntry e{};
        if (PciBootInventoryRead(i, &e) && e.device.vendorId == 0x10de && e.device.classCode == 0x03 && e.device.fn == 0) {
            n.gpu.bus = e.device.bus; n.gpu.dev = e.device.dev; n.gpu.ok = true;
        }
    }
    for (uint32_t d = 0; n.gpu.ok && d < 32 && !n.port.ok; ++d)
        for (uint32_t f = 0; f < 8 && !n.port.ok; ++f) {
            if ((PciConfigRead32(0, uint8_t(d), uint8_t(f), 0) & 0xffff) == 0xffff) continue;
            if ((PciConfigRead8(0, uint8_t(d), uint8_t(f), 0x0e) & 0x7f) == 1 && PciConfigRead8(0, uint8_t(d), uint8_t(f), 0x19) == n.gpu.bus) {
                n.port.dev = uint8_t(d); n.port.fn = uint8_t(f); n.port.ok = true;
            }
        }
    n.looked = true;
    t = n;
    return t;
}
// nv-drm owners, largest first, with the process name; totals over all owners. Takes the
// owner registry mutex: never call with the nv-aux lock held.
constexpr uint32_t kTelemOwners = 16;
uint32_t TelemetryOwners(nvtelem::OwnerBytes* rows, uint32_t cap, uint64_t& vram, uint64_t& gart) {
    static nvdrm::MemoryOwnerSnapshot snap[kTelemOwners];   // callers hold g_busy
    const uint32_t total = NvDrmMemoryOwners(snap, kTelemOwners, 0);
    const uint32_t n = total < kTelemOwners ? total : kTelemOwners;
    vram = gart = 0;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& c = snap[i].counters;
        vram += c.vram_bytes; gart += c.gart_bytes;
        if (c.closed || (!c.vram_bytes && !c.gart_bytes) || w >= cap) continue;
        nvtelem::OwnerBytes& r = rows[w++];
        r = nvtelem::OwnerBytes{}; r.pid = snap[i].pid; r.vram = c.vram_bytes; r.gart = c.gart_bytes; r.fallbacks = c.vram_fallbacks;
        r.bar = c.bar_pool_bytes; r.bar_overflows = c.bar_overflows;
        if (Process* p = ProcessFindByPid(uint16_t(snap[i].pid)))
            for (uint32_t k = 0; k + 1 < sizeof(r.comm) && k < sizeof(p->comm) && p->comm[k]; ++k) r.comm[k] = p->comm[k];
    }
    nvtelem::SortOwners(rows, w);
    return w;
}
// RM part of a sample, nv-aux lock held: pstate, RM link status, and (with util) the GPUMON
// perfmon ring summarised after `after_ns`. The 55,888-byte request and reply need their own
// scratch (both users hold the nv-aux lock).
alignas(8) uint8_t g_telemScratch[sizeof(rm570::rpc_gsp_rm_control_v03_00) + nvtelem::kUtilParamsBytes + 64];
alignas(8) uint8_t g_telemUtil[nvtelem::kUtilParamsBytes];
struct TelemRm { bool pstate_ok = false, link_ok = false, util_ok = false; uint32_t util_status = 0; };
TelemRm TelemetryRmRead(LiveRmApi& api, uint32_t hc, uint32_t hs, nvtelem::Sample& s, bool util, uint64_t after_ns) {
    TelemRm r;
    uint32_t ps = 0;
    r.pstate_ok = api.Control(hc, hs, 0x20802068u, &ps, sizeof(ps));   // PERF_GET_CURRENT_PSTATE
    PerfBusInfo bi; r.link_ok = PerfBusInfoRead(api, hc, hs, bi);
    s.rm = r.pstate_ok; s.pstate_mask = r.pstate_ok ? ps : 0; s.rm_link = r.link_ok ? bi.v[0] : ~0u;
    if (util) {
        uint8_t* const buf = api.buf; const uint32_t cap = api.bufcap;
        api.buf = g_telemScratch; api.bufcap = sizeof(g_telemScratch);
        nvtelem::UtilRequest(g_telemUtil);
        r.util_ok = api.Control(hc, hs, 0x20802096u, g_telemUtil, nvtelem::kUtilParamsBytes) &&   // PERF_GET_GPUMON_PERFMON_UTIL_SAMPLES_V2
                    nvtelem::SummariseUtil(g_telemUtil, nvtelem::kUtilParamsBytes, after_ns, s.util);
        r.util_status = api.status;
        api.buf = buf; api.bufcap = cap;
    }
    return r;
}
// ---- the graphics clock (nv_gsp/nv_gpu_clock_read.h). Callers hold g_busy and must NOT hold the
// nv-aux lock: the reader tries it for each short step and sleeps in between.
void BoostClientPair(uint32_t& hc, uint32_t& hs);   // below, with the boost verbs
BROOK_CONSTINIT nvclockread::Reader g_clockReader{};
struct LiveClockPort {
    const ChipOps& chip;
    NvAuxLock* const lock = NvAuxSharedLock();
    uint64_t NowMicroseconds() { return NowUs(); }
    void SleepMilliseconds(uint32_t milliseconds) { SchedulerSleepMs(milliseconds); }
    bool Stopping() { return __atomic_load_n(&g_clockReadsStopped, __ATOMIC_ACQUIRE); }
    bool TryLockChannel() { return NvAuxTryAcquire(lock); }
    void UnlockChannel() { NvAuxRelease(lock); }
    RpcChannel* Channel() { return g_rmRunning && !g_finiDone && g_staticValid && g_rm ? g_rm->ch : nullptr; }
    // Both read pointers the CPU polls are in the first line of the message queue's first page.
    void RefreshPointers() { FlushRange(g_rm->objs.q.msgq(), 64); }
    void RefreshMessages() { FlushRange(g_rm->objs.q.msgq(), kQueueBytes); }
    void RingDoorbell() { GspDoorbell<Bar0Bus, RmSync>{g_bus, chip, g_rmSync}(); }
    uint8_t* Buffer() { return g_rm->rx; }
    uint32_t BufferBytes() { return g_rm->rxcap; }
    void OnEvent(const uint8_t* message, uint32_t bytes) { RuntimeEvent(message, bytes); }
};
nvclockread::Reading GpuClockRead() {
    nvclockread::Reading reading;
    const ChipOps* chip = ChipForBoot0(g_bus.rd32(0));
    // The firmware running is the one named here: its files are checked against pinned hashes
    // before they are started.
    if (!chip) { reading.state = nvclockread::ReadingState::UnsupportedGpu; return reading; }
    if (!g_rmRunning || !g_rm || !g_staticValid || g_finiDone) {
        reading.state = nvclockread::ReadingState::RmNotRunning;
        return reading;
    }
    nvclockread::Target target{chip->name, chip->fw_version, 0, 0};
    BoostClientPair(target.client, target.subdevice);
    LiveClockPort port{*chip};
    return g_clockReader.Read(port, target);
}
// Without a current clock, the last one read is printed under other names, with its age.
void OutGpuClock(Out& o, const nvclockread::Reading& reading) {
    const uint64_t now = NowUs() / 1000;
    const auto& statistics = g_clockReader.Stats();
    o.k("gpu_clock"); o.raw("{");
    o.kb("available", reading.Available());
    if (reading.Available()) {
        o.kd("requested_mhz", nvclockread::RoundedMegahertz(reading.requestedKilohertz));
        o.kd("measured_mhz", nvclockread::RoundedMegahertz(reading.measuredKilohertz));
        o.kd("measured_khz", reading.measuredKilohertz);
        o.kd("age_ms", nvclockread::ReadingAge(reading, now));
    } else {
        o.ks("reason", nvclockread::ReadingStateText(reading.state)); o.kh("rm_status", reading.firmwareStatus);
        const nvclockread::Reading& known = g_clockReader.LastKnown();
        if (known.Available()) {
            o.kd("last_requested_mhz", nvclockread::RoundedMegahertz(known.requestedKilohertz));
            o.kd("last_measured_mhz", nvclockread::RoundedMegahertz(known.measuredKilohertz));
            o.kd("last_age_ms", nvclockread::ReadingAge(known, now));
        }
    }
    o.kd("queries", statistics.queries); o.kd("failures", statistics.failures);
    o.kd("reply_us_last", statistics.replyMicrosecondsLast); o.kd("reply_us_max", statistics.replyMicrosecondsMaximum);
    o.kd("lock_us_max", statistics.lockMicrosecondsMaximum);
    o.raw("}");
}
void PerfClockVerb() {
    Out o; o.raw("{\"nv_gsp\":\"perf clock\"");
    OutGpuClock(o, GpuClockRead());
    o.send();
}
// The 1 Hz sampler, started with the RM event drainer. Without RM sampling (the default) it
// reads only the die temperature (one BAR0 read under the nv-aux lock), PCIe config space of
// both ends and nv-drm's owner counters. With `perf sample rm on` (or /etc/nv-gsp-telemetry-rm
// at start) it adds pstate, the RM link and the graphics clock every second and the GPUMON ring
// every 4 s (the ring holds 10 s). Those RPCs run under the nv-aux lock and the time held is
// reported, except the clock, which is asked for without holding it.
struct TelemetryState { volatile bool started = false, rm = false; uint32_t samples = 0, skipped = 0, rm_errors = 0, util_errors = 0;
                        uint32_t rm_us_last = 0, rm_us_max = 0, util_status = 0; uint64_t util_after_ns = 0; nvtelem::Util util; };
TelemetryState g_telem;
nvtelem::Published g_telemPub;
void TelemetryThread(void*) {
    TelemetryState& st = g_telem;
    for (uint32_t tick = 0;; ++tick) {
        SchedulerSleepMs(1000);
        if (!g_rmRunning || !g_rm || g_finiDone) continue;
        if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) { ++st.skipped; continue; }   // a verb is talking to RM
        nvtelem::Sample s;
        TelemetryOwners(nullptr, 0, s.vram_bytes, s.gart_bytes);
        const TelemetryPci& pci = TelemetryPciFns();
        s.gpu = ReadPcieLink(pci.gpu); s.port = ReadPcieLink(pci.port);
        NvAuxLock* lock = NvAuxSharedLock();
        if (!NvAuxTryAcquire(lock)) { __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE); ++st.skipped; continue; }
        s.temp_mc = nvtelem::DecodeTempMilliC(g_bus.rd32(nvtelem::kTempReg));
        NvDispUnderflowSnapshotLocked(s.uf);
        const ChipOps* c = st.rm && g_staticValid ? ChipForBoot0(g_bus.rd32(0)) : nullptr;
        if (c) {
            const uint64_t t0 = NowUs();
            RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
            GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
            alignas(8) static uint8_t scratch[kRmApiBuf];
            LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
            const bool util = tick % 4 == 0;
            const TelemRm r = TelemetryRmRead(api, g_static.h_internal_client, g_static.h_internal_subdevice, s, util, st.util_after_ns);
            g_liveEv.total += api.ev.total; g_liveEv.rc += api.ev.rc; g_liveEv.mmu += api.ev.mmu_fault;
            if (!r.pstate_ok || !r.link_ok) ++st.rm_errors;
            if (util) {
                st.util_status = r.util_status;
                if (!r.util_ok) ++st.util_errors;
                else if (s.util.samples) { st.util = s.util; st.util_after_ns = s.util.newest_ns; }
            }
            st.rm_us_last = uint32_t(NowUs() - t0); if (st.rm_us_last > st.rm_us_max) st.rm_us_max = st.rm_us_last;
        }
        NvAuxRelease(lock);
        if (c) GpuClockRead();
        s.clock = g_clockReader.Latest(NowUs() / 1000);   // without RM sampling: a bridge command's recent reading, if any
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
        if (s.rm) s.util = st.util;   // the newest GPUMON window (up to 4 s old)
        s.at_ms = NowUs() / 1000; s.seq = ++st.samples;
        g_telemPub.Publish(s);
    }
}
void TelemetryStart(bool forced) {
    if (!forced && PathExists("/etc/nv-gsp-no-telemetry")) { KPrintf("nv-gsp: telemetry sampler off (/etc/nv-gsp-no-telemetry)\n"); return; }
    if (__atomic_exchange_n(&g_telem.started, true, __ATOMIC_ACQ_REL)) return;
    if (PathExists("/etc/nv-gsp-telemetry-rm")) g_telem.rm = true;
    Process* t = KernelThreadCreate("nv_gpu_telem", TelemetryThread, nullptr, 2);
    if (t) SchedulerAddProcess(t); else { g_telem.started = false; KPrintf("nv-gsp: telemetry thread failed\n"); }
}
void OutLink(Out& o, const char* key, const nvtelem::PcieLink& l, const PciFn& f) {
    o.k(key); o.raw("{");
    o.kb("valid", l.valid);
    if (l.valid) {
        o.kd("gts_x10", nvtelem::GtsTenths(l.speed)); o.kd("width", l.width);
        o.kd("cap_gts_x10", nvtelem::GtsTenths(l.cap_speed)); o.kd("cap_width", l.cap_width);
        o.kd("target_gts_x10", nvtelem::GtsTenths(l.target_speed)); o.kb("training", l.training);
    }
    o.kd("bus", f.bus); o.kd("dev", f.dev); o.kd("fn", f.fn);
    o.raw("}");
}
// `perf status`'s telemetry block; `s` carries the RM fields the caller read under the lock.
void OutTelemetry(Out& o, const nvtelem::Sample& s, const TelemRm& r, const nvtelem::OwnerBytes* rows, uint32_t nrows) {
    o.k("telemetry"); o.raw("{");
    const int p = nvtelem::PstateIndex(s.pstate_mask);
    if (p >= 0) o.kd("pstate", uint32_t(p)); else o.ks("pstate", "unknown");
    if (s.temp_mc != nvtelem::kNoTemp) o.kd("temp_mc", uint32_t(s.temp_mc < 0 ? 0 : s.temp_mc)); else o.ks("temp_mc", "unknown");
    o.k("util"); o.raw("{");
    o.kb("ok", r.util_ok); o.kh("status", r.util_status); o.kd("samples", s.util.samples);
    o.kd("window_ms", s.util.newest_ns > s.util.oldest_ns ? (s.util.newest_ns - s.util.oldest_ns) / 1000000 : 0);
    o.kd("gr_x100", s.util.avg[nvtelem::kGr]); o.kd("gr_max_x100", s.util.max[nvtelem::kGr]);
    o.kd("fb_x100", s.util.avg[nvtelem::kFb]); o.kd("fb_max_x100", s.util.max[nvtelem::kFb]);
    o.kd("nvenc_x100", s.util.avg[nvtelem::kNvenc]); o.kd("nvdec_x100", s.util.avg[nvtelem::kNvdec]);
    o.raw("}");
    o.k("pcie"); o.raw("{");
    const TelemetryPci& pci = TelemetryPciFns();
    OutLink(o, "gpu", s.gpu, pci.gpu); OutLink(o, "port", s.port, pci.port);
    if (s.rm_link != ~0u) { o.kd("rm_gts_x10", nvtelem::GtsTenths(nvtelem::RmLinkSpeed(s.rm_link))); o.kd("rm_width", nvtelem::RmLinkWidth(s.rm_link)); }
    o.raw("}");
    o.k("memory"); o.raw("{");
    o.kd("vram_bytes", s.vram_bytes); o.kd("gart_bytes", s.gart_bytes);
    o.kd("gart_permille", nvtelem::Permille(s.gart_bytes, s.vram_bytes + s.gart_bytes));
    nvdrm::MemoryStats memory{};
    if (NvdMemoryStats(nullptr, &memory)) {
        o.kd("bar_bytes", memory.visible_bytes);
        o.kd("bar_free_bytes", memory.visible_free_bytes);
    }
    o.k("owners"); o.raw("[");
    for (uint32_t i = 0; i < nrows; ++i) {
        const auto& w = rows[i];
        if (i) o.raw(",");
        o.raw("{"); o.kd("pid", w.pid); o.ks("comm", w.comm); o.kd("vram_mib", w.vram >> 20); o.kd("gart_mib", w.gart >> 20);
        o.kd("gart_permille", nvtelem::Permille(w.gart, w.vram + w.gart)); o.kd("gart_fallbacks", w.fallbacks);
        o.kd("bar_bytes", w.bar); o.kd("bar_overflows", w.bar_overflows); o.raw("}");
    }
    o.raw("]}");
    o.k("sampler"); o.raw("{");
    o.kb("running", g_telem.started); o.kb("rm", g_telem.rm); o.kd("samples", g_telem.samples); o.kd("skipped", g_telem.skipped);
    o.kd("rm_errors", g_telem.rm_errors); o.kd("util_errors", g_telem.util_errors); o.kh("util_status", g_telem.util_status);
    o.kd("rm_us_last", g_telem.rm_us_last); o.kd("rm_us_max", g_telem.rm_us_max);
    o.raw("}");
    {   // the totals the display poll keeps (nv_disp_underflow.h); no RM control
        nvdisp::JsonBuf<768> u; nvdisp::UnderflowSnapJson(u, s.uf);
        o.k("underflow"); o.raw(u.t);
    }
    o.ks("verdict", nvtelem::Verdict(s));
    OutGpuClock(o, s.clock);
    o.raw("}");
}
// `perf sample on|rm on|rm off|status`: the 1 Hz sampler (it runs from RM start unless
// /etc/nv-gsp-no-telemetry; on starts it anyway) and its RM part (off by default). status prints
// the newest published sample as the /proc/brook_gpu lines.
void PerfSampleVerb(const char* arg) {
    Out o; o.raw("{\"nv_gsp\":\"perf sample\"");
    if (!g_rmRunning) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    if (!strcmp(arg, "on")) TelemetryStart(true);
    else if (!strcmp(arg, "rm on")) { g_telem.rm = true; TelemetryStart(true); }
    else if (!strcmp(arg, "rm off")) g_telem.rm = false;
    else if (strcmp(arg, "status")) { o.ks("refused", "expected on|rm on|rm off|status"); o.send(); return; }
    o.kb("running", g_telem.started); o.kb("rm", g_telem.rm); o.kd("samples", g_telem.samples); o.kd("skipped", g_telem.skipped);
    o.kd("rm_us_last", g_telem.rm_us_last); o.kd("rm_us_max", g_telem.rm_us_max);
    nvtelem::Sample s;
    if (g_telemPub.Read(s)) {
        static char text[1536];
        nvtelem::FormatProc(s, NowUs() / 1000, text, sizeof(text));
        o.k("lines"); o.raw("[");
        for (char* q = text; *q;) {
            char* e = q; while (*e && *e != '\n') ++e;
            const char saved = *e; *e = 0;
            if (q != text) o.raw(",");
            o.str(q); *e = saved; q = saved ? e + 1 : e;
        }
        o.raw("]");
    }
    o.send();
}
// `perf levels <level> <domain-hex>` (opt-in probe, perf-p8-research.md Phase 4): PERF_GET_LEVEL_
// INFO_V2 0x2080200b, one domain bit per call (at most 8), flags 0, list size 1, with
// GET_CURRENT_PSTATE as a health check after each; stops at the first failure. The
// NV2080_CTRL_CLK_DOMAIN_* values are not in the 570 open headers, so the caller names the bit.
// On 26 Nov an all-bits probe at level 8 (INVALID_ARGUMENT) was followed by RESET_REQUIRED for
// the rest of the boot (probably the PMU death of that build). Not part of status or the sampler.
void PerfLevelsVerb(uint32_t level, uint32_t mask) {
    Out o; o.raw("{\"nv_gsp\":\"perf levels\""); o.kd("level", level); o.kh("mask", mask);
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    if (!mask) { o.ks("refused", "expected perf levels <level> <domain-hex>"); o.send(); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    const uint32_t hc = g_gr.up ? g_gr.scrub.base : g_static.h_internal_client;
    const uint32_t hs = g_gr.up ? g_gr.scrub.base + grh::kSubdevice : g_static.h_internal_subdevice;
    struct Clk { uint32_t flags, domain, cur, def, min, max; };
    struct { uint32_t level, flags; Clk list[32]; uint32_t n; } p;
    static_assert(sizeof(p) == 780, "PERF_GET_LEVEL_INFO_V2_PARAMS");
    o.k("domains"); o.raw("[");
    uint32_t done = 0;
    for (uint32_t b = 0; b < 32 && done < 8; ++b) {
        if (!(mask & (1u << b))) continue;
        __builtin_memset(&p, 0, sizeof(p));
        p.level = level; p.list[0].domain = 1u << b; p.n = 1;
        const bool ok = api.Control(hc, hs, 0x2080200bu, &p, sizeof(p));
        const uint32_t st = api.status;
        uint32_t ps = 0;
        const bool health = api.Control(hc, hs, 0x20802068u, &ps, sizeof(ps));
        if (done++) o.raw(",");
        o.raw("{"); o.kh("domain", 1u << b); o.kb("ok", ok); o.kh("status", st); o.kd("q", uint32_t(api.q));
        if (ok) { o.kh("flags", p.list[0].flags); o.kd("current_khz", p.list[0].cur); o.kd("default_khz", p.list[0].def);
                  o.kd("min_khz", p.list[0].min); o.kd("max_khz", p.list[0].max); }
        o.kb("health_ok", health); o.kh("pstate_mask", ps); o.raw("}");
        if (!ok || !health) break;
    }
    o.raw("]");
    NvAuxRelease(lock);
    KPrintf("nv-gsp: perf levels level %u mask 0x%x: %u calls, rm 0x%x\n", level, mask, done, api.status);
    o.send();
}
// `clk status` (nv_gsp_clk.h): one read of every clock/power/perf GET control this firmware
// exports, each with its own ok, rm status and round-trip time, plus the die temperature, the
// families that do not exist, and the last graphics clock that `perf clock` or the sampler read
// (tools/gpu-clock-probe is the independent check).
// Read-only. Uses RM's internal client without `gr golden`, the scrub client with it, as `perf
// status` does. No GET_LEVEL_INFO_V2 (opt-in `perf levels` only).
void ClkStatusVerb() {
    Out o; o.raw("{\"nv_gsp\":\"clk status\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    const uint32_t pc = g_gr.up ? g_gr.scrub.base : g_static.h_internal_client;
    const uint32_t ps = g_gr.up ? g_gr.scrub.base + grh::kSubdevice : g_static.h_internal_subdevice;
    o.ks("client", g_gr.up ? "scrub" : "internal");
    const int32_t temp = nvtelem::DecodeTempMilliC(g_bus.rd32(nvtelem::kTempReg));
    // Each call: {"control","id","ok","rm_status","us", decoded fields...}
    uint32_t calls = 0, failures = 0;
    auto call = [&](const nvclk::Control& k, void* p, uint32_t bytes) {
        const bool internal = k.client == nvclk::Client::Internal;
        const uint64_t t0 = NowUs();
        const bool ok = api.Control(internal ? g_static.h_internal_client : pc, internal ? g_static.h_internal_subdevice : ps, k.id, p, bytes);
        if (calls++) o.raw(",");
        if (!ok) ++failures;
        o.raw("{"); o.ks("control", k.name); o.kh("id", k.id); o.kb("ok", ok); o.kh("rm_status", api.status);
        o.kd("us", uint32_t(NowUs() - t0));
        return ok;
    };
    o.k("controls"); o.raw("[");
    for (uint32_t i = 0; i < nvclk::kControlCount; ++i) {
        const nvclk::Control& k = nvclk::kControls[i];
        switch (k.id) {
        case nvclk::kCurrentPstate: {
            uint32_t mask = 0;
            if (call(k, &mask, sizeof(mask))) {
                const int p = nvtelem::PstateIndex(mask);
                o.kh("pstate_mask", mask); if (p >= 0) o.kd("pstate", uint32_t(p)); o.ks("hint", nvclk::PstateClockHint(p));
            }
            o.raw("}"); break;
        }
        case nvclk::kPowerState: case nvclk::kAuxPowerState: {
            uint32_t v = ~0u;
            if (call(k, &v, sizeof(v))) o.kd("power_state", v);
            o.raw("}"); break;
        }
        case nvclk::kRatedTdpGet:
            for (uint32_t cl = 0; cl < nvclk::kRatedTdpClients; ++cl) {
                nvclk::RatedTdpParams t = nvclk::EncodeRatedTdp(cl);
                if (call(k, &t, sizeof(t))) { o.ks("tdp_client", nvclk::RatedTdpClientName(cl)); o.ks("action", nvclk::RatedTdpActionName(t.input)); o.kd("vpstate_type", t.vPstateType); }
                o.raw("}");
            }
            break;
        case nvclk::kBusInfoV2: {
            nvclk::BusInfoParams b; nvclk::EncodeBusInfo(b);
            if (call(k, &b, sizeof(b))) { o.kh("link_ctrl_status", b.e[0].data); o.kd("link_gts_x10", nvclk::LinkGts10(b.e[0].data)); o.kd("link_width", nvclk::LinkWidth(b.e[0].data)); o.kh("link_caps", b.e[1].data); o.kh("gen_info", b.e[2].data); }
            o.raw("}"); break;
        }
        case nvclk::kPmgrModuleInfo: {
            nvclk::PmgrModuleInfoParams m{}; m.moduleId = ~0u;
            if (call(k, &m, sizeof(m))) { o.kh("module_id", m.moduleId); o.kd("nvswitch_support", m.nvswitchSupport); }
            o.raw("}"); break;
        }
        case nvclk::kBoostSyncInfo: {
            nvclk::BoostSyncInfoParams bs{};
            if (call(k, &bs, sizeof(bs))) { o.kd("hysteresis_us", uint32_t(bs.hysteresisus)); o.kb("hysteresis_enable", bs.bHysteresisEnable); o.kb("sli_boost_sync_enable", bs.bSliGpuBoostSyncEnable); }
            o.raw("}"); break;
        }
        default: break;
        }
    }
    o.raw("]");
    NvAuxRelease(lock);
    o.kd("calls", calls); o.kd("failures", failures);
    if (temp != nvtelem::kNoTemp) o.kd("temp_mc", uint32_t(temp < 0 ? 0 : temp)); else o.ks("temp_mc", "unknown");
    o.k("absent"); o.raw("[");
    for (uint32_t i = 0; i < nvclk::kAbsentCount; ++i) { if (i) o.raw(","); o.str(nvclk::kAbsent[i]); }
    o.raw("]");
    OutGpuClock(o, g_clockReader.Latest(NowUs() / 1000));
    KPrintf("nv-gsp: clk status: %u calls, %u failed\n", calls, failures);
    o.send();
}
void PerfVerb(int mode) {   // 0 status, 1 boost (internal 2X), 2 clear, 3 boost public (PERF_BOOST)
    Out o; o.raw("{\"nv_gsp\":\"perf\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    // status is read-only: without `gr golden` it uses RM's internal client (as `perf watch` does)
    const bool internal = mode == 0 && !g_gr.up;
    if (!c || !g_rmRunning || (!internal && !g_gr.up) || (internal && !g_staticValid)) {
        o.ks("refused", "needs GSP-RM (and `gr golden` for boost/clear) this boot"); o.send(); return; }
    // telemetry inputs that take sleeping locks or config space, before the nv-aux spinlock
    constexpr uint32_t kRows = 6;
    nvtelem::OwnerBytes rows[kRows];
    nvtelem::Sample ts;
    uint32_t nrows = 0;
    if (mode == 0) {
        nrows = TelemetryOwners(rows, kRows, ts.vram_bytes, ts.gart_bytes);
        const TelemetryPci& pci = TelemetryPciFns();
        ts.gpu = ReadPcieLink(pci.gpu); ts.port = ReadPcieLink(pci.port);
        ts.clock = g_clockReader.Latest(NowUs() / 1000);   // sends nothing; `perf clock` and the sampler do
    }
    TelemRm tr;
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    const uint32_t hc = internal ? g_static.h_internal_client : g_gr.scrub.base;
    const uint32_t hs = internal ? g_static.h_internal_subdevice : g_gr.scrub.base + grh::kSubdevice;
    o.ks("client", internal ? "internal" : "scrub");
    if (mode == 3) {   // phase 3 (Ian approved 27 Nov): public NV2080_CTRL_CMD_PERF_BOOST, BOOST_TO_MAX for 60 s (the nvidia-smi/CUDA path)
        struct { uint32_t flags, duration; } b = {2u, 60u};
        const bool ok = api.Control(hc, hs, 0x2080200au, &b, sizeof(b));
        o.kb("boost_public_ok", ok); o.kh("boost_status", api.status);
    }
    if (mode == 1 || mode == 2) {
        struct { uint8_t flags; uint8_t pad[3]; uint32_t duration; } b = {uint8_t(mode == 1 ? 2 : 0), {}, mode == 1 ? 60u : 0u};
        static_assert(sizeof(b) == 8, "INTERNAL_PERF_BOOST_SET_PARAMS_2X");
        const bool ok = api.Control(hc, hs, 0x20800a9au, &b, sizeof(b));   // NV2080_CTRL_CMD_INTERNAL_PERF_BOOST_SET_2X
        o.kb(mode == 1 ? "boost_ok" : "clear_ok", ok); o.kh("boost_status", api.status);
    }
    uint32_t pstate = 0;
    const bool pok = api.Control(hc, hs, 0x20802068u, &pstate, sizeof(pstate));   // NV2080_CTRL_CMD_PERF_GET_CURRENT_PSTATE
    o.kb("pstate_ok", pok); o.kh("pstate_status", api.status); o.kh("pstate_mask", pstate);   // bit n = Pn
    if (mode == 0) {   // 27 Nov perf research phase 1 (notes/m5/perf-p8-research.md §4.2): read-only, fixed size
        PerfBusInfo bi; const bool bok = PerfBusInfoRead(api, hc, hs, bi);
        o.kb("bus_ok", bok); o.kh("bus_status", api.status);
        if (bok) { o.kh("link_ctrl_status", bi.v[0]); o.kd("link_gts_code", (bi.v[0] >> 16) & 0xf); o.kd("link_width", (bi.v[0] >> 20) & 0x3f);
                   o.kh("link_caps", bi.v[1]); o.kh("gen_info", bi.v[2]); }
        uint32_t ps = ~0u;
        const bool psok = api.Control(hc, hs, 0x2080205au, &ps, sizeof(ps));   // PERF_GET_POWERSTATE: 0 AC, 1 battery
        o.kb("powerstate_ok", psok); o.kh("powerstate", ps);
        uint32_t aux = ~0u;
        const bool aok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, 0x20800a81u, &aux, sizeof(aux));   // INTERNAL_PERF_GET_AUX_POWER_STATE
        o.kb("aux_ok", aok); o.kh("aux_status", api.status); o.kh("aux_power_state", aux);
        o.k("rated_tdp"); o.raw("[");
        for (uint32_t cl = 0; cl < 5; ++cl) {
            struct { uint32_t client, input, vPstateType; } t = {cl, ~0u, ~0u};   // PERF_RATED_TDP_GET_CONTROL (12 B)
            const bool tok = api.Control(hc, hs, 0x2080206eu, &t, sizeof(t));
            if (cl) o.raw(",");
            o.raw("["); o.dec(tok ? 1 : 0); o.raw(","); o.dec(t.input); o.raw(","); o.dec(t.vPstateType); o.raw("]");
        }
        o.raw("]");
        // 29 Nov telemetry: die temperature (BAR0, under the lock like every Bar0Bus access) and the
        // GPUMON perfmon ring (its whole 10 s window), plus pstate/link again into the sample.
        ts.temp_mc = nvtelem::DecodeTempMilliC(g_bus.rd32(nvtelem::kTempReg));
        NvDispUnderflowSnapshotLocked(ts.uf);
        tr = TelemetryRmRead(api, hc, hs, ts, true, 0);
    }
    // No GET_LEVEL_INFO_V2 here (opt-in `perf levels` only): on 26 Nov an all-domain-bits probe of it
    // (rm 0x1f) was followed by every RM_ALLOC failing NV_ERR_RESET_REQUIRED (PDB_PROP_GPU_IN_FATAL_ERROR)
    // for the rest of the boot. Clock domains are not in the open 570.144 headers.
    NvAuxRelease(lock);
    KPrintf("nv-gsp: perf %s: pstate mask 0x%x (rm 0x%x)\n", mode == 1 ? "boost" : mode == 2 ? "clear" : mode == 3 ? "boost public" : "status", pstate, api.status);
    if (mode == 0) OutTelemetry(o, ts, tr, rows, nrows);
    o.send();
}
// `perf hold [on|busy|off|max <minutes>|bench [minutes]]` (nv_perf_hold.h): an automatic,
// renewable NV2080_CTRL_CMD_PERF_BOOST (BOOST_TO_MAX, kBoostS), the same public control as
// `perf boost public`. On by default in display mode (held while NvDispAnyHeadAwake, released
// 10 s after no head is awake, and while a non-Glass client submits); /etc/nv-perf-hold-off
// disables it at boot. The optional /etc/nv-perf-hold configures it: first line `busy` = busy
// mode (else display), optional second line the cap in minutes (0 = unlimited, the default).
// The nv_perf_hold thread (low priority) ticks once a second and issues the control as the
// other RM pollers do: it takes g_busy (so it never runs beside a verb) and try-locks nv-aux
// (so it never waits behind nv-drm or the display), skipping the tick otherwise; the nv_drm
// poller is not used because an RM round trip under nv-aux would stall its 1 ms pumping. The
// awake mask is lock-free (nv_disp_live.h). Policy state is touched only with g_busy held
// (this thread, the verb); the submit/completion feed is lock-free.
nvperfhold::Policy g_perfHold;
nvperfhold::Feed g_perfFeed;
nvperfhold::StateLog g_perfHoldLog;
struct { bool started, has_temp, off_marker; int temp_c; uint32_t awake; uint64_t ticks, skipped, last_status; } g_perfHoldRun{};   // temp, awake: the last tick's
// The die temperature for the guard: the telemetry sampler's last 1 Hz reading, if it is
// valid and no older than 10 s. Unknown otherwise (sampler off or skipping): the guard is
// then inactive and the status says null.
bool NvPerfHoldTemperatureC(int* out) {
    nvtelem::Sample s;
    if (!g_telemPub.Read(s) || !s.at_ms || s.temp_mc == nvtelem::kNoTemp) return false;
    const uint64_t now = NowUs() / 1000;
    if (now < s.at_ms || now - s.at_ms > 10000) return false;
    *out = s.temp_mc / 1000;
    return true;
}
// One kernel line per state change (nvperfhold::StateLog: at most one per 10 s unless forced by
// a verb). g_busy held.
void PerfHoldLogState(uint64_t now, bool force) {
    nvperfhold::State from = nvperfhold::State::Off; uint32_t folded = 0;
    const nvperfhold::State s = g_perfHold.state();
    if (!g_perfHoldLog.Take(s, now, force, &from, &folded)) return;
    KPrintf("nv-gsp: perf hold %s -> %s (reason %s, awake 0x%x, temp %d C%s, bench %lu s, held since arm %lu s, max %lu s%s; %u changes folded)\n",
            nvperfhold::StateName(from), nvperfhold::StateName(s), nvperfhold::ReasonName(g_perfHold.reason()), g_perfHoldRun.awake,
            g_perfHoldRun.temp_c, g_perfHoldRun.has_temp ? "" : " unknown", (unsigned long)(g_perfHold.BenchLeftMs(now) / 1000),
            (unsigned long)(g_perfHold.HoldSinceArmMs() / 1000), (unsigned long)g_perfHold.MaxHoldS(), g_perfHold.MaxHoldS() ? "" : " = unlimited", folded);
}
void PerfHoldThread(void*) {
    for (;;) {
        SchedulerSleepMs(1000);
        if (!g_perfFeed.On()) continue;
        if (!g_rmRunning || !g_rm || g_finiDone || !g_gr.up) continue;   // the scrubber scope's subdevice, as PerfVerb
        // A verb or another 1 Hz RM poller (the telemetry sampler wakes on the same second) is
        // talking to RM: wait a little rather than lose the tick, or the two could stay in step
        // and one of them never run.
        bool mine = false;
        for (int tries = 0; tries < 10 && !(mine = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)); ++tries) SchedulerSleepMs(20);
        if (!mine) { ++g_perfHoldRun.skipped; continue; }
        if (g_perfFeed.On()) {
            const uint64_t now = NowUs() / 1000;
            nvperfhold::Tick t = g_perfFeed.Take();
            t.now_ms = now;
            g_perfHoldRun.awake = NvDispAwakeHeads(); t.awake = g_perfHoldRun.awake != 0;   // lock-free
            int temp = 0;
            t.has_temp = NvPerfHoldTemperatureC(&temp); t.temp_c = temp;
            g_perfHoldRun.has_temp = t.has_temp; g_perfHoldRun.temp_c = temp;
            ++g_perfHoldRun.ticks;
            const bool want = g_perfHold.Step(t);
            (void)g_perfHold.TakeEnteredCap(); (void)g_perfHold.TakeEnteredHot();   // the state line reports both
            PerfHoldLogState(now, false);
            NvAuxLock* lock = NvAuxSharedLock();
            if (want && NvAuxTryAcquire(lock)) {   // not acquired: no request this tick, the next one retries
                const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
                bool ok = false;
                if (c) {
                    RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
                    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
                    alignas(8) static uint8_t scratch[kRmApiBuf];
                    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
                    struct { uint32_t flags, duration; } b = {2u, nvperfhold::kBoostS};   // NV2080_CTRL_PERF_BOOST_PARAMS: BOOST_TO_MAX
                    ok = api.Control(g_gr.scrub.base, g_gr.scrub.base + grh::kSubdevice, 0x2080200au, &b, sizeof(b));
                    g_perfHoldRun.last_status = api.status;
                    g_liveEv.total += api.ev.total; g_liveEv.rc += api.ev.rc; g_liveEv.mmu += api.ev.mmu_fault;
                }
                NvAuxRelease(lock);
                g_perfHold.Done(ok, now);
                if (!ok) KPrintf("nv-gsp: perf hold: PERF_BOOST failed (rm 0x%lx)\n", (unsigned long)g_perfHoldRun.last_status);
            } else if (want) ++g_perfHoldRun.skipped;
        }
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
}
// Arm (Busy/Display) or stop (Off, which also cancels a bench). Callers hold g_busy, or run
// before the thread exists.
bool EnsurePerfHoldThread(nvperfhold::Mode mode) {
    if (mode == nvperfhold::Mode::Off || g_perfHoldRun.started) return true;
    auto* thread = KernelThreadCreate("nv_perf_hold", PerfHoldThread, nullptr, 3);
    if (!thread) {
        KPrintf("nv-gsp: perf hold thread failed\n");
        return false;
    }
    g_perfHoldRun.started = true;
    SchedulerAddProcess(thread);
    return true;
}

bool PerfHoldSet(nvperfhold::Mode m) {
    if (!EnsurePerfHoldThread(m)) return false;
    g_perfHold.SetMode(m, NowUs() / 1000);
    g_perfFeed.SetOn(m != nvperfhold::Mode::Off);
    return true;
}
nvperfhold::BootConfig g_imagePerfHold;

void PerfHoldBoot() {   // on (display) unless /etc/nv-perf-hold-off; /etc/nv-perf-hold optional (nvperfhold::ParseBootConfig)
    bool off = false;
    if (auto* m = VfsOpen("/etc/nv-perf-hold-off", VFS_O_STREAM)) { off = true; VfsRelease(m); }
    char t[32]{}; bool have = false;
    if (!off) if (auto* f = VfsOpen("/etc/nv-perf-hold", VFS_O_STREAM)) {
        uint64_t pos = 0; const int n = VfsRead(f, t, sizeof(t) - 1, &pos); VfsRelease(f);
        have = true; t[n > 0 ? n : 0] = 0;
    }
    g_imagePerfHold = nvperfhold::ParseBootConfig(off, have ? t : nullptr);
    auto c = g_imagePerfHold;
    constexpr char modeFlag[] = "nv-gpu-perf-hold", capFlag[] = "nv-gpu-perf-hold-min";
    const auto mode = BootFeatureRuntimeInitial(modeFlag, features::Platform::Nvidia);
    const auto cap = BootFeatureRuntimeInitial(capFlag, features::Platform::Nvidia);
    if (mode.data) {
        c.mode = features::Matches(mode, "off") ? nvperfhold::Mode::Off :
                 features::Matches(mode, "busy") ? nvperfhold::Mode::Busy : nvperfhold::Mode::Display;
    }
    if (cap.data) {
        c.cap_min = FeatureNumber(cap);
        c.cap_set = true;
    }
    g_perfHoldRun.off_marker = off && !mode.data;
    if (c.cap_set) g_perfHold.SetMaxHoldS(uint64_t(c.cap_min) * 60);
    if (PerfHoldSet(c.mode) && g_perfHold.mode() == c.mode) BootFeatureApplied(modeFlag);
    if (g_perfHold.MaxHoldS() == uint64_t(c.cap_min) * 60) BootFeatureApplied(capFlag);
    KPrintf("nv-gsp: perf hold %s%s (max %lu s, 0 = unlimited); read with `nv-gsp perf hold`\n", nvperfhold::ModeName(g_perfHold.mode()),
            (mode.data || cap.data) ? " from features" : have ? " from /etc/nv-perf-hold" : "", (unsigned long)g_perfHold.MaxHoldS());
}
// Decimal minutes, the whole rest of the argument; false when empty, not a number, or over 100000.
bool PerfHoldMinutes(const char* p, uint32_t* out) {
    uint32_t v = 0; const char* s = p;
    for (; *p >= '0' && *p <= '9' && v < 100000; ++p) v = v * 10 + uint32_t(*p - '0');
    if (p == s || *p) return false;
    *out = v; return true;
}
void PerfHoldVerb(const char* arg) {
    Out o; o.raw("{\"nv_gsp\":\"perf hold\"");
    const uint64_t at = NowUs() / 1000;
    if (!strcmp(arg, "on") || !strcmp(arg, "busy") || !strcmp(arg, "off")) {
        const auto mode = !strcmp(arg, "on") ? nvperfhold::Mode::Display :
                          !strcmp(arg, "busy") ? nvperfhold::Mode::Busy : nvperfhold::Mode::Off;
        if (!PerfHoldSet(mode)) { o.ks("refused", "could not start performance hold worker"); o.send(); return; }
    } else if (!strncmp(arg, "max ", 4)) {
        uint32_t min = 0;
        if (!PerfHoldMinutes(arg + 4, &min) || min > nvperfhold::kMaxHoldMaxMin) { o.ks("refused", "max expects 0 (unlimited) to 240 (minutes)"); o.send(); return; }
        g_perfHold.SetMaxHoldS(uint64_t(min) * 60);
    }
    else if (!strcmp(arg, "bench") || !strncmp(arg, "bench ", 6)) {
        uint32_t min = nvperfhold::kBenchDefaultMin;
        if (arg[5] && (!PerfHoldMinutes(arg + 6, &min) || min < nvperfhold::kBenchMinMin || min > nvperfhold::kBenchMaxMin)) {
            o.ks("refused", "bench expects 1 to 240 (minutes; default 30)"); o.send(); return; }
        if (!g_perfHold.StartBench(min, at)) { o.ks("refused", "perf hold is off: `nv-gsp perf hold on` first"); o.send(); return; }
    }
    else if (*arg) { o.ks("refused", "expected perf hold [on|busy|off|max <minutes>|bench [minutes]]"); o.send(); return; }
    if (!strcmp(arg, "off")) PerfHoldLogState(at, true);   // no tick runs while off; the others move at the next tick, which logs
    const uint64_t now = NowUs() / 1000;
    const bool has_temp = g_perfHoldRun.has_temp; const int temp = g_perfHoldRun.temp_c;   // as of the last tick
    const uint32_t awake = NvDispAwakeHeads();   // now (lock-free); the policy saw the last tick's
    o.kb("enabled", g_perfFeed.On()); o.ks("mode", nvperfhold::ModeName(g_perfHold.mode()));
    o.kb("disabled_by_marker", g_perfHoldRun.off_marker && g_perfHold.mode() == nvperfhold::Mode::Off);
    o.ks("state", nvperfhold::StateName(g_perfHold.state())); o.kb("active", g_perfHold.active());
    o.ks("reason", nvperfhold::ReasonName(g_perfHold.reason()));
    o.kb("awake", awake != 0); o.kd("awake_heads", awake); o.kd("tick_awake_heads", g_perfHoldRun.awake);
    o.kd("bench_left_s", (g_perfHold.BenchLeftMs(now) + 999) / 1000);
    o.kd("requests", g_perfHold.requests()); o.kd("failures", g_perfHold.failures()); o.kh("last_status", g_perfHoldRun.last_status);
    o.kd("held_s", g_perfHold.HeldMs(now) / 1000);
    o.kd("hold_since_arm_s", g_perfHold.HoldSinceArmMs() / 1000); o.kd("max_hold_s", g_perfHold.MaxHoldS());
    o.k("temp_c"); if (has_temp) { if (temp < 0) { o.raw("-"); o.dec(uint64_t(-int64_t(temp))); } else o.dec(uint64_t(temp)); } else o.raw("null");
    uint64_t age = 0;
    o.k("last_request_age_ms"); if (g_perfHold.LastRequestAge(now, &age)) o.dec(age); else o.raw("null");
    o.kd("boost_s", nvperfhold::kBoostS); o.kd("renew_s", nvperfhold::kRenewMs / 1000); o.kd("asleep_release_s", nvperfhold::kAsleepReleaseMs / 1000);
    o.kb("thread", g_perfHoldRun.started); o.kd("ticks", g_perfHoldRun.ticks); o.kd("skipped", g_perfHoldRun.skipped);
    o.kb("gr_up", g_gr.up);   // requests wait for the GR golden context (the scrubber scope's subdevice)
    o.send();
}
// ---- 19 Dec boost controls (nv_gsp_boost.h; T37 run plan in brook-inbox T37-claude/README.md) ----
// `perf tdp [status]` reads the RATED_TDP arbiter's five client actions. `perf tdp <client>
// <action> [rated|turbo] [seconds]` sets one of the GLOBAL/OS/PROFILE clients, records the
// action it replaces and arms an expiry; `perf tdp restore` (or the nv_perf_tdp worker, at the
// expiry) puts every changed client back. `perf boost cuda [seconds]`, `perf boost cuda clear`
// and `perf boost public clear` are PERF_BOOST requests from the CUDA client and a clear of the
// plain client. All of these run only from these verbs: nothing at boot, from a marker or from a
// poller, nothing persisted (GSP-RM's own memory; a reboot clears it). Every reply carries each
// call's rm_status and a GET_CURRENT_PSTATE readback.
nvboost::TdpUndo g_tdpUndo;   // g_busy held
bool g_tdpWorkerStarted = false;

// The RM client pair for these public controls: the scrub client after `gr golden`, else RM's
// internal client (as `clk status`). The RATED_TDP arbiter is per GPU, not per RM client.
void BoostClientPair(uint32_t& hc, uint32_t& hs) {
    hc = g_gr.up ? g_gr.scrub.base : g_static.h_internal_client;
    hs = g_gr.up ? g_gr.scrub.base + grh::kSubdevice : g_static.h_internal_subdevice;
}
bool TdpGet(LiveRmApi& api, uint32_t hc, uint32_t hs, uint32_t client, uint32_t& input, uint32_t& status) {
    nvboost::RatedTdpControl t = nvboost::EncodeTdpGet(client);
    const bool ok = api.Control(hc, hs, nvboost::kRatedTdpGetControl, &t, sizeof(t));
    status = api.status; input = t.input;
    return ok;
}
void OutTdpClient(Out& o, uint32_t client, bool ok, uint32_t status, uint32_t input) {
    o.raw("{"); o.ks("tdp_client", nvboost::TdpClientName(client)); o.kb("ok", ok); o.kh("rm_status", status);
    if (ok) { o.kd("input", input); o.ks("action", nvboost::TdpActionName(input)); }
    o.kb("changed_by_brook", g_tdpUndo.touched[client]);
    if (g_tdpUndo.touched[client]) { o.ks("original", nvboost::TdpActionName(g_tdpUndo.original[client]));
        o.ks("requested", nvboost::TdpActionName(g_tdpUndo.current[client])); o.ks("requested_vpstate", nvboost::TdpVpstateName(g_tdpUndo.vpstate[client])); }
    o.raw("}");
}
void OutTdpRestoreIn(Out& o) {
    const uint64_t now = NowUs() / 1000;
    if (!g_tdpUndo.deadline_ms) o.ks("auto_restore", "none");
    else o.kd("auto_restore_in_s", g_tdpUndo.deadline_ms > now ? (g_tdpUndo.deadline_ms - now) / 1000 : 0);
}
// Puts every changed client back. Callers hold g_busy and the nv-aux lock. Returns failures.
uint32_t TdpRestoreLocked(LiveRmApi& api, uint32_t hc, uint32_t hs, Out* o) {
    uint32_t failures = 0, n = 0;
    if (o) { o->k("restored"); o->raw("["); }
    for (uint32_t c = 0; c < nvboost::kTdpClientCount; ++c) {
        if (!g_tdpUndo.touched[c]) continue;
        nvboost::RatedTdpControl t = g_tdpUndo.RestoreFor(c);
        const uint32_t to = t.input;
        const bool ok = api.Control(hc, hs, nvboost::kRatedTdpSetControl, &t, sizeof(t));
        const uint32_t st = api.status;
        if (ok) g_tdpUndo.Forget(c); else ++failures;
        if (o) { if (n) o->raw(","); o->raw("{"); o->ks("tdp_client", nvboost::TdpClientName(c)); o->ks("to", nvboost::TdpActionName(to));
                 o->kb("ok", ok); o->kh("rm_status", st); o->raw("}"); }
        ++n;
        KPrintf("nv-gsp: perf tdp restore %s -> %s: %s (rm 0x%x)\n", nvboost::TdpClientName(c), nvboost::TdpActionName(to), ok ? "ok" : "FAILED", st);
    }
    if (o) o->raw("]");
    return failures;
}
// The expiry worker (created on the first change): once a second, if the deadline has passed,
// restore under g_busy and nv-aux. A failed restore retries 10 s later. If RM has stopped, the
// requests went with it, so the record is dropped.
void TdpRestoreThread(void*) {
    constexpr uint64_t kRetryMs = 10000;
    for (;;) {
        SchedulerSleepMs(1000);
        if (!g_tdpUndo.Expired(NowUs() / 1000)) continue;   // racy read; rechecked under g_busy
        bool mine = false;
        for (int tries = 0; tries < 10 && !(mine = !__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)); ++tries) SchedulerSleepMs(20);
        if (!mine) continue;
        const uint64_t now = NowUs() / 1000;
        if (g_tdpUndo.Expired(now)) {
            if (!g_rmRunning || !g_rm || g_finiDone || !g_staticValid) {
                g_tdpUndo = nvboost::TdpUndo{};
                KPrintf("nv-gsp: perf tdp: RM stopped, restore record dropped\n");
            } else {
                NvAuxLock* lock = NvAuxSharedLock();
                const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
                if (c && NvAuxTryAcquire(lock)) {
                    RmWait wait; g_rm->wait_deadline_us = NowUs() + 1000000;
                    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
                    alignas(8) static uint8_t scratch[kRmApiBuf];
                    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
                    uint32_t hc, hs; BoostClientPair(hc, hs);
                    const uint32_t failed = TdpRestoreLocked(api, hc, hs, nullptr);
                    g_liveEv.total += api.ev.total; g_liveEv.rc += api.ev.rc; g_liveEv.mmu += api.ev.mmu_fault;
                    NvAuxRelease(lock);
                    if (failed) g_tdpUndo.deadline_ms = now + kRetryMs;
                    KPrintf("nv-gsp: perf tdp: expiry restore, %u failed\n", failed);
                } else g_tdpUndo.deadline_ms = now + 1000;   // nv-aux busy: next second
            }
        }
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
}
bool EnsureTdpWorker() {
    if (g_tdpWorkerStarted) return true;
    auto* thread = KernelThreadCreate("nv_perf_tdp", TdpRestoreThread, nullptr, 3);
    if (!thread) return false;
    g_tdpWorkerStarted = true;
    SchedulerAddProcess(thread);
    return true;
}
void PerfTdpVerb(const char* arg) {
    Out o; o.raw("{\"nv_gsp\":\"perf tdp\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
    const bool status = !*arg || !strcmp(arg, "status");
    const bool restore = !strcmp(arg, "restore");
    nvboost::TdpRequest req{};
    if (!status && !restore) {
        if (const char* why = nvboost::ParseTdpSet(arg, req)) { o.ks("refused", why); o.send(); return; }
        // The worker must exist before anything changes, or a forgotten request would never expire.
        if (!EnsureTdpWorker()) { o.ks("refused", "could not start the nv_perf_tdp restore worker"); o.send(); return; }
    }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    uint32_t hc, hs; BoostClientPair(hc, hs);
    o.ks("client", g_gr.up ? "scrub" : "internal");
    if (restore) {
        o.ks("mode", "restore");
        o.kd("failures", TdpRestoreLocked(api, hc, hs, &o));
    } else if (!status) {
        o.ks("mode", "set");
        o.ks("tdp_client", nvboost::TdpClientName(req.client)); o.ks("action", nvboost::TdpActionName(req.action));
        o.ks("vpstate", nvboost::TdpVpstateName(req.vpstate)); o.kd("seconds", req.seconds); o.ks("effect", nvboost::TdpActionEffect(req.action));
        uint32_t before = 0, before_st = 0;
        const bool before_ok = TdpGet(api, hc, hs, req.client, before, before_st);
        o.kb("before_ok", before_ok); o.kh("before_rm_status", before_st); if (before_ok) o.ks("before", nvboost::TdpActionName(before));
        nvboost::RatedTdpControl t = nvboost::EncodeTdpSet(req);
        const bool ok = api.Control(hc, hs, nvboost::kRatedTdpSetControl, &t, sizeof(t));
        const uint32_t st = api.status;
        o.kb("set_ok", ok); o.kh("rm_status", st);
        uint32_t after = 0, after_st = 0;
        const bool after_ok = TdpGet(api, hc, hs, req.client, after, after_st);
        o.kb("after_ok", after_ok); o.kh("after_rm_status", after_st); if (after_ok) o.ks("after", nvboost::TdpActionName(after));
        // Recorded if RM took it, or if the readback moved anyway, so restore can undo it.
        if (ok || (after_ok && before_ok && after != before)) g_tdpUndo.Note(req.client, before_ok, before, req, NowUs() / 1000);
        KPrintf("nv-gsp: perf tdp %s %s %s %us: %s (rm 0x%x)\n", nvboost::TdpClientName(req.client), nvboost::TdpActionName(req.action),
                nvboost::TdpVpstateName(req.vpstate), req.seconds, ok ? "ok" : "FAILED", st);
    } else o.ks("mode", "status");
    o.k("clients"); o.raw("[");
    for (uint32_t cl = 0; cl < nvboost::kTdpClientCount; ++cl) {
        uint32_t in = 0, st = 0;
        const bool ok = TdpGet(api, hc, hs, cl, in, st);
        if (cl) o.raw(",");
        OutTdpClient(o, cl, ok, st, in);
    }
    o.raw("]");
    uint32_t pstate = 0;
    const bool pok = api.Control(hc, hs, nvboost::kCurrentPstate, &pstate, sizeof(pstate));
    o.kb("pstate_ok", pok); o.kh("pstate_mask", pstate);
    NvAuxRelease(lock);
    OutTdpRestoreIn(o);
    o.ks("note", "arbitration: the highest-priority client (rm, war, global, os, profile) whose action is not default wins; "
                 "clocks are only measurable with brook-gpu-clock-probe");
    o.send();
}
void PerfBoostVerb(nvboost::BoostRequest request, uint32_t seconds) {
    Out o; o.raw("{\"nv_gsp\":\"perf boost\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_gr.up) { o.ks("refused", "needs GSP-RM and `gr golden` this boot"); o.send(); return; }
    const nvboost::BoostParams b0 = nvboost::EncodeBoost(request, seconds);
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    const uint32_t hc = g_gr.scrub.base, hs = g_gr.scrub.base + grh::kSubdevice;   // the client `perf boost public` and `perf hold` use
    nvboost::BoostParams b = b0;
    const bool ok = api.Control(hc, hs, nvboost::kPerfBoost, &b, sizeof(b));
    const uint32_t st = api.status;
    uint32_t pstate = 0;
    const bool pok = api.Control(hc, hs, nvboost::kCurrentPstate, &pstate, sizeof(pstate));
    NvAuxRelease(lock);
    o.ks("request", request == nvboost::BoostRequest::Cuda ? "cuda" : request == nvboost::BoostRequest::CudaClear ? "cuda clear" : "public clear");
    o.kh("flags", b0.flags); o.kd("duration_s", b0.duration); o.kb("ok", ok); o.kh("rm_status", st);
    o.kb("pstate_ok", pok); o.kh("pstate_mask", pstate);   // immediate: the pstate change follows in ~1-5 s
    o.ks("perf_hold", nvperfhold::ModeName(g_perfHold.mode()));
    if (request == nvboost::BoostRequest::PublicClear && g_perfHold.mode() != nvperfhold::Mode::Off)
        o.ks("note", "perf hold is on and re-sends BOOST_TO_MAX within a second; `perf hold off` first to measure without it");
    KPrintf("nv-gsp: perf boost %s flags 0x%x %us: %s (rm 0x%x)\n", request == nvboost::BoostRequest::Cuda ? "cuda" : "clear",
            b0.flags, b0.duration, ok ? "ok" : "FAILED", st);
    o.send();
}
void GrVerb(int mode) {   // 1 golden, 2 off, 0 status
    Out o; o.raw("{\"nv_gsp\":\"gr\"");
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (mode == 1) {
        if (!c || !g_rmRunning || !g_staticValid) { o.ks("refused", "GSP-RM is not running this boot"); o.send(); return; }
        if (g_grTried) { o.ks("refused", "gr golden already ran this boot"); o.send(); return; }
        if (!g_vramLayoutReady) { o.ks("refused", "no validated GR VRAM arena"); o.send(); return; }
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        if (!g_zcullCtxOwners.MayReset(false)) {
            NvAuxRelease(lock);
            o.ks("refused", "zcull context owners require terminal RM shutdown");
            o.send(); return;
        }
        g_grTried = true;
        Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
        RmWait wait; g_rm->wait_deadline_us = NowUs() + 10000000;
        GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
        alignas(8) static uint8_t scratch[kRmApiBuf];
        LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
        auto sysalloc = [](uint32_t bytes, M2Sys* m) { return MthdbufAlloc(bytes, m); };   // golden/scrubber method buffers
        const uint64_t t0 = NowUs();
        KPrintf("nv-gsp: GR golden context + scrubber starting\n");
        g_grLast = RunGrGolden(g_bus, *c, vio, api, g_static, g_vramLayout.gr.lo, g_vramLayout.gr.hi, sysalloc, g_gr);
        const uint64_t us = NowUs() - t0;
        pr.Restore();
        NvAuxRelease(lock);
        o.kd("run_us", us);
        KPrintf("nv-gsp: GR %s at %s (rm 0x%x): golden %d scrubber %d, %lu us\n", g_grLast.status, g_grLast.stage,
                g_grLast.rm_status, g_grLast.golden_ok ? 1 : 0, g_grLast.scrubber_ok ? 1 : 0, (unsigned long)us);
    } else if (mode == 2) {
        bool refused = false;
        const uint32_t freed = GrStopLive(false, &refused);
        if (refused) o.ks("refused", "zcull context owners require terminal RM shutdown");
        else o.kd("freed", freed);
    } else if (mode == 3 || mode == 5 || mode == 6 || mode == 7) {   // step 3: user GR channel, TURING_A clears of a 3840x2160 A8R8G8B8 target (5: block-linear)
        if (!c || !g_rmRunning || !g_gr.up) { o.ks("refused", "needs GSP-RM and `gr golden` this boot"); o.send(); return; }
        static uint32_t runs = 0;
        if (runs >= 16) { o.ks("refused", "gr clear ran 16 times this boot"); o.send(); return; }
        ++runs;
        GrClearPlan pl;
        pl.block_linear = mode == 5;
        if (mode == 6) pl.hold_ms = 3000;                     // gr clear hold: work, then 3 s alive
        if (mode == 7) { pl.hold_ms = 3000; pl.no_work = true; }   // gr idle: no work, 3 s alive
        auto sys = [](M2Sys* m, uint32_t bytes) { DmaRegion d; if (!RmAlloc(bytes, &d)) return false;
            m->cpu = d.cpu; m->bus = d.bus; m->bytes = d.bytes; return true; };
        if (!sys(&pl.gpfifo, 0x1000) || !sys(&pl.push, 0x1000) || !sys(&pl.sem, 0x1000) || !MthdbufAlloc(g_gr.mthdbuf_size, &pl.mthdbuf)) {
            o.ks("refused", "no sysmem"); o.send(); return; }
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
        RmWait wait; g_rm->wait_deadline_us = NowUs() + 10000000;
        GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
        alignas(8) static uint8_t scratch[kRmApiBuf];
        LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
        struct ClearSync { GrClearPlan& p; void operator()() { FlushRange(p.gpfifo.cpu, 0x1000); FlushRange(p.push.cpu, 0x1000); } } cs{pl};
        GrClearResult cr;
        const uint64_t t0 = NowUs();
        const GrResult g = RunGrClear(g_bus, *c, vio, api, g_gr, pl, cs, [] { __asm__ volatile("pause"); }, cr);
        pr.Restore();
        NvAuxRelease(lock);
        o.kd("run_us", NowUs() - t0);
        o.k("clear"); o.raw("{"); o.ks("layout", pl.block_linear ? "block-linear" : "pitch"); o.kd("hold_ms", pl.hold_ms);
        o.kb("no_work", pl.no_work); o.kh("mthdbuf_bus", pl.mthdbuf.bus); o.kh("mthdbuf_size", g_gr.mthdbuf_size); o.kd("events_total", g.ev.total); o.ks("stage", g.stage); o.ks("status", g.status); o.kh("rm_status", g.rm_status);
        o.kh("rt_vram", cr.rt_vram); o.kh("token", cr.token); o.kb("first_ok", cr.first_ok); o.kb("verify_ok", cr.verify_ok);
        o.kh("sample_got", cr.sample_got); o.kh("sample_want", cr.sample_want); o.kd("first_us", cr.first_us);
        o.kd("best_us", cr.best_us); o.kd("avg_us", cr.n ? cr.sum_us / cr.n : 0); o.kd("n", cr.n); o.kd("bytes", cr.bytes);
        o.kd("mb_per_s", cr.best_us ? cr.bytes / cr.best_us : 0); o.kd("events_rc", cr.events_rc); o.kd("events_mmu", cr.events_mmu);
        o.kd("allocated", g.allocated); o.kd("freed", g.freed); o.raw("}");
        KPrintf("nv-gsp: GR clear (%s) %s at %s: first %d verify %d best %u us\n", pl.block_linear ? "bl" : "pitch", g.status,
                g.stage, cr.first_ok ? 1 : 0, cr.verify_ok ? 1 : 0, cr.best_us);
    } else if (mode == 4) {   // step 4: TURING_COMPUTE_A dispatch of the NAK-compiled kernel (nak_m4_kernel.h)
        if (!c || !g_rmRunning || !g_gr.up) { o.ks("refused", "needs GSP-RM and `gr golden` this boot"); o.send(); return; }
        static bool tried = false;
        if (tried) { o.ks("refused", "gr compute already ran this boot"); o.send(); return; }
        tried = true;
        GrClearPlan pl;
        auto sys = [](M2Sys* m, uint32_t bytes) { DmaRegion d; if (!RmAlloc(bytes, &d)) return false;
            m->cpu = d.cpu; m->bus = d.bus; m->bytes = d.bytes; return true; };
        if (!sys(&pl.gpfifo, 0x1000) || !sys(&pl.push, 0x1000) || !sys(&pl.sem, 0x1000) || !MthdbufAlloc(g_gr.mthdbuf_size, &pl.mthdbuf)) {
            o.ks("refused", "no sysmem"); o.send(); return; }
        namespace nk = nak_m4;
        const GrComputeKernel k{nk::kCode, uint32_t(sizeof(nk::kCode) / 4), nk::kQmd, uint32_t(sizeof(nk::kQmd) / 4),
                                nk::kShaderVa, nk::kCb0Va, nk::kInvocations, nk::kLocalSize, nk::kStoreValue};
        const uint32_t invocations = nk::kInvocations - nk::kLocalSize / 2 - 3;   // a partial last block: tests the OOB exit
        NvAuxLock* lock = NvAuxSharedLock();
        NvAuxAcquire(lock);
        Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
        RmWait wait; g_rm->wait_deadline_us = NowUs() + 10000000;
        GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
        alignas(8) static uint8_t scratch[kRmApiBuf];
        LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
        struct CSync { GrClearPlan& p; void operator()() { FlushRange(p.gpfifo.cpu, 0x1000); FlushRange(p.push.cpu, 0x1000); } } cs{pl};
        GrComputeResult cr;
        const uint64_t t0 = NowUs();
        const GrResult g = RunGrCompute(g_bus, *c, vio, api, g_gr, pl, k, invocations, cs, [] { __asm__ volatile("pause"); }, cr);
        pr.Restore();
        NvAuxRelease(lock);
        o.kd("run_us", NowUs() - t0);
        o.k("compute"); o.raw("{"); o.ks("stage", g.stage); o.ks("status", g.status); o.kh("rm_status", g.rm_status);
        o.kh("block_vram", cr.block_vram); o.kh("token", cr.token); o.kd("code_words", k.code_words);
        o.kd("invocations", cr.invocations); o.kd("threads", cr.threads); o.kb("first_ok", cr.first_ok); o.kb("verify_ok", cr.verify_ok);
        o.kd("bad_index", cr.bad_index); o.kh("bad_got", cr.bad_got); o.kh("bad_want", cr.bad_want);
        o.kd("first_us", cr.first_us); o.kd("best_us", cr.best_us); o.kd("avg_us", cr.n ? cr.sum_us / cr.n : 0); o.kd("n", cr.n);
        o.kd("events_rc", cr.events_rc); o.kd("events_mmu", cr.events_mmu);
        o.kd("allocated", g.allocated); o.kd("freed", g.freed); o.raw("}");
        KPrintf("nv-gsp: GR compute %s at %s: first %d verify %d best %u us\n", g.status, g.stage, cr.first_ok ? 1 : 0,
                cr.verify_ok ? 1 : 0, cr.best_us);
    }
    o.kb("up", g_gr.up);
    GrJson(o, g_grLast);
    o.send();
}

}  // namespace


namespace {
// ------------------------------------------------------------- M5: renderD130 live backend
// nv_drm_core.h's Backend on GSP-RM: one client + external VAS per file (GrCtx::OpenVas), GR0
// channels in it (GrCtx::ChannelInVas + non-golden PROMOTE_CTX + engine objects), 4 KiB PTEs
// through GmmuBuilder over PRAMIN with an MMU invalidate per batch, VRAM BOs from a heap above
// Brook's fixed users, GART BOs as contiguous pinned pages. Every call runs under the nv-aux lock.
namespace nvd {
// kMaxVas: one VAS per renderD130 file that ran VM_INIT. 16 ran out on 2 Dec (int30h trial:
// glamor Xwayland holds several, and every Wine/DXVK process creates devices while it probes),
// so 64. What bounds it: RM client handles kClientBase + vas * 0x400 stay far below
// RS_CLIENT_HANDLE_MAX (client index < 0x100000); an empty VAS costs 8 GR-arena table pages
// (32 KiB of the 512 MiB arena); arena owner ids 1..kMaxVas and kChanOwner.. must fit a uint8_t
// below PageOwners::kFree; nv_drm.cpp's open-file table (kMaxFiles) must not be smaller.
// Channels (kMaxChans) and their chids are unchanged: an extra VAS has no channel until NVK
// creates one, and channel exhaustion is its own error.
constexpr uint32_t kMaxVas = 64, kMaxChans = kRenderChanSlots, kChidFirst = 8, kChidCount = 56;
constexpr uint32_t kClientBase = 0xc1d20000;            // + vas * 0x400
constexpr uint64_t kCtxVa = nvdrm::kKernelVaBase;
constexpr uint64_t kRingVa = 0x0000009000000000ull;     // per channel: gpfifo, kernel push, semaphore
struct Vas {
    bool used = false;
    bool needs_membar = false;
    bool gart_retire_uncertain = false;
    zcull::VasLifetime zcull_lifetime;
    uint32_t pid = 0;
    GrScope s;
    VmPageWrites pending, installed;
    uint64_t sys_pending = 0, sys_installed = 0;
};
VmPageWrites g_pageWrites;
uint64_t g_sysPageWrites = 0;
struct Chan {
    bool used = false, scheduled = false; uint32_t vas = 0, chid = 0, gp = 0, token = 0;
    GrScope s; M2Sys gpfifo, kpush, sem, mthdbuf; uint64_t va = 0;
    CachedSubmitFence cached_fence;
    zcull::Context zcull_ctx;
    // Glass (the desktop renderer's channel): GPU begin/end stamps per job
    // (nv_glass_sched.h). stamp_done is the last seqno harvested; both it and
    // stamp_primed are guarded by g_gpuStatsLock.
    bool glass = false, stamp_primed = false;
    M2Sys stamp;
    uint32_t stamp_done = 0;
};
Vas g_vas[kMaxVas];
Chan g_chan[kMaxChans];
nvdrm::SlotTable<kMaxVas> g_vasSlots;    // slot ownership (create/destroy race, nv_drm_slots.h)
nvdrm::SlotTable<kMaxChans> g_chanSlots;
uint64_t g_vasSlotFailures = 0;
uint32_t g_vasLive = 0, g_vasPeak = 0;   // VASes published now / most at once this boot (nv-gsp mem)
uint32_t g_grce = 0;                  // GR runlist copy engine (RM engine type), from the device info table
uint32_t g_rcGrCe = 0;                // Same namespace as GR, only with a known runlist (under AUX).
volatile bool g_minObjects = false;   // `nv-gsp drm minobj on`: only TURING_A + COMPUTE_A on channels (Xid 62 A/B)
// GR arena reuse (nv_vram_recycle.h): owner ids 1..kMaxVas for a VAS (its GMMU tables),
// kChanOwner + slot for a channel (instance block, USERD, context buffers). Set only inside an
// NvdWithRm body (under the nv-aux lock) by Own; golden/scrubber allocations stay untracked.
constexpr uint8_t kChanOwner = 1 + kMaxVas;
static_assert(kChanOwner + kMaxChans < 0xff, "arena owner ids: VAS 1..kMaxVas, channels kChanOwner.., kFree = 0xff");
nvdrm::PageOwners<uint32_t(kGrArenaBytes / 0x1000)> g_owners;
uint8_t g_ownPt = 0, g_ownObj = 0;
struct Own { Own(uint32_t pt, uint32_t obj) { g_ownPt = uint8_t(pt); g_ownObj = uint8_t(obj); } ~Own() { g_ownPt = g_ownObj = 0; } };
// Host copies of the render VAS table pages (nv_pt_shadow.h): VM_BIND reads them instead of
// PRAMIN. All use is under the nv-aux lock. /etc/nv-drm-no-pt-shadow or `nv-gsp vm shadow off`
// turns it off; `nv-gsp vm shadow verify` compares every copy with the device.
uint64_t* g_ptShadowSlots[kGrArenaBytes / 0x1000];
const PtShadowHooks g_ptShadowHooks{nullptr,
    [](void*) -> void* {
        const PhysicalAddress p = PmmAllocPage(MemTag::Device, KernelPid);
        return p ? reinterpret_cast<void*>(PhysToVirt(p).raw()) : nullptr; },
    [](void*, void* page) { PmmFreePage(VirtToPhys(VirtualAddress(reinterpret_cast<uint64_t>(page)))); }};
PtShadow g_ptShadow;
// Releases an owner's arena pages for reuse; their table copies go with them.
uint32_t ReleaseOwner(uint8_t owner) {
    if (owner != g_owners.kUntracked && owner != g_owners.kFree)
        for (uint32_t i = 0; i < uint32_t(kGrArenaBytes / 0x1000); ++i)
            if (g_owners.own[i] == owner) g_ptShadow.Forget(g_owners.lo + uint64_t(i) * 0x1000);
    return g_owners.Release(owner);
}
const VramArenaHooks g_arenaHooks{nullptr,
    [](void*, uint64_t bytes, uint64_t align, uint64_t* out) { return (g_ownPt || g_ownObj) && g_owners.Take(bytes, align, out); },
    // Every allocation from the arena passes here, so a reused page never keeps an old copy.
    [](void*, bool pt, uint64_t a, uint64_t bytes) { g_ptShadow.Forget(a, bytes); g_owners.Note(pt ? g_ownPt : g_ownObj, a, bytes); }};
}  // namespace nvd

void NvdPageStats() {
    Out o;
    o.raw("{\"nv_gsp\":\"vm_pages\"");
    o.kb("cumulative", true);   // leaf writes since boot; the live state is `vm census`
    o.kb("experiment", g_nvdPageExperiment);
    o.kd("max_page_bytes", 1ull << g_nvdPageShift);
    o.kd("vram_4k_leaves", __atomic_load_n(&nvd::g_pageWrites.small, __ATOMIC_RELAXED));
    o.kd("vram_64k_leaves", __atomic_load_n(&nvd::g_pageWrites.big, __ATOMIC_RELAXED));
    o.kd("vram_2m_leaves", __atomic_load_n(&nvd::g_pageWrites.huge, __ATOMIC_RELAXED));
    o.kd("gart_4k_leaves", __atomic_load_n(&nvd::g_sysPageWrites, __ATOMIC_RELAXED));
    o.kd("split_64k", __atomic_load_n(&nvd::g_pageWrites.split_big, __ATOMIC_RELAXED));
    o.kd("split_2m", __atomic_load_n(&nvd::g_pageWrites.split_huge, __ATOMIC_RELAXED));
    o.kb("compression", g_nvdCompression);
    o.ks("compression_status", g_nvdCompressionWhy);
    if (g_nvdCompressionIn.rm_ok) {
        const auto& rm = g_nvdCompressionIn.rm;
        o.kb("rm_comptag_1to1", rm.bOneToOneComptagLineAllocation);
        o.kb("rm_compbit_backing", !rm.bDisableCompbitBacking);
        o.kd("rm_compr_page_bytes", rm.comprPageSize);
    }
    o.kd("compressed_leaves", __atomic_load_n(&nvd::g_pageWrites.compressed, __ATOMIC_RELAXED));
    o.kd("compression_demoted", __atomic_load_n(&nvd::g_pageWrites.demoted, __ATOMIC_RELAXED));
    o.kd("split_compressed", __atomic_load_n(&nvd::g_pageWrites.split_compressed, __ATOMIC_RELAXED));
    o.kd("l2_flushes", __atomic_load_n(&g_nvdL2Flushes, __ATOMIC_RELAXED));
    o.kd("l2_flush_timeouts", __atomic_load_n(&g_nvdL2FlushTimeouts, __ATOMIC_RELAXED));
    o.send();
}

// `nv-gsp vm census [pid]`: live leaf sizes from nv-drm's mapping lists (nv_drm_page_census.h),
// predicted for the ranges as mapped now (partial-unmap remnants, `split_bytes`, may really be
// on 4 KiB). No pid: a row per process, largest first. With a pid: its VRAM mappings by size
// class and the largest that still have 4 KiB bytes, with the cause.
void CensusCauses(Out& o, const nvdrm::CensusTotals& t, bool big) {
    o.k("c4k"); o.raw("{");
    for (uint32_t i = 0; i < nvgsp::kC4Count; ++i) if (i != nvgsp::kC4Gart) o.kd(nvgsp::kPageCause4k[i], t.pages.c4k[i]);
    o.raw("}");
    if (!big) return;
    o.k("c64k"); o.raw("{");
    for (uint32_t i = 0; i < nvgsp::kC64Count; ++i) o.kd(nvgsp::kPageCause64k[i], t.pages.c64k[i]);
    o.raw("}");
}
void CensusBytes(Out& o, const nvdrm::CensusTotals& t) {
    o.kd("vram_4k", t.Vram4k()); o.kd("vram_64k", t.pages.b64k); o.kd("vram_2m", t.pages.b2m);
    o.kd("gart", t.gart); o.kd("maps", t.maps); o.kd("sparse_bytes", t.sparse); o.kd("split_bytes", t.split);
    if (t.approx) o.kd("approx", t.approx);
    o.kd("compressed_bytes", t.compressed); o.kd("compressed_maps", t.compressed_maps);
    // VRAM bytes per PTE kind, nonzero kinds only ("9": generic compressible, "11": Z16, ...).
    o.k("kinds"); o.raw("{");
    bool first = true;
    for (uint32_t k = 0; k < nvdrm::CensusTotals::kKinds; ++k) {
        if (!t.kind_bytes[k]) continue;
        char key[4] = {};
        key[0] = char(k >= 10 ? '1' : '0' + k);
        if (k >= 10) key[1] = char('0' + k - 10);
        if (!first) o.raw(",");
        first = false;
        o.raw("\""); o.raw(key); o.raw("\":"); o.dec(t.kind_bytes[k]);
    }
    if (t.kind_other) { if (!first) o.raw(","); o.raw("\"other\":"); o.dec(t.kind_other); }
    o.raw("}");
}
void CensusComm(Out& o, uint32_t pid) {
    char comm[16] = {};
    if (Process* p = pid ? ProcessFindByPid(uint16_t(pid)) : nullptr)
        for (uint32_t k = 0; k + 1 < sizeof(comm) && k < sizeof(p->comm) && p->comm[k] && p->comm[k] != '"' && p->comm[k] != '\\'; ++k) comm[k] = p->comm[k];
    o.ks("comm", comm);
}
struct CensusRow { uint32_t pid, files; nvdrm::CensusTotals t; };
BROOK_CONSTINIT NvDrmCensusFile g_censusFiles[32]{};   // verbs are serialised (g_busy)
nvdrm::CensusDetail g_censusDetail;
BROOK_CONSTINIT CensusRow g_censusRows[32]{};
void CensusBarOwner(Out& o, uint32_t pid) {
    constexpr uint32_t cap = 8;
    nvdrm::MemoryOwnerSnapshot owners[cap];
    uint64_t bytes = 0, overflows = 0;
    for (uint32_t offset = 0;; offset += cap) {
        const uint32_t total = NvDrmMemoryOwners(owners, cap, offset, pid);
        for (uint32_t i = 0; i < cap && offset + i < total; ++i) {
            bytes += owners[i].counters.bar_pool_bytes;
            overflows += owners[i].counters.bar_overflows;
        }
        if (total <= offset + cap) break;
    }
    o.kd("owner_bar_bytes", bytes);
    o.kd("owner_bar_overflows", overflows);
}
void NvdPageCensusVerb(const char* arg) {
    uint32_t pid = 0;
    const char* p = arg;
    while (*p >= '0' && *p <= '9' && pid < 1000000) pid = pid * 10 + uint32_t(*p++ - '0');
    if (*p || (arg[0] && !pid)) { DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"vm census expects an optional decimal pid\"}\n"); return; }
    NvDrmCensusFile* const files = g_censusFiles;
    nvdrm::CensusDetail& detail = g_censusDetail;
    detail = nvdrm::CensusDetail{};
    const uint64_t t0 = NowUs();
    const uint32_t n = NvDrmPageCensus(files, 32, pid, pid ? &detail : nullptr);
    const uint64_t walk_us = NowUs() - t0;
    CensusRow* const rows = g_censusRows;
    uint32_t nrows = 0, busy = 0, nfiles = 0;
    uint64_t hold_max = 0;
    nvdrm::CensusTotals all;
    for (uint32_t i = 0; i < n; ++i) {
        if (files[i].busy) { ++busy; continue; }
        ++nfiles; all.Add(files[i].t);
        if (files[i].hold_us > hold_max) hold_max = files[i].hold_us;
        uint32_t r = 0;
        while (r < nrows && rows[r].pid != files[i].pid) ++r;
        if (r == nrows) rows[nrows++] = CensusRow{files[i].pid, 0, {}};
        rows[r].t.Add(files[i].t); ++rows[r].files;
    }
    auto total = [](const nvdrm::CensusTotals& t) { return t.pages.b4k + t.pages.b64k + t.pages.b2m; };
    for (uint32_t i = 1; i < nrows; ++i)
        for (uint32_t j = i; j && total(rows[j - 1].t) < total(rows[j].t); --j) { const CensusRow x = rows[j]; rows[j] = rows[j - 1]; rows[j - 1] = x; }
    Out o;
    o.raw("{\"nv_gsp\":\"vm_census\"");
    o.kb("cumulative", false);
    nvdrm::MemoryStats memory{};
    if (NvdMemoryStats(nullptr, &memory)) {
        o.kd("bar_bytes", memory.visible_bytes);
        o.kd("bar_free_bytes", memory.visible_free_bytes);
    }
    o.kd("max_page_bytes", 1ull << g_nvdPageShift);
    o.kd("files", nfiles); o.kd("busy", busy); o.kd("hold_us_max", hold_max); o.kd("walk_us", walk_us);
    if (pid) {
        o.kd("pid", pid); CensusComm(o, pid); CensusBarOwner(o, pid);
        CensusBytes(o, all); CensusCauses(o, all, true);
        o.k("classes"); o.raw("[");
        for (uint32_t i = 0; i < nvdrm::kCensusClasses; ++i) {
            const auto& c = detail.cls[i];
            o.raw(i ? ",{" : "{"); o.ks("class", nvdrm::kCensusClassName[i]); o.kd("bytes", c.bytes); o.kd("count", c.count); o.kd("b4k", c.b4k); o.raw("}");
        }
        o.raw("]"); o.k("top4k"); o.raw("[");
        for (uint32_t i = 0; i < detail.ntop; ++i) {
            const auto& r = detail.top[i];
            o.raw(i ? ",{" : "{"); o.kh("va", r.va); o.kd("bytes", r.bytes); o.kd("b4k", r.b4k); o.kd("bo_size", r.bo_size);
            o.kh("bo_offset", r.bo_offset); o.kd("kind", r.kind); o.kb("in_sparse", r.in_sparse); o.kb("split", r.split);
            o.ks("cause", nvgsp::kPageCause4k[r.cause]); o.raw("}");
        }
        o.raw("]");
    } else {
        o.k("total"); o.raw("{"); CensusBytes(o, all); CensusCauses(o, all, true); o.raw("}");
        constexpr uint32_t kShown = 10;
        o.k("procs"); o.raw("[");
        for (uint32_t i = 0; i < nrows && i < kShown; ++i) {
            o.raw(i ? ",{" : "{"); o.kd("pid", rows[i].pid); CensusComm(o, rows[i].pid); o.kd("files", rows[i].files);
            CensusBytes(o, rows[i].t); CensusCauses(o, rows[i].t, false);
            CensusBarOwner(o, rows[i].pid); o.raw("}");
        }
        o.raw("]"); o.kd("omitted", nrows > kShown ? nrows - kShown : 0);
    }
    o.send();
}

template <class F> bool NvdWithRm(const char* what, F f, NvAuxLockSite* lockSite = nullptr);
// `nv-gsp vm shadow [on|off|verify]`: counters, the switch, and a device comparison of every copy
// (64 pages per lock hold, so the display keeps its turns).
void NvdPtShadowVerb(const char* arg) {
    auto& sh = nvd::g_ptShadow;
    NvAuxLock* lock = NvAuxSharedLock();
    uint64_t bad = 0, pages = 0, bad_addr = 0, bad_shadow = 0, bad_device = 0;
    bool verified = false, verify_ok = true;
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
        NvAuxAcquire(lock);
        sh.enabled = arg[1] == 'n';
        if (!sh.enabled) sh.Clear();   // copies made before a later `on` start from fresh table pages only
        NvAuxRelease(lock);
    } else if (!strcmp(arg, "verify")) {
        verified = true;
        for (uint32_t cursor = 0; verify_ok && sh.ready() && cursor < uint32_t(kGrArenaBytes / 0x1000);) {
            verify_ok = NvdWithRm("page-table shadow verify", [&](auto&, auto& vio, const ChipOps&) {
                uint32_t checked = 0; uint64_t a = 0, s = 0, d = 0;
                const uint32_t n = sh.Verify(
                    [&](uint64_t at) { return vio.rd32(at) | (uint64_t(vio.rd32(at + 4)) << 32); },
                    &cursor, 64, &checked, &a, &s, &d);
                if (n && !bad) { bad_addr = a; bad_shadow = s; bad_device = d; }
                bad += n; pages += checked;
                return true;
            });
        }
        if (bad) KPrintf("nv-drm: page-table shadow MISMATCH entries=%lu first=%lx shadow=%lx device=%lx\n",
                         (unsigned long)bad, (unsigned long)bad_addr, (unsigned long)bad_shadow, (unsigned long)bad_device);
    } else if (*arg) {
        DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"vm shadow expects on, off or verify\"}\n");
        return;
    }
    NvAuxAcquire(lock);
    const PtShadowStats st = sh.stats;
    const bool enabled = sh.enabled, ready = sh.ready();
    NvAuxRelease(lock);
    Out o;
    o.raw("{\"nv_gsp\":\"vm_shadow\"");
    o.kb("ready", ready); o.kb("enabled", enabled);
    o.kd("pages", st.pages); o.kd("peak_pages", st.peak_pages);
    o.kd("read_hits", st.hits); o.kd("read_misses", st.misses);
    o.kd("writes", st.writes); o.kd("reloads", st.reloads); o.kd("alloc_failures", st.alloc_failures);
    if (verified) {
        o.kb("verify_complete", verify_ok); o.kd("verify_pages", pages); o.kd("verify_bad_entries", bad);
        if (bad) { o.kh("bad_addr", bad_addr); o.kh("bad_shadow", bad_shadow); o.kh("bad_device", bad_device); }
    }
    o.send();
}

template <class F> bool NvdWithRm(const char* what, F f, NvAuxLockSite* lockSite) {
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || g_finiDone || !g_vramLayoutReady) return false;
    NvAuxLock* lock = NvAuxSharedLock();
    if (lockSite) NvAuxAcquireAt(lock, *lockSite);
    else NvAuxAcquire(lock);
    if (!g_rmRunning || g_finiDone || !g_vramLayoutReady || !g_zcullTransport.MayIssue()) {
        NvAuxRelease(lock);
        return false;
    }
    // GrStopLive guards the normal in-boot stop. Refuse regolden even
    // if another path has marked GR down: it would reset the arena ledger.
    if (!g_gr.up && !g_zcullCtxOwners.MayReset(false)) {
        NvAuxRelease(lock);
        KPrintf("nv-drm: GR regolden refused with retained zcull context owners\n");
        return false;
    }
    g_bus.praminOperation = what;
    Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
    RmWait wait; g_rm->wait_deadline_us = NowUs() + 5000000;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    GrResult r;
    bool ok = true;
    if (!g_gr.up) {   // first use: golden context + scrubber (as `gr golden`), which also sets the GR arena
        auto sysalloc = [](uint32_t bytes, M2Sys* m) { return MthdbufAlloc(bytes, m); };   // golden/scrubber method buffers
        g_grTried = true;
        g_grLast = RunGrGolden(g_bus, *c, vio, api, g_static, g_vramLayout.gr.lo, g_vramLayout.gr.hi, sysalloc, g_gr);
        ok = g_gr.up;
        if (!ok) KPrintf("nv-drm: GR golden failed: %s at %s\n", g_grLast.status, g_grLast.stage);
    }
    if (ok && g_gr.arena.hooks != &nvd::g_arenaHooks) {   // reuse released VAS/channel memory from here on
        nvd::g_owners.Init(g_gr.arena.lo); g_gr.arena.hooks = &nvd::g_arenaHooks;
        nvd::g_ptShadow.Init(g_gr.arena.lo, nvd::g_ptShadowSlots, uint32_t(kGrArenaBytes / 0x1000), &nvd::g_ptShadowHooks);
        if (MarkerSet("/etc/nv-drm-no-pt-shadow")) nvd::g_ptShadow.enabled = false;
        KPrintf("nv-drm: page-table shadow %s\n", nvd::g_ptShadow.enabled ? "on" : "off (marker)");
    }
    if (ok) {
        GrCtx<Bar0Bus, LiveRmApi, PraminIo> x{g_bus, api, vio, *c, g_gr.arena, r};
        if (nvd::g_ptShadow.ready()) x.pt_shadow = &nvd::g_ptShadow;
        // Failures only (28 Nov): per-object successes filled the 512-line log during games.
        x.trace = [](const char* w, uint32_t h, uint32_t cls, uint32_t st) {
            if (st) KPrintf("nv-drm: rm %s %x class %x -> %x at %lu ms\n", w, h, cls, st, (unsigned long)(NowUs() / 1000)); };
        ok = f(x, vio, *c);
        if (!ok) {   // rm 0 with a queue error = the RPC itself failed (timeout, RPC error), not RM refusing
            static const char* const qn[] = {"ok", "timeout", "too-big", "bad-element", "bad-checksum", "not-continuation", "overflow", "rpc-error"};
            const uint32_t qi = uint32_t(r.q);
            KPrintf("nv-drm: %s failed: %s (rm 0x%x, queue %s, rpc_result 0x%x)\n", what, r.status, r.rm_status,
                    qi < 8 ? qn[qi] : "?", r.rpc_result);
        }
    }
    pr.Restore();
    g_bus.praminOperation = nullptr;
    NvAuxRelease(lock);
    return ok;
}
const char* NvdMmuInvalidate(const ChipOps& c, uint32_t vas, bool teardown = false) {
    auto& v = nvd::g_vas[vas];
    const bool downgrade = teardown || v.needs_membar;
    // Bound the time NV display shares this lock with a failed drain.
    const auto r = RenderMmuInvalidate(g_bus, c, v.s.root, downgrade, 20000);
    if (r.status == MmuStatus::Complete) {
        v.needs_membar = false;
        return nullptr;
    }
    const char* reason = "invalid PDB";
    switch (r.status) {
        case MmuStatus::PriorBusy: reason = "prior invalidate busy"; break;
        case MmuStatus::PriorFramebuffer: reason = "prior framebuffer flush busy"; break;
        case MmuStatus::Framebuffer: reason = "framebuffer flush timeout"; break;
        case MmuStatus::Trigger: reason = "invalidate trigger timeout"; break;
        case MmuStatus::RegisterUnavailable: reason = "MMIO unavailable"; break;
        default: break;
    }
    KPrintf("nv-drm: MMU vas=%u pid=%u pdb=%lx membar=%u teardown=%u %s reg=%x us=%lu\n",
            vas, v.pid, (unsigned long)v.s.root, unsigned(downgrade),
            unsigned(teardown), reason, r.word, (unsigned long)r.elapsed_us);
    return reason;
}
NvdRcLifetimes::Ticket NvdObserveRmRc(const uint8_t* payload, uint32_t len) {
    return g_renderRc.CaptureRmRc(payload, len, nvd::kChidFirst, nvd::g_rcGrCe);
}

nvdrm::VramHeap g_visibleHeap;
IrqSpinLock g_visibleLock{};
struct VisibleBo {
    uint64_t vram, bytes;
    MappingBacking* life;
};
VisibleBo* g_visibleBos[nvbar1::kStaticBytes / nvdrm::VramHeap::kGranule]{};
VisibleBo* g_apertureBos[kApertureHeapBytes / nvbar1::kSlotBytes]{};
constexpr size_t kVisibleSlots = nvbar1::kBytes / nvbar1::kSlotBytes - 1;
using VisibleSlots = nvbar1::ApertureSlots<kVisibleSlots>;
nvbar1::FaultAperture<kVisibleSlots> g_aperture;
bool g_apertureScratchPoisoned = false;

bool VisibleSlot(uint64_t vram) {
    return vram >= g_visibleHeap.Lo() && vram < g_visibleHeap.Hi() &&
           !(vram & (nvdrm::VramHeap::kGranule - 1));
}
VisibleBo*& VisibleAt(uint64_t vram) {
    const size_t index = (vram - g_visibleHeap.Lo()) / nvdrm::VramHeap::kGranule;
    return g_dynamicBar1 ? g_apertureBos[index] : g_visibleBos[index];
}
volatile uint32_t* VisibleAlias(uint64_t bar1, uint64_t offset) {
    return reinterpret_cast<volatile uint32_t*>(PhysToVirt(PhysicalAddress(bar1 + offset)).raw());
}
void DrainBar1(uint64_t bar1) {
    __asm__ volatile("sfence" ::: "memory");
    // A non-posted read of this BAR follows the CPU's posted writes. The drain
    // word has its own reserved space and never races with userspace.
    (void)*VisibleAlias(bar1, nvbar1::kPoolEnd);
}

// Serialized by the aperture mutex. Only the qualified client range is
// retargeted, through leaves in our separate VRAM page-table arena.
bool RetargetBarSlot(uint64_t barOffset, uint64_t vram) {
    if (barOffset < nvbar1::kPoolBegin || barOffset - nvbar1::kPoolBegin >= nvbar1::kBytes ||
        !VisibleSlot(vram) || (barOffset & (nvbar1::kSlotBytes - 1))) return false;
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const auto* chip = ChipForBoot0(g_bus.rd32(0));
    bool success = false;
    if (chip && g_rmRunning) {
        Pramin<Bar0Bus> pr(g_bus, *chip);
        // Table walk only. GmmuWalk validates the leaf format, then the
        // address check below prevents a write into an RM-owned table.
        struct ReadPt {
            Pramin<Bar0Bus>& pr;
            bool bad = false;
            uint64_t rd64(Aperture aperture, uint64_t address) {
                if (aperture == Aperture::Video) return pr.rd64(address);
                bad = true;
                return 0;
            }
        } pt{pr};
        const auto t = GmmuWalk(pt, *chip->gmmu, g_bar1.pdb, Aperture::Video, barOffset);
        if (!pt.bad && t.ok && t.page_shift == 16 && t.aper == Aperture::Video &&
            t.leaf_table == Aperture::Video && t.leaf_address >= kBar1PtLo &&
            t.leaf_address < g_apertureTableEnd) {
            const auto pte = gmmu::Pte(vram, Aperture::Video);
            pr.wr32(t.leaf_address, 0);
            pr.wr32(t.leaf_address + 4, uint32_t(pte >> 32));
            pr.wr32(t.leaf_address, uint32_t(pte));
            success = pr.rd64(t.leaf_address) == pte &&
                      Bar1FlushInvalidate(g_bus, *chip, g_bar1.pdb, true);
        }
        pr.Restore();
    }
    NvAuxRelease(lock);
    return success;
}

bool RevokeBarSlot(size_t slot, uint64_t bar1) {
    return nvbar1::RevokeBarSlot(g_aperture, g_apertureStats, slot, bar1, [](uint64_t address) {
        if (!ApicMemoryBarrierAllCpus()) return false;
        DrainBar1(address);
        return true;
    });
}

MappingFaultResult VisibleBarFault(Process* actor, AddressSpaceState* space,
                                  const MappingFaultSnapshot& snapshot, uint64_t page, uint32_t access) {
    const auto bar1 = __atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE);
    if (!bar1 || !g_dynamicBar1) return MappingFaultResult::IoError;
    const auto* bo = static_cast<const VisibleBo*>(snapshot.range.backing->object);
    return nvbar1::VisibleBarFault(g_aperture, g_apertureStats, actor, space, snapshot, page, access,
                                  bar1, bo->vram, bo->bytes, RevokeBarSlot, RetargetBarSlot);
}

// Runs only under nv-aux before publishing renderD130. Resolve all leaves
// first, while the aperture still has its identity map.
bool ProgramStaticBar1(uint64_t base) {
    const auto* chip = ChipForBoot0(g_bus.rd32(0));
    if (!chip || !g_apertureTableEnd) return false;
    Pramin<Bar0Bus> pr(g_bus, *chip);
    struct ReadPt {
        Pramin<Bar0Bus>& pr;
        uint64_t rd64(Aperture aperture, uint64_t address) {
            return aperture == Aperture::Video ? pr.rd64(address) : 0;
        }
    } pt{pr};
    static uint64_t leaves[nvbar1::kStaticBytes / nvbar1::kSlotBytes];
    const bool ok = [&] {
        for (uint64_t i = 0; i < sizeof(leaves) / sizeof(*leaves); ++i) {
            const auto offset = nvbar1::StaticBarOffset(i * nvbar1::kSlotBytes);
            const auto t = GmmuWalk(pt, *chip->gmmu, g_bar1.pdb, Aperture::Video, offset);
            if (!t.ok || t.page_shift != 16 || t.aper != Aperture::Video ||
                t.leaf_table != Aperture::Video || t.leaf_address < kBar1PtLo ||
                t.leaf_address >= g_apertureTableEnd ||
                t.pte != gmmu::Pte(offset, Aperture::Video))
                return false;
            leaves[i] = t.leaf_address;
        }
        for (uint64_t i = 0; i < sizeof(leaves) / sizeof(*leaves); ++i) {
            const auto pte = gmmu::Pte(base + i * nvbar1::kSlotBytes, Aperture::Video);
            pr.wr32(leaves[i], 0);
            pr.wr32(leaves[i] + 4, uint32_t(pte >> 32));
            pr.wr32(leaves[i], uint32_t(pte));
            if (pr.rd64(leaves[i]) != pte) return false;
        }
        if (!Bar1FlushInvalidate(g_bus, *chip, g_bar1.pdb, true)) return false;
        uint64_t vram = base;
        for (const auto& w : nvbar1::kStaticWindows) {
            auto* cpu = VisibleAlias(g_bar1Phys, w.begin);
            const uint32_t saved = pr.rd32(vram);
            if (*cpu != saved) return false;
            pr.wr32(vram, ~saved);
            const bool matched = *cpu == ~saved;
            pr.wr32(vram, saved);
            if (!matched) return false;
            vram += w.Size();
        }
        return true;
    }();
    pr.Restore();
    return ok;
}

uint64_t EnableVisibleBar1(bool staticPool, bool requestedAperture) {
#if defined(BROOK_NV_DISPLAY)
    if (!VmmNvBar1WriteCombining(g_bar1Phys) ||
        (staticPool && !VmmNvStaticBar1Ready(g_bar1Phys))) {
        KPrintf("nv-drm: BAR1 unavailable: CPU WC aliases not qualified\n");
        return 0;
    }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool layout = staticPool ? NvDispStaticBar1Fits(g_bar1Phys) :
                                      NvDispBar1PoolFits(g_bar1Phys);
    const bool identity = g_bar1Mapped && g_bar1.ok() && g_bar1.invalidated &&
                          g_bar1.probes == 3 && g_bar1.probes_equal == 3;
    const bool client = VramRangeIsClient(g_static, nvbar1::kPoolBegin, nvbar1::kWcEnd);
    bool proven = false;
    if (layout && identity && client) {
        auto* word = VisibleAlias(g_bar1Phys, nvbar1::kPoolEnd);
        const uint32_t old = DispPraminRd(nvbar1::kPoolEnd);
        if (*word == old) {
            *word = ~old;
            DrainBar1(g_bar1Phys);
            proven = DispPraminRd(nvbar1::kPoolEnd) == ~old;
            *word = old;
            DrainBar1(g_bar1Phys);
            proven = proven && DispPraminRd(nvbar1::kPoolEnd) == old;
        }
        if (proven) {
            uint64_t begin = 0;
            if (staticPool) {
                const auto irq = IrqSpinLockAcquire(&g_heapLock);
                const bool reserved = g_heap.AllocHigh(nvbar1::kStaticBytes, kArenaAlignment, &begin);
                IrqSpinLockRelease(&g_heapLock, irq);
                if (reserved) g_staticBar1Reservation = nvbar1::kStaticBytes;
                if (!reserved || !ProgramStaticBar1(begin)) {
                    NvAuxRelease(lock);
                    KPrintf("nv-drm: static BAR1 refused (%s)\n",
                            reserved ? "PTE programming or invalidate; backing reserved" : "no contiguous VRAM");
                    return 0;
                }
                constexpr char extraFlag[] = "nv-glass-extra-scanout";
                const auto extra = NvidiaFlag(extraFlag);
                if (features::Matches(extra, "on")) {
                    uint64_t scanout = 0;
                    const auto heapFlags = IrqSpinLockAcquire(&g_heapLock);
                    const bool allocated = g_heap.AllocInRange(nvbar1::kGlassExtraBytes,
                        kArenaAlignment, nvbar1::kApertureBytes, nvbar1::kGlassExtraLimit, &scanout);
                    IrqSpinLockRelease(&g_heapLock, heapFlags);
                    // The Glass copy engine (and the capture CE, which reads a front slot back)
                    // must accept the adopted slots as destinations before the display uses them.
                    const uint64_t extraEnd = scanout + nvbar1::kGlassExtraBytes;
                    const bool ceWindow = allocated &&
                        CeAllowExtraDestination(g_cePresentState, scanout, extraEnd);
                    if (ceWindow && NvDispAdoptGlassExtraSlots(scanout, nvbar1::kGlassExtraBytes)) {
                        g_glassExtraReservation = nvbar1::kGlassExtraBytes;
                        if (g_ceCaptureState.active &&
                            !CeAllowExtraDestination(g_ceCaptureState, scanout, extraEnd))
                            KPrintf("nv-display: capture CE cannot read the extra Glass slots\n");
                        BootFeatureApplied(extraFlag);
                    } else {
                        if (ceWindow) g_cePresentState.extra_lo = g_cePresentState.extra_hi = 0;
                        if (allocated && !ceWindow)
                            KPrintf("nv-display: Glass extra scanout slots outside the CE VRAM window (%lu MiB)\n",
                                    (unsigned long)(g_cePresentState.vram_mapped >> 20));
                        if (allocated) {
                            const auto releaseFlags = IrqSpinLockAcquire(&g_heapLock);
                            (void)g_heap.Release(scanout, nvbar1::kGlassExtraBytes);
                            IrqSpinLockRelease(&g_heapLock, releaseFlags);
                        }
                        KPrintf("nv-display: Glass extra scanout slots declined; using existing ring\n");
                    }
                } else if (extra.data) {
                    BootFeatureApplied(extraFlag);
                }
                g_staticBar1Vram = begin;
                const uint64_t split = begin + nvbar1::kStaticWindows[0].Size();
                g_visibleHeap.Init(begin, split);
                g_visibleHeap.AddRange(split, begin + nvbar1::kStaticBytes);
                __atomic_store_n(&g_visibleBar1, g_bar1Phys, __ATOMIC_RELEASE);
                NvAuxRelease(lock);
                KPrintf("nv-drm: static BAR1 %lu MiB, offsets %lu..%lu and %lu..%lu MiB, VRAM %lx\n",
                        nvbar1::kStaticBytes / nvbar1::kMiB,
                        nvbar1::kStaticWindows[0].begin / nvbar1::kMiB, nvbar1::kStaticWindows[0].end / nvbar1::kMiB,
                        nvbar1::kStaticWindows[1].begin / nvbar1::kMiB, nvbar1::kStaticWindows[1].end / nvbar1::kMiB, begin);
                return nvbar1::kStaticBytes;
            }
            if (requestedAperture && g_apertureTableEnd > kBar1PtLo &&
                g_aperture.slots.Initialize(nvbar1::kBytes / nvbar1::kSlotBytes - 1)) {
                const auto irq = IrqSpinLockAcquire(&g_heapLock);
                g_dynamicBar1 = g_heap.AllocHigh(kApertureHeapBytes, kArenaAlignment, &begin);
                IrqSpinLockRelease(&g_heapLock, irq);
            }
            if (g_dynamicBar1) KMutexInit(&g_aperture.lock);
            g_visibleHeap.Init(g_dynamicBar1 ? begin : nvbar1::kPoolBegin,
                               g_dynamicBar1 ? begin + kApertureHeapBytes : nvbar1::kPoolEnd);
            __atomic_store_n(&g_visibleBar1, g_bar1Phys, __ATOMIC_RELEASE);
        }
    }
    NvAuxRelease(lock);
    KPrintf("nv-drm: BAR1 admission layout=%d identity=%d client=%d write_read=%d\n",
            layout, identity, client, proven);
    if (proven) {
        if (g_dynamicBar1)
            KPrintf("nv-drm: BAR1 fault aperture 1024 MiB heap, %lu KiB CPU slots\n",
                    (unsigned long)((nvbar1::kBytes - nvbar1::kSlotBytes) >> 10));
        else if (requestedAperture)
            KPrintf("nv-drm: BAR1 fault aperture admission refused, using fixed window\n");
        return g_dynamicBar1 ? kApertureHeapBytes : nvbar1::kBytes;
    }
#endif
    return 0;
}
void ReleaseVisibleBo(void* object) {
    auto* bo = static_cast<VisibleBo*>(object);
    const auto flags = IrqSpinLockAcquire(&g_visibleLock);
    VisibleAt(bo->vram) = nullptr;
    (void)g_visibleHeap.Release(bo->vram, bo->bytes);
    IrqSpinLockRelease(&g_visibleLock, flags);
    kfree(bo);
}
bool NvdVramAllocVisible(void*, uint64_t bytes, uint64_t align, uint64_t* pa) {
    const uint64_t bar1 = __atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE);
    if (!bar1 || bytes > g_visibleHeap.Total() ||
        align > nvbar1::kApertureBytes) return false;
    auto* bo = static_cast<VisibleBo*>(kmalloc(sizeof(VisibleBo)));
    if (!bo) return false;
    auto allocate = [&] {
        const auto flags = IrqSpinLockAcquire(&g_visibleLock);
        const bool allocated = g_visibleHeap.Alloc(bytes, align, pa);
        IrqSpinLockRelease(&g_visibleLock, flags);
        return allocated;
    };
    bool allocated = allocate();
    if (g_dynamicBar1 && !allocated) {
        // Slots hold an allocation live after its final VMA disappears. On
        // pressure, retire cached aliases so closed BOs can return their VRAM.
        KMutexLock(&g_aperture.lock);
        for (size_t slot = g_aperture.slots.Candidate(); slot != VisibleSlots::Invalid;) {
            const size_t next = g_aperture.slots.Newer(slot);
            auto* old = const_cast<MappingBacking*>(
                static_cast<const MappingBacking*>(g_aperture.slots.Get(slot).backing));
            if (old && RevokeBarSlot(slot, bar1)) {
                g_aperture.slots.Vacate(slot);
                MappingBackingUnref(old);
                if ((allocated = allocate())) break;
            }
            slot = next;
        }
        KMutexUnlock(&g_aperture.lock);
    }
    if (!allocated) { kfree(bo); return false; }
    *bo = {*pa, bytes, nullptr};
    auto* life = MappingBackingCreate(bo, ReleaseVisibleBo);
    if (!life) { ReleaseVisibleBo(bo); return false; }
    bo->life = life;
    if (g_dynamicBar1) {
        life->deviceFault = VisibleBarFault;
        // Last client slot is kernel-only scratch. Zero the backing before
        // publishing it to another process, even if userspace never faults.
        const uint64_t scratch = nvbar1::kPoolBegin + nvbar1::kBytes - nvbar1::kSlotBytes;
        auto* target = VisibleAlias(bar1, scratch);
        const uint64_t clear = (bytes + nvbar1::kSlotBytes - 1) & ~(nvbar1::kSlotBytes - 1);
        for (uint64_t offset = 0; offset < clear; offset += nvbar1::kSlotBytes) {
            KMutexLock(&g_aperture.lock);
            if (g_apertureScratchPoisoned) {
                KMutexUnlock(&g_aperture.lock);
                MappingBackingUnref(life);
                return false;
            }
            const bool retargeted = RetargetBarSlot(scratch, *pa + offset);
            if (retargeted) {
                constexpr size_t wordsPerPage = 4096 / sizeof(*target);
                for (size_t i = 0; i < nvbar1::kSlotBytes / sizeof(*target); i += wordsPerPage) {
                    uint64_t irq;
                    __asm__ volatile("pushfq; popq %0; cli" : "=r"(irq) :: "memory");
                    for (size_t j = 0; j < wordsPerPage; ++j) target[i + j] = 0;
                    DrainBar1(bar1);
                    if (irq & (1u << 9)) __asm__ volatile("sti" ::: "memory");
                }
            } else g_apertureScratchPoisoned = true;
            KMutexUnlock(&g_aperture.lock);
            if (!retargeted) {
                // Keep the failed scratch target reserved. A failed flush
                // may have left it translated even though allocation failed.
                KPrintf("nv-drm: BAR1 scratch retarget failed; reserving VRAM\n");
                return false;
            }
        }
        const auto flags = IrqSpinLockAcquire(&g_visibleLock);
        VisibleAt(*pa) = bo;
        IrqSpinLockRelease(&g_visibleLock, flags);
        return true;
    }
    // Clear the entire allocation before publishing it to a different client.
    auto* cpu = VisibleAlias(bar1, g_staticBar1Vram ? nvbar1::StaticBarOffset(*pa - g_staticBar1Vram) : *pa);
    const uint64_t clear = (bytes + nvdrm::VramHeap::kGranule - 1) & ~(nvdrm::VramHeap::kGranule - 1);
    constexpr uint64_t wordsPerPage = 4096 / sizeof(*cpu);
    // The old VMA's translations have been retired before the extent can
    // return to the allocator. Complete any posted BAR traffic before zeroing.
    DrainBar1(bar1);
    for (uint64_t i = 0; i < clear / sizeof(*cpu); i += wordsPerPage) {
        // Bound IRQ latency and drain each slice on the CPU that wrote it,
        // before the allocator can be preempted and resume on another CPU.
        uint64_t irq;
        __asm__ volatile("pushfq; popq %0; cli" : "=r"(irq) :: "memory");
        for (uint64_t j = 0; j < wordsPerPage; ++j) cpu[i + j] = 0;
        DrainBar1(bar1);
        if (irq & (1u << 9)) __asm__ volatile("sti" ::: "memory");
    }
    const auto publish = IrqSpinLockAcquire(&g_visibleLock);
    VisibleAt(*pa) = bo;
    IrqSpinLockRelease(&g_visibleLock, publish);
    return true;
}

bool NvdVramAlloc(void*, uint64_t bytes, uint64_t align, uint64_t* pa) {
    const auto irq = IrqSpinLockAcquire(&g_heapLock);
    const bool allocated = g_vramLayoutReady && g_heap.Alloc(bytes, align, pa);
    IrqSpinLockRelease(&g_heapLock, irq);
    return allocated;
}
void NvdVramFree(void*, uint64_t pa, uint64_t bytes) {
    if (!VisibleSlot(pa)) {
        const auto irq = IrqSpinLockAcquire(&g_heapLock);
        const bool released = g_heap.Release(pa, bytes);
        IrqSpinLockRelease(&g_heapLock, irq);
        if (!released) KPrintf("nv-drm: VRAM release refused pa=%lx bytes=%lu\n",
                              (unsigned long)pa, (unsigned long)bytes);
        return;
    }
    const auto flags = IrqSpinLockAcquire(&g_visibleLock);
    auto* bo = VisibleAt(pa);
    MappingBacking* life = bo && bo->bytes == bytes ? bo->life : nullptr;
    IrqSpinLockRelease(&g_visibleLock, flags);
    MappingBackingUnref(life);
}
void NvdSysRelease(void* object) {
    auto* p = static_cast<NvDrmSysPages*>(object);
    for (uint64_t o = 0; o < p->bytes; o += 4096) PmmFreePage(PhysicalAddress(p->phys + o));
    __atomic_fetch_sub(&g_nvdGartBytes, p->bytes, __ATOMIC_RELAXED);
    if (p->glass) {
        const auto irq = IrqSpinLockAcquire(&g_glassGartLock);
        ++g_glassGart.frees;
        g_glassGart.freed += p->bytes;
        IrqSpinLockRelease(&g_glassGartLock, irq);
    }
    kfree(p);
}
bool NvdSysAlloc(void*, uint64_t bytes, uint64_t* cookie) {
    const uint64_t pages = (bytes + 4095) / 4096;
    const PhysicalAddress pa = PmmAllocPagesBelow(pages,1ull<<39,MemTag::Device,KernelPid);
    if (!pa) return false;
    auto* p = static_cast<NvDrmSysPages*>(kmalloc(sizeof(NvDrmSysPages)));
    if (!p) { for (uint64_t i = 0; i < pages; ++i) PmmFreePage(PhysicalAddress(pa.raw() + i * 4096)); return false; }
    p->phys = pa.raw(); p->bytes = pages * 4096;
    const auto* process = ProcessCurrent();
    p->glass = process && DesktopNvRendererOwnedBy(process->leaderIncarnation ?
        process->leaderIncarnation : process->incarnation);
    if (p->glass) {
        const auto irq = IrqSpinLockAcquire(&g_glassGartLock);
        ++g_glassGart.allocs;
        g_glassGart.allocated += p->bytes;
        const uint64_t resident = g_glassGart.allocated - g_glassGart.freed;
        if (resident > g_glassGart.peak) g_glassGart.peak = resident;
        IrqSpinLockRelease(&g_glassGartLock, irq);
    }
    __atomic_fetch_add(&g_nvdGartBytes, p->bytes, __ATOMIC_RELAXED);
    memset(reinterpret_cast<void*>(PhysToVirt(pa).raw()), 0, p->bytes);
    p->life = MappingBackingCreate(p, NvdSysRelease);
    if (!p->life || p->phys + p->bytes > (1ull << 39)) { if (p->life) MappingBackingUnref(p->life); else NvdSysRelease(p); return false; }
    *cookie = reinterpret_cast<uint64_t>(p);
    return true;
}
void NvdSysFree(void*, uint64_t cookie) { MappingBackingUnref(reinterpret_cast<NvDrmSysPages*>(cookie)->life); }

bool NvdMemoryStats(void*, nvdrm::MemoryStats* out) {
    const auto irq = IrqSpinLockAcquire(&g_heapLock);
    const uint64_t capacity = g_userVramBytes;
    if (capacity) {
        out->physical_bytes = g_static.fb_length;
        out->user_bytes = out->allocatable_bytes = capacity;
        out->free_bytes = g_heap.Free();
        out->used_bytes = capacity - out->free_bytes;
    }
    IrqSpinLockRelease(&g_heapLock, irq);
    if (!capacity) return false;
    const auto visibleIrq = IrqSpinLockAcquire(&g_visibleLock);
    out->visible_bytes = g_visibleHeap.Total();
    out->visible_free_bytes = g_visibleHeap.Free();
    IrqSpinLockRelease(&g_visibleLock, visibleIrq);
    out->gart_bytes = __atomic_load_n(&g_nvdGartBytes, __ATOMIC_RELAXED);
    return true;
}

void NvdHeapStats(uint32_t offset) {
    nvdrm::MemoryStats stats;
    Out o;
    o.raw("{\"nv_gsp\":\"vm_heap\"");
    if (!NvdMemoryStats(nullptr, &stats)) {
        o.ks("status", "render heap unavailable");
        o.send();
        return;
    }
    const auto irq = IrqSpinLockAcquire(&g_heapLock);
    const uint64_t largest = g_heap.LargestFree(), largest2m = g_heap.LargestFree(kArenaAlignment);
    const bool m3Reserved = g_m3Scratch != 0;
    IrqSpinLockRelease(&g_heapLock, irq);
    const auto visibleIrq = IrqSpinLockAcquire(&g_visibleLock);
    const uint64_t largestBar = g_visibleHeap.LargestFree();
    IrqSpinLockRelease(&g_visibleLock, visibleIrq);
    o.kd("physical_bytes", stats.physical_bytes);
    o.kd("total_bytes", stats.user_bytes + stats.visible_bytes);
    o.kd("free_bytes", stats.free_bytes + stats.visible_free_bytes);
    o.kd("used_bytes", stats.used_bytes + stats.visible_bytes - stats.visible_free_bytes);
    o.kd("general_bytes", stats.user_bytes);
    o.kd("general_free_bytes", stats.free_bytes);
    o.kd("bar_bytes", stats.visible_bytes);
    o.kd("bar_free_bytes", stats.visible_free_bytes);
    o.kd("largest_free_bytes", largest > largestBar ? largest : largestBar);
    o.kd("largest_general_bytes", largest);
    o.kd("largest_bar_bytes", largestBar);
    o.kd("largest_aligned_2m_bytes", largest2m);
    o.kd("glass_scanout_reserved_bytes", g_glassExtraReservation);
    o.kd("m3_scratch_bytes", m3Reserved ? 2 * kM3SurfaceBytes : 0);
    o.kd("gart_bytes", stats.gart_bytes);
    const auto auditIrq = IrqSpinLockAcquire(&g_glassGartLock);
    const GlassGartAudit glass = g_glassGart;
    IrqSpinLockRelease(&g_glassGartLock, auditIrq);
    o.k("glass_gart"); o.raw("{");
    o.kd("allocations", glass.allocs); o.kd("frees", glass.frees);
    o.kd("allocated_bytes", glass.allocated); o.kd("freed_bytes", glass.freed);
    o.kd("live_bytes", glass.allocated - glass.freed); o.kd("peak_bytes", glass.peak);
    o.raw("}");
    o.kd("rm_client_bytes", g_vramLayout.rm_client_bytes);
    o.kd("rm_unavailable_bytes", stats.physical_bytes - g_vramLayout.rm_client_bytes);
    o.kd("fixed_client_excluded_bytes", g_vramLayout.fixed_client_bytes);
    o.kh("gr_lo", g_vramLayout.gr.lo); o.kh("gr_hi", g_vramLayout.gr.hi);
    o.kh("ce_lo", g_vramLayout.ce.lo); o.kh("ce_hi", g_vramLayout.ce.hi);
    o.kd("allocation_failures", NvDrmMemoryAllocationFailures());
    o.kd("vas_slot_failures", __atomic_load_n(&nvd::g_vasSlotFailures, __ATOMIC_RELAXED));
    o.kd("vas_capacity", nvd::kMaxVas);
    o.kd("vas_live", __atomic_load_n(&nvd::g_vasLive, __ATOMIC_RELAXED));
    o.kd("vas_peak", __atomic_load_n(&nvd::g_vasPeak, __ATOMIC_RELAXED));
    o.kd("file_open_refusals", NvDrmFileOpenRefusals());
    {   // EXEC queue health and dead-context kills since boot (nv_drm_core.h ExecHealth)
        const auto h = NvDrmExecHealth();
        o.k("exec_health"); o.raw("{");
        o.kd("full_waits", h.full_waits); o.kd("full_wait_max_us", h.full_wait_max_us);
        o.kd("full_wait_interrupted", h.full_wait_interrupted); o.kd("full_wait_reports", h.full_wait_reports); o.kd("ebusy", h.ebusy); o.kd("etime", h.etime);
        o.kd("abandoned_files", h.abandoned_files); o.kd("killed_queued", h.killed_queued);
        o.kd("killed_inflight", h.killed_inflight); o.kd("dying_dropped", h.dying_dropped);
        o.raw("}");
    }
    // Keep a worst-case histogram page within Out's 6000-byte reply buffer.
    constexpr uint32_t maxOwners = 12;
    const uint32_t cap = stats.visible_bytes ? 4 : maxOwners;
    nvdrm::MemoryOwnerSnapshot owners[maxOwners];
    const uint32_t total = NvDrmMemoryOwners(owners, cap, offset);
    o.kd("owner_count", total);
    o.kd("owner_offset", offset);
    if (offset < total && total - offset > cap) o.kd("owner_next_offset", offset + cap);
    if (stats.visible_bytes) {
        o.k("bar_size_limits_bytes"); o.raw("[");
        for (uint64_t limit : nvdrm::kBarSizeLimits) {
            if (limit != nvdrm::kBarSizeLimits[0]) o.raw(",");
            o.dec(limit);
        }
        o.raw(",null]");
        o.k("bar_size_fields");
        o.raw("[\"pool_count\",\"pool_bytes\",\"overflow_count\",\"overflow_bytes\",\"oversize_count\",\"oversize_bytes\"]");
    }
    o.k("owners"); o.raw("[");
    for (uint32_t i = 0; offset < total && i < cap && i < total - offset; ++i) {
        const auto& row = owners[i];
        if (i) o.raw(",");
        o.raw("{");
        o.kd("pid", row.pid); o.kd("owner", row.identity);
        o.kb("closed", row.counters.closed);
        o.kd("vram_bytes", row.counters.vram_bytes);
        o.kd("gart_bytes", row.counters.gart_bytes);
        o.kd("quarantined_bytes", row.counters.quarantined_bytes);
        o.kd("failures", row.counters.allocation_failures);
        o.kd("last_failed_bytes", row.counters.last_failed_size);
        o.kd("gart_fallbacks", row.counters.vram_fallbacks);
        o.kd("bar_overflows", row.counters.bar_overflows);
        o.kd("bar_oversize", row.counters.bar_oversize);
        o.kd("bar_pool_bytes", row.counters.bar_pool_bytes);
        if (stats.visible_bytes) {
            o.k("bar_sizes"); o.raw("[");
            for (uint32_t j = 0; j < nvdrm::kBarSizeClasses; ++j) {
                const auto& size = row.counters.bar_sizes[j];
                if (j) o.raw(",");
                o.raw("[");
                o.dec(size.pool.count); o.raw(","); o.dec(size.pool.bytes); o.raw(",");
                o.dec(size.overflow.count); o.raw(","); o.dec(size.overflow.bytes); o.raw(",");
                o.dec(size.oversize.count); o.raw(","); o.dec(size.oversize.bytes);
                o.raw("]");
            }
            o.raw("]");
        }
        o.raw("}");
    }
    o.raw("]");
    o.send();
}

bool NvdVasCreate(void*, uint64_t, uint64_t, uint32_t* out) {
    if (!g_zcullTransport.MayIssue()) return false;
    uint32_t i = 0;
    if (!nvd::g_vasSlots.Reserve(&i)) {
        const auto count = __atomic_add_fetch(&nvd::g_vasSlotFailures, 1, __ATOMIC_RELAXED);
        if (!(count & (count - 1))) {
            const Process* p = ProcessCurrent();
            KPrintf("nv-drm: VM_INIT ENOMEM: no free VAS slots, capacity=%u live=%u failures=%lu (pid %u)\n",
                    nvd::kMaxVas, __atomic_load_n(&nvd::g_vasLive, __ATOMIC_RELAXED), (unsigned long)count,
                    p ? p->pid : 0);
        }
        return false;
    }   // exclusive until Publish/Release (nv_drm_slots.h)
    nvd::Vas& v = nvd::g_vas[i];
    v = nvd::Vas{}; v.s.base = nvd::kClientBase + i * 0x400; v.s.external = true; v.s.h_vas = v.s.base + grh::kVaspace;
    if (auto* p = ProcessCurrent()) v.pid = p->pid;
    if (g_nvdPageExperiment) v.s.big_page_bytes = 64 * 1024;
    bool recovered = false, safe_to_reuse = true;
    if (!NvdWithRm("VM_INIT vaspace", [&](auto& x, auto&, const ChipOps&) {
            nvd::Own own(1 + i, 1 + i);
            const bool opened = nvdrm::OpenRecoveringStaleClient(
                [&] { return x.OpenVas(v.s); },
                [&] { return v.s.nlive == 0 && x.r.rm_status == nvdrm::kRmErrInsertDuplicateName; },
                [&] { if (!x.CloseChecked(v.s)) safe_to_reuse = false; },
                [&] {   // a client with this handle outlived its slot: free it (and its object tree)
                    const bool freed = x.api.Free(v.s.base, 0, v.s.base);
                    KPrintf("nv-drm: VAS %u: stale RM client %x %s\n", i, v.s.base, freed ? "freed, retrying" : "could not be freed");
                    const uint32_t base = v.s.base, h_vas = v.s.h_vas;
                    const uint32_t big_page_bytes = v.s.big_page_bytes;
                    v.s = GrScope{}; v.s.base = base; v.s.external = true; v.s.h_vas = h_vas;
                    v.s.big_page_bytes = big_page_bytes;
                    return freed; },
                &recovered);
            if (!opened && safe_to_reuse) nvd::ReleaseOwner(uint8_t(1 + i));
            return opened;
        })) {
        if (safe_to_reuse) nvd::g_vasSlots.Release(i);
        return false;
    }
    v.used = true; nvd::g_vasSlots.Publish(i); *out = i;
    {
        const uint32_t live = __atomic_add_fetch(&nvd::g_vasLive, 1u, __ATOMIC_RELAXED);
        uint32_t peak = __atomic_load_n(&nvd::g_vasPeak, __ATOMIC_RELAXED);
        while (live > peak && !__atomic_compare_exchange_n(&nvd::g_vasPeak, &peak, live, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
    KPrintf("nv-drm: VAS %u created (client %x, root %lx)%s\n", i, v.s.base, (unsigned long)v.s.root,
            recovered ? " after freeing a stale client" : "");
    return true;
}
bool NvdVasDestroy(void*, uint32_t vas) {
    if (vas >= nvd::kMaxVas || !nvd::g_vasSlots.Live(vas) || !nvd::g_vas[vas].used) return false;
    auto& v = nvd::g_vas[vas];
    // These totals count successful PTE writes over the life of the VAS.
    // Rebinds add writes and unmapping does not subtract from them.
    KPrintf("nv-drm: pages pid=%u vas=%u vram4k=%lu vram64k=%lu vram2m=%lu gart4k=%lu cumulative\n",
            v.pid, vas, (unsigned long)v.installed.small, (unsigned long)v.installed.big,
            (unsigned long)v.installed.huge, (unsigned long)v.sys_installed);
    const bool closed = v.zcull_lifetime.CloseChecked([&] {
        return NvdWithRm("vaspace free", [&](auto& x, auto&, const ChipOps& c) {
            if (!RetireRenderVas([&] { return x.CloseChecked(v.s); }, [&] {
                    if (const char* reason = NvdMmuInvalidate(c, vas, true)) return x.fail(reason);
                    return true;
                })) return false;
            const uint32_t pages = nvd::ReleaseOwner(uint8_t(1 + vas));
            KPrintf("nv-drm: VAS %u freed, %u table pages reusable (%u free)\n", vas, pages, nvd::g_owners.free_pages);
            return true;
        });
    });
    const bool retire_uncertain = v.gart_retire_uncertain;
    v.used = false;
    __atomic_sub_fetch(&nvd::g_vasLive, 1u, __ATOMIC_RELAXED);
    if (closed) nvd::g_vasSlots.Release(vas);
    if (retire_uncertain)
        KPrintf("nv-drm: VAS %u GART writeback unproven, retaining BO backing\n", vas);
    if (!v.zcull_lifetime.MayCreate())
        KPrintf("nv-drm: VAS %u zcull retirement unproven, retaining tables and BO backing\n", vas);
    return closed && !retire_uncertain;
}
bool NvdVasMap(void*, uint32_t vas, uint64_t va, nvdrm::Aper aper, uint64_t backing, uint64_t off, uint64_t bytes, uint8_t kind, bool cacheSysmem = false) {
    static NvAuxLockSite lockSite{__FILE__, __func__, __LINE__};
    if (vas >= nvd::kMaxVas || !nvd::g_vas[vas].used || !nvdrm::ClientVaRange(va, bytes)) return false;
    const bool sys = aper == nvdrm::Aper::Sys;
    const uint64_t pa = sys ? reinterpret_cast<const NvDrmSysPages*>(backing)->phys + off : backing + off;
    // The r570 TU102 kind table defines uncompressed kinds 0..6. Compressible kinds 0x08-0x0e
    // need comptag lines: only with `nv-drm-compression` admitted (VmPages writes RM's 1:1 lines).
    if (g_nvdPageExperiment && kind > 6 && !(g_nvdCompression && nvgsp::gmmu::Tu102Compressible(kind))) return false;
    return NvdWithRm("VM_BIND map", [&](auto& x, auto&, const ChipOps&) {
        nvd::Own own(1 + vas, 1 + vas);
        auto& v = nvd::g_vas[vas];
        return x.builder(v.s, [&](auto& b) {
            VmPageWrites writes;
            if (!VmPages(b).Map(va, pa, bytes, sys ? 12 : g_nvdPageShift,
                                 sys ? Aperture::SysCoh : Aperture::Video, kind, writes,
                                 g_nvdGartL2Cache && cacheSysmem, g_nvdCompression && !sys)) return false;
            if (sys) v.sys_pending += writes.small;
            else {
                v.pending.small += writes.small;
                v.pending.big += writes.big;
                v.pending.huge += writes.huge;
                v.pending.compressed += writes.compressed;
            }
            v.pending.demoted += writes.demoted;
            if (writes.demoted && g_nvdCompression) {
                // nv-drm predicted large leaves (CompressedBind) but VmPages found a 4 KiB one.
                const auto n = __atomic_add_fetch(&g_nvdCompressionFallbacks, uint64_t(1), __ATOMIC_RELAXED);
                if (!(n & (n - 1)))
                    KPrintf("nv-drm: compressed kind %x demoted at va %lx (+%lu bytes): a 4 KiB leaf, %lu so far\n",
                            kind, (unsigned long)va, (unsigned long)bytes, (unsigned long)n);
            }
            return true;
        });
    }, &lockSite);
}
bool NvdVasUnmap(void*, uint32_t vas, uint64_t va, uint64_t bytes, bool sparse) {
    static NvAuxLockSite lockSite{__FILE__, __func__, __LINE__};
    if (vas >= nvd::kMaxVas || !nvd::g_vas[vas].used || !nvdrm::ClientVaRange(va, bytes)) return false;
    return NvdWithRm("VM_BIND unmap", [&](auto& x, auto&, const ChipOps&) {
        nvd::Own own(1 + vas, 1 + vas);
        auto& v = nvd::g_vas[vas];
        v.needs_membar = true;
        return x.builder(v.s, [&](auto& b) { return VmPages(b).Unmap(va, bytes, sparse, v.pending); });
    }, &lockSite);
}
bool NvdVasFlush(void*, uint32_t vas) {
    static NvAuxLockSite lockSite{__FILE__, __func__, __LINE__};
    if (vas >= nvd::kMaxVas || !nvd::g_vas[vas].used) return false;
    return NvdWithRm("MMU invalidate", [&](auto& x, auto&, const ChipOps& c) {
        auto& v = nvd::g_vas[vas];
        if (const char* reason = NvdMmuInvalidate(c, vas)) return x.fail(reason);
        v.installed.small += v.pending.small;
        v.installed.big += v.pending.big;
        v.installed.huge += v.pending.huge;
        v.installed.split_big += v.pending.split_big;
        v.installed.split_huge += v.pending.split_huge;
        v.installed.compressed += v.pending.compressed;
        v.installed.demoted += v.pending.demoted;
        v.installed.split_compressed += v.pending.split_compressed;
        v.sys_installed += v.sys_pending;
        __atomic_fetch_add(&nvd::g_pageWrites.small, v.pending.small, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.big, v.pending.big, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.huge, v.pending.huge, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.split_big, v.pending.split_big, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.split_huge, v.pending.split_huge, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.compressed, v.pending.compressed, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.demoted, v.pending.demoted, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_pageWrites.split_compressed, v.pending.split_compressed, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nvd::g_sysPageWrites, v.sys_pending, __ATOMIC_RELAXED);
        v.pending = {};
        v.sys_pending = 0;
        return true;
    }, &lockSite);
}

// The slot is reserved but unpublished and its GR arena generation pinned.
// A separate short ticket-lock hold restores PRAMIN before allowing waiting
// display work to acquire the next ticket. No RM transport work is done here.
bool NvdClearZcullChunk(uint32_t slot, uint64_t pa, uint64_t bytes) {
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const ChipOps* chip = g_rmRunning && !g_finiDone ? ChipForBoot0(g_bus.rd32(0)) : nullptr;
    const uint8_t owner = uint8_t(nvd::kChanOwner + slot);
    bool ok = chip && g_gr.up && g_zcullTransport.MayIssue() && nvd::g_chanSlots.Reserved(slot) && !g_renderRc.Dead(slot) &&
              g_zcullCtxOwners.Count() && bytes && bytes <= zcull::kClearChunk &&
              !(pa & (zcull::kPage - 1)) && !(bytes & (zcull::kPage - 1));
    for (uint64_t off = 0; ok && off < bytes; off += zcull::kPage) {
        uint32_t index;
        ok = nvd::g_owners.Index(pa + off, &index) && nvd::g_owners.own[index] == owner;
    }
    if (ok) {
        Pramin<Bar0Bus> pr(g_bus, *chip);
        for (uint64_t off = 0; off < bytes; off += 4) pr.wr32(pa + off, 0);
        pr.Restore();
    }
    NvAuxRelease(lock);
    return ok;
}

bool NvdChanCreate(void*, uint32_t vas, uint32_t engine, uint32_t* out) {
    namespace rm = rm570;
    if (!g_zcullTransport.MayIssue() || vas >= nvd::kMaxVas || !nvd::g_vas[vas].used ||
        !nvd::g_vas[vas].zcull_lifetime.MayCreate() || engine != 0x01) return false;   // GR only for now
    // glass: the desktop's NV renderer (perf hold's Glass counters, GPU timeline).
    // glass_group: its own channel group, always, so the priority switch can be
    // applied live in both directions; the policy only picks the levels.
    bool glass_group = false, glass = false;
#if defined(BROOK_NV_DISPLAY)
    {
        auto* process = ProcessCurrent();
        const uint64_t owner = process ? (process->leaderIncarnation ? process->leaderIncarnation : process->incarnation) : 0;
        glass = DesktopNvRendererOwnedBy(owner);
        glass_group = glass && DesktopBootRendererAuthorized(process);
    }
#endif
    const glass::PriorityLevels levels = glass::LevelsFor(__atomic_load_n(&g_nvGlassPriority, __ATOMIC_ACQUIRE));
    // One chid per channel slot (kMaxChans <= kChidCount): reserving the slot reserves the chid,
    // so concurrent creates in different files can't pick the same slot or chid.
    static_assert(nvd::kMaxChans <= nvd::kChidCount, "a chid per channel slot");
    uint32_t i = 0;
    if (!nvd::g_chanSlots.Reserve(&i)) return false;
    if (!g_renderRc.Begin(i)) { nvd::g_chanSlots.Release(i); return false; }
    const uint32_t chid = nvd::kChidFirst + i;
    nvd::Chan& ch = nvd::g_chan[i];
    ch = nvd::Chan{}; ch.vas = vas; ch.chid = chid; ch.glass = glass;
    auto sys = [](M2Sys* m, uint32_t bytes) { DmaRegion d; if (!RmAlloc(bytes, &d)) return false;
        m->cpu = d.cpu; m->bus = d.bus; m->bytes = d.bytes; return true; };
    const uint32_t push_bytes = g_nvdGartL2Cache ? kCachedPushBytes : kGpuPushSlots * kUncachedPushSlotBytes;
    if (!sys(&ch.gpfifo, 0x1000) || !sys(&ch.kpush, push_bytes) || !sys(&ch.sem, 0x1000) ||
        !MthdbufAlloc(g_gr.mthdbuf_size ? g_gr.mthdbuf_size : 0x1000, &ch.mthdbuf) ||
        (glass && !sys(&ch.stamp, glass::kRegionBytes)))
        { nvd::g_chanSlots.Release(i); return false; }   // already-made RM-lifetime regions stay until RM unload
    if (glass) memset(ch.stamp.cpu, 0, glass::kRegionBytes);   // no stale payload may match a new seqno
    nvd::Vas& v = nvd::g_vas[vas];
    ch.va = nvd::kRingVa + uint64_t(i) * 0x10000;
    GrScope& s = ch.s;
    bool safe_to_reuse = true, retry_stock = false, retried = false;
    zcull::Stage observed = zcull::Stage::Disabled;
    zcull::Admission zcull_result = zcull::Admission::Stock;
    auto record_zcull = [&](uint32_t rm_status) {
        observed = ch.zcull_ctx.stage;
        __atomic_add_fetch(&g_zcullCtxStages[uint32_t(observed)], uint64_t(1), __ATOMIC_RELAXED);
        KPrintf("nv-drm: chid %u zcull ctxsw %s (rm %x)\n", chid, zcull::StageName(observed), rm_status);
    };
    auto query_modes = [&](auto& x, rm::gr::GET_CTXSW_MODES_PARAMS& modes) {
        modes.hChannel = s.h_chan;
        if (x.api.Control(s.base, s.base + grh::kSubdevice,
                          rm::gr::NV2080_CTRL_CMD_GR_GET_CTXSW_MODES, &modes, sizeof(modes), true))
            return modes.hChannel == s.h_chan ? zcull::QueryResult::Ok : zcull::QueryResult::Uncertain;
        return zcull::ControlResult(false, x.api.q, x.api.status, x.api.rpc_result);
    };
    auto retire = [&](auto& x, const ChipOps& c) {
        const bool held = ch.zcull_ctx.bytes != 0;
        return zcull::Retire(ch.zcull_ctx,
            [&] {
                const bool closed = held
                    ? !s.priority_cleanup_failed && x.CloseChecked(s, ClosePolicy::StopOnUnconfirmed)
                    : x.CloseChecked(s) && !s.priority_cleanup_failed;
                if (held && !closed) g_zcullTransport.MarkUncertain();
                return closed;
            },
            [&](uint64_t va, uint64_t bytes) {
                return x.builder(v.s, [&](auto& b) {
                    for (uint64_t off = 0; off < bytes; off += zcull::kPage)
                        if (!b.UnmapPage(va + off, false)) return false;
                    return true;
                });
            },
            [&] { if (const char* reason = NvdMmuInvalidate(c, vas, true)) return x.fail(reason); return true; },
            [&] {
                nvd::ReleaseOwner(uint8_t(nvd::kChanOwner + i));
                if (held) g_zcullCtxOwners.Retired();
            });
    };
    const auto create = [&](bool allow_zcull) {
        s = GrScope{};
        s.base = v.s.base; s.chid = chid; s.external = true; s.h_vas = v.s.h_vas;
        s.h_chan = v.s.base + 0x100 + i * 0x10; s.gpfifo_va = ch.va; s.va_next = nvd::kCtxVa + (uint64_t(i) << 32);
        safe_to_reuse = true; retry_stock = false;
        return NvdWithRm("CHANNEL_ALLOC", [&](auto& x, auto& vio, const ChipOps& c) {
            namespace h = rm::host;
            nvd::Own own(1 + vas, nvd::kChanOwner + i);
            if (!x.builder(v.s, [&](auto& b) {
                    return b.Map(ch.va, ch.gpfifo.bus, 0x1000, 12, Aperture::SysCoh, 0, true) &&
                           b.Map(ch.va + 0x3000, ch.kpush.bus, push_bytes,
                                 12, Aperture::SysCoh, 0, true) &&
                           b.Map(ch.va + 0x2000, ch.sem.bus, 0x1000, 12, Aperture::SysCoh, 0, true) &&
                           (!glass || b.Map(ch.va + glass::kRegionVaOffset, ch.stamp.bus, glass::kGpuVisibleBytes,
                                            12, Aperture::SysCoh, 0, true)); })) return false;
            if (const char* reason = NvdMmuInvalidate(c, vas)) return x.fail(reason);
            // the channel scope shares the VAS page tables (context buffers map into the same root)
            s.root = v.s.root; s.lpt_page = v.s.lpt_page; s.lpt_off = v.s.lpt_off; s.lpt_aper = v.s.lpt_aper;
            uint32_t entries = 0;
            GrPriorityReply priority;
            bool good = x.ChannelInVas(s, ch.mthdbuf, g_gr.mthdbuf_size, glass_group ? &priority : nullptr, levels);
            if (s.h_priority_group)
                KPrintf("nv-drm: Glass priority chid=%u group=%x interleave=%s timeslice_us=%lu (%s)\n",
                        chid, s.h_priority_group, glass::InterleaveName(levels.interleave),
                        (unsigned long)levels.timesliceUs, levels.interleave == glass::kInterleaveHigh ? "on" : "off, live-switchable");
            else if (glass_group && priority.stage)
                KPrintf("nv-drm: Glass priority chid=%u %s rm=%x rpc=%x q=%u %s\n",
                        chid, priority.stage, priority.status, priority.rpc, uint32_t(priority.q),
                        good ? "stock channel" : "channel setup failed");
            good = good && x.Promote(s, g_gr.bufs, false, &entries);
            KPrintf("nv-drm: chid %u user, restricted PROMOTE_CTX %u entries\n", chid, entries);
            v.s.lpt_page = s.lpt_page; v.s.lpt_off = s.lpt_off; v.s.lpt_aper = s.lpt_aper;
            // NVK allocates TURING_DMA_COPY_A on its GR channel (nouveau_ws_3d_context_init, ENGINE_COPY)
            // and uses it for fills/copies: the GR runlist's copy engine (GRCE), as nouveau's
            // r535_ce_alloc does with engineType COPY0 + inst (27 Nov: without it the first copy
            // faulted, Xid 44 + MMU fault).
            if (good && !nvd::g_grce) {
                static rm::NV2080_CTRL_FIFO_GET_DEVICE_INFO_TABLE_PARAMS t;
                __builtin_memset(&t, 0, sizeof(t));
                if (x.api.Control(g_static.h_internal_client, g_static.h_internal_subdevice, rm::NV2080_CTRL_CMD_FIFO_GET_DEVICE_INFO_TABLE,
                                  &t, sizeof(t))) {
                    uint32_t gr_rl = ~0u;
                    for (uint32_t k = 0; k < t.numEntries && k < rm::kDevInfoMaxEntries; ++k)
                        if (t.entries[k].engineData[rm::ENGINE_INFO_TYPE_RM_ENGINE_TYPE] == rm::RM_ENGINE_TYPE_GR0)
                            gr_rl = t.entries[k].engineData[rm::ENGINE_INFO_TYPE_RUNLIST];
                    for (uint32_t k = 0; k < t.numEntries && k < rm::kDevInfoMaxEntries && !nvd::g_grce; ++k) {
                        const uint32_t e = t.entries[k].engineData[rm::ENGINE_INFO_TYPE_RM_ENGINE_TYPE];
                        if (e >= rm::RM_ENGINE_TYPE_COPY0 && e <= rm::RM_ENGINE_TYPE_COPY9 &&
                            t.entries[k].engineData[rm::ENGINE_INFO_TYPE_RUNLIST] == gr_rl) nvd::g_grce = e;
                    }
                    // R570 resolves a CHID manager by runlist when it is not
                    // global. NV2080 and RM use the same COPY0..COPY9 values.
                    bool consistent = gr_rl != ~0u && nvd::g_grce;
                    for (uint32_t k = 0; k < t.numEntries && k < rm::kDevInfoMaxEntries && consistent; ++k) {
                        const auto& info = t.entries[k].engineData;
                        const uint32_t engine = info[rm::ENGINE_INFO_TYPE_RM_ENGINE_TYPE];
                        if ((engine == rm::RM_ENGINE_TYPE_GR0 || engine == nvd::g_grce) &&
                            info[rm::ENGINE_INFO_TYPE_RUNLIST] != gr_rl) consistent = false;
                    }
                    if (consistent) nvd::g_rcGrCe = nvd::g_grce;
                    KPrintf("nv-drm: GR runlist %u copy engine (GRCE) engine type 0x%x\n", gr_rl, nvd::g_grce);
                    if (!__atomic_load_n(&g_engN, __ATOMIC_RELAXED)) {   // engine list for the fence statistics (g_fenceBusy)
                        uint32_t n = 0;
                        for (uint32_t k = 0; k < t.numEntries && k < rm::kDevInfoMaxEntries && n < nvgpustats::kFenceEngines; ++k) {
                            const uint32_t tag = t.entries[k].engineData[rm::ENGINE_INFO_TYPE_FIFO_TAG];
                            bool dup = tag >= 64;   // 0x2640 + 8 * 63 stays in the 0x2000 page
                            for (uint32_t j = 0; j < n && !dup; ++j) dup = g_engTag[j] == tag;
                            if (dup) continue;
                            g_engTag[n] = tag; g_engType[n] = t.entries[k].engineData[rm::ENGINE_INFO_TYPE_RM_ENGINE_TYPE]; ++n;
                        }
                        (void)g_bus.Map(kEngStatus);   // map the page now, under the nv-aux lock: Bar0Bus::Map is not locked
                        __atomic_store_n(&g_engN, n, __ATOMIC_RELEASE);
                    }
                }
            }
            good = good && x.alloc(s, s.h_chan, s.h_chan + 1, rm::gr::TURING_A, nullptr, 0, "RM_ALLOC TURING_A") &&
                   x.alloc(s, s.h_chan, s.h_chan + 2, rm::gr::TURING_COMPUTE_A, nullptr, 0, "RM_ALLOC TURING_COMPUTE_A") &&
                   (nvd::g_minObjects ||
                    (x.alloc(s, s.h_chan, s.h_chan + 3, 0x902d, nullptr, 0, "RM_ALLOC FERMI_TWOD_A") &&
                     x.alloc(s, s.h_chan, s.h_chan + 4, 0xa140, nullptr, 0, "RM_ALLOC KEPLER_INLINE_TO_MEMORY_B")));
            if (good && nvd::g_grce) {
                struct { uint32_t version, engineType; } ce = {1, nvd::g_grce};   // NVC0B5_ALLOCATION_PARAMETERS
                good = x.alloc(s, s.h_chan, s.h_chan + 5, 0xc5b5, &ce, sizeof(ce), "RM_ALLOC TURING_DMA_COPY_A (GRCE)");
            }
            if (good && allow_zcull && __atomic_load_n(&g_nvdZcullCtxsw, __ATOMIC_ACQUIRE) && g_nvdZcullValid &&
                __atomic_load_n(&g_nvdZcull, __ATOMIC_ACQUIRE)) {
                // All GR engine objects exist, but no work has been scheduled.
                const uint64_t slot_end = nvd::kCtxVa + (uint64_t(i + 1) << 32);
                const uint64_t ring_end = nvd::kRingVa + uint64_t(nvd::kMaxChans) * 0x10000;
                const uint64_t next = s.va_next < ring_end && slot_end > nvd::kRingVa ? ring_end : s.va_next;
                zcull_result = zcull::Prepare(ch.zcull_ctx, true, g_nvdZcullInfo.ctxsw_size,
                    g_nvdZcullInfo.ctxsw_align, next, slot_end,
                    [&](rm::gr::GET_CTXSW_MODES_PARAMS& modes) { return query_modes(x, modes); },
                    [&](uint64_t bytes, uint64_t align, uint64_t* pa) {
                        if (!x.arena.alloc(bytes, align, pa)) return false;
                        g_zcullCtxOwners.Acquire();
                        return true;
                    });
                if (zcull_result == zcull::Admission::Uncertain) {
                    // No independently correlated teardown proof is available
                    // after a transport failure. Retain the existing channel
                    // owner, slot and GR generation, even before Zcull alloc.
                    g_zcullCtxOwners.Acquire();
                    g_zcullTransport.MarkUncertain();
                    v.zcull_lifetime.Retain();
                    safe_to_reuse = false;
                    __atomic_add_fetch(&g_zcullCtxRetained, uint64_t(1), __ATOMIC_RELAXED);
                    record_zcull(x.api.status);
                    return x.fail("zcull ctxsw query uncertain");
                }
                if (zcull_result != zcull::Admission::Prepared) record_zcull(x.api.status);
            }
            // BIND + GPFIFO_SCHEDULE + token wait for the first EXEC (NvdSchedule).
            (void)vio; (void)c; (void)h::kDoorbell;
            if (!good) safe_to_reuse = retire(x, c);
            return good;
        });
    };
    bool ok = create(true);
    if (ok && zcull_result == zcull::Admission::Prepared) {
        // No mapping or firmware-visible backing exists during clearing.
        // File locking keeps the VAS alive, and the reserved channel slot and
        // owner pin keep this allocation private across the short lock holds.
        const bool cleared = zcull::Clear(ch.zcull_ctx, [&](uint64_t pa, uint64_t bytes) {
            return NvdClearZcullChunk(i, pa, bytes);
        });
        uint32_t zcull_status = 0;
        if (cleared) {
            ok = NvdWithRm("CHANNEL_ZCULL_BIND", [&](auto& x, auto&, const ChipOps& c) {
                namespace g = rm570::gr;
                if (!nvd::g_chanSlots.Reserved(i) || g_renderRc.Dead(i)) return false;
                nvd::Own own(1 + vas, nvd::kChanOwner + i);
                zcull_result = zcull::Finish(ch.zcull_ctx,
                    [&](g::GET_CTXSW_MODES_PARAMS& modes) { return query_modes(x, modes); },
                    [&](uint64_t va, uint64_t pa, uint64_t bytes) {
                        return x.builder(v.s, [&](auto& b) {
                            return b.Map(va, pa, bytes, 12, Aperture::Video, 0, false, true, false);
                        });
                    },
                    [&] { if (const char* reason = NvdMmuInvalidate(c, vas)) return x.fail(reason); return true; },
                    [&](uint64_t va) {
                        g::CTXSW_ZCULL_BIND_PARAMS bind{};
                        bind.hClient = s.base; bind.hChannel = s.h_chan;
                        bind.vMemPtr = va; bind.zcullMode = g::ZCULL_MODE_SEPARATE_BUFFER;
                        const bool bound = x.api.Control(s.base, s.base + grh::kSubdevice,
                                          g::NV2080_CTRL_CMD_GR_CTXSW_ZCULL_BIND, &bind, sizeof(bind));
                        return zcull::ControlResult(bound, x.api.q, x.api.status, x.api.rpc_result);
                    });
                zcull_status = x.api.status;
                if (zcull_result == zcull::Admission::Uncertain) g_zcullTransport.MarkUncertain();
                return zcull_result == zcull::Admission::Bound || x.fail("zcull ctxsw admission");
            });
        } else {
            ok = false;
            zcull_result = zcull::Admission::Failed;
        }
        record_zcull(zcull_status);
        if (!ok) {
            safe_to_reuse = false;
            // Give a confirmed failure its own teardown deadline. An
            // uncertain transport cannot establish independent retirement
            // proof, so preserve all ownership until terminal shutdown.
            if (zcull_result != zcull::Admission::Uncertain)
                safe_to_reuse = NvdWithRm("CHANNEL_ZCULL_RETIRE", [&](auto& x, auto&, const ChipOps& c) {
                    nvd::Own own(1 + vas, nvd::kChanOwner + i);
                    return retire(x, c);
                });
            retry_stock = zcull_result == zcull::Admission::RetryStock && safe_to_reuse;
            if (!safe_to_reuse) {
                v.zcull_lifetime.Retain();
                __atomic_add_fetch(&g_zcullCtxRetained, uint64_t(1), __ATOMIC_RELAXED);
            }
        }
    }
    if (!ok && retry_stock) {
        retried = true;
        __atomic_add_fetch(&g_zcullCtxRetry, uint64_t(1), __ATOMIC_RELAXED);
        // Keep the same reserved slot and ring mappings. The RM scope and
        // context pages have been checked-retired. Reuse this attempt's
        // RM-lifetime DMA regions instead of consuming a second set.
        memset(ch.gpfifo.cpu, 0, ch.gpfifo.bytes);
        memset(ch.kpush.cpu, 0, ch.kpush.bytes);
        memset(ch.sem.cpu, 0, ch.sem.bytes);
        if (ch.stamp.cpu) memset(ch.stamp.cpu, 0, ch.stamp.bytes);
        if (ch.mthdbuf.cpu) memset(ch.mthdbuf.cpu, 0, ch.mthdbuf.bytes);
        ok = create(false);
    }
    if (!ok) { g_renderRc.End(i); if (safe_to_reuse) nvd::g_chanSlots.Release(i); return false; }
    nvgpustats::g_stats.ChanOpen(i, chid, v.pid, s.h_priority_group != 0);
    g_perfFeed.Open(i, glass);
    { const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock); g_hwFence[i] = {}; g_fenceBusy[i] = {}; IrqSpinLockRelease(&g_gpuStatsLock, irq); }
    if (ch.zcull_ctx.stage == zcull::Stage::Bound)
        __atomic_add_fetch(&g_zcullCtxLive, uint64_t(1), __ATOMIC_RELAXED);
    ch.used = true; nvd::g_chanSlots.Publish(i);
    __atomic_store_n(&g_zcullCtxChannels[i], uint8_t(uint8_t(observed) + 1 + (retried ? 128 : 0)), __ATOMIC_RELEASE);
    *out = i;
    KPrintf("nv-drm: channel %u (chid %u) in VAS %u, not scheduled until its first EXEC\n", i, chid, vas);
    return true;
}
bool NvdChanDestroy(void*, uint32_t chan) {
    if (chan >= nvd::kMaxChans || !nvd::g_chan[chan].used) return false;
    auto& ch = nvd::g_chan[chan];
    KPrintf("nv-drm: channel %u free: %u objects\n", chan, ch.s.nlive);
    const bool bound = ch.zcull_ctx.stage == zcull::Stage::Bound;
    const bool mapped = ch.zcull_ctx.map_attempted;
    const bool closed = NvdWithRm("CHANNEL_FREE", [&](auto& x, auto&, const ChipOps& c) {
        auto& v = nvd::g_vas[ch.vas];
        return zcull::Retire(ch.zcull_ctx,
            [&] {
                const bool closed = mapped ? x.CloseChecked(ch.s, ClosePolicy::StopOnUnconfirmed) : x.CloseChecked(ch.s);
                if (mapped && !closed) g_zcullTransport.MarkUncertain();
                return closed;
            },
            [&](uint64_t va, uint64_t bytes) {
                return x.builder(v.s, [&](auto& b) {
                    for (uint64_t off = 0; off < bytes; off += zcull::kPage)
                        if (!b.UnmapPage(va + off, false)) return false;
                    return true;
                });
            },
            [&] { if (const char* reason = NvdMmuInvalidate(c, ch.vas, true)) return x.fail(reason); return true; },
            [&] {
                const uint32_t pages = nvd::ReleaseOwner(uint8_t(nvd::kChanOwner + chan));
                if (mapped) g_zcullCtxOwners.Retired();
                KPrintf("nv-drm: channel %u freed, %u arena pages reusable\n", chan, pages);
            });
    });
    if (bound) __atomic_sub_fetch(&g_zcullCtxLive, uint64_t(1), __ATOMIC_RELAXED);
    if (mapped && !closed) {
        nvd::g_vas[ch.vas].zcull_lifetime.Retain();
        __atomic_add_fetch(&g_zcullCtxRetained, uint64_t(1), __ATOMIC_RELAXED);
    }
    bool safe_to_release = closed;
    if (g_nvdGartL2Cache) {
        const auto* sem = reinterpret_cast<const uint32_t*>(ch.sem.cpu);
        const uint32_t complete = __atomic_load_n(sem, __ATOMIC_ACQUIRE);
        // RM can stop a faulted channel before its writeback push ran. Its
        // VAS must then keep its BOs alive, even if RM frees the VAS itself.
        safe_to_release = closed && ch.cached_fence.Retired(complete);
        if (!safe_to_release) nvd::g_vas[ch.vas].gart_retire_uncertain = true;
    }
    g_renderRc.End(chan);
    __atomic_store_n(&g_zcullCtxChannels[chan], uint8_t(0), __ATOMIC_RELEASE);
    ch.used = false;   // its sysmem pages are RM-lifetime regions (freed at RM unload)
    nvgpustats::g_stats.ChanClose(chan);
    g_perfFeed.Close(chan);
    if (closed) nvd::g_chanSlots.Release(chan);
    return safe_to_release;
}
bool NvdSchedule(uint32_t slot, nvd::Chan& ch) {
    namespace rm = rm570;
    GrScope& s = ch.s;
    const bool ok = NvdWithRm("channel schedule", [&](auto& x, auto&, const ChipOps&) {
        rm::NVA06F_CTRL_BIND_PARAMS bp = {rm::gr::RM_ENGINE_TYPE_GR0};
        rm::NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS sp = {1, 0};
        rm::NVC36F_CTRL_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS tk = {};
        if (!s.h_priority_group &&
            !x.api.Control(s.base, s.h_chan, rm::NVA06F_CTRL_CMD_BIND, &bp, sizeof(bp)))
            return x.fail("BIND");
        // An RC can arrive during the scheduling RPC. The slot has not
        // previously been eligible for a channel-lifetime observation.
        g_renderRc.ArmForSchedule(slot);
        if (s.h_priority_group) {
            if (!x.api.Control(s.base, s.h_priority_group, rm::NVA06C_CTRL_CMD_GPFIFO_SCHEDULE, &sp, sizeof(sp)))
                return x.fail("TSG GPFIFO_SCHEDULE");
        } else {
            if (!x.api.Control(s.base, s.h_chan, rm::NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &sp, sizeof(sp))) return x.fail("GPFIFO_SCHEDULE");
        }
        if (!x.api.Control(s.base, s.h_chan, rm::NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &tk, sizeof(tk))) return x.fail("token");
        ch.token = tk.workSubmitToken;
        return true;
    });
    if (ok) { ch.scheduled = true; KPrintf("nv-drm: channel chid %u scheduled (token %x)\n", ch.chid, ch.token); }
    return ok;
}
// One Glass stamp as its own GPFIFO entry (nv_glass_sched.h): the begin
// stamp ahead of the job's pushes, the end stamp (with WFI) after them. The
// CPU submit time goes in the same slot so the queue wait can be derived.
template <class PushEntry>
void GlassStampEntry(nvd::Chan& ch, uint32_t seq, bool end, PushEntry& push_entry) {
    auto* words = reinterpret_cast<uint32_t*>(ch.stamp.cpu + glass::PushOffset(seq, end));
    const uint64_t target = ch.va + glass::kRegionVaOffset + (end ? glass::EndOffset(seq) : glass::BeginOffset(seq));
    const uint32_t count = uint32_t(glass::EmitStamp(words, target, seq, end) - words);
    if (!end) {
        __atomic_store_n(reinterpret_cast<uint64_t*>(ch.stamp.cpu + glass::SubmitOffset(seq)), NvdPtimerNs(), __ATOMIC_RELAXED);
        const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
        if (!ch.stamp_primed) { ch.stamp_done = seq - 1; ch.stamp_primed = true; }
        IrqSpinLockRelease(&g_gpuStatsLock, irq);
    }
    FlushRange(reinterpret_cast<const uint8_t*>(words), count * 4);
    push_entry(ch.va + glass::kRegionVaOffset + glass::PushOffset(seq, end), count, false);
}
// Called with each newly observed completion seqno: copy every finished
// Glass job's stamps into the boot timeline. No waiting, a few loads per job.
void GlassHarvest(nvd::Chan& ch, uint32_t done) {
    const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
    if (ch.stamp_primed && int32_t(done - ch.stamp_done) > 0) {
        uint32_t seq = glass::HarvestFrom(ch.stamp_done, done);
        g_glassTimeline.NoteMissing(seq - ch.stamp_done);
        while (seq != done) {
            ++seq;
            const auto* raw = reinterpret_cast<const uint64_t*>(ch.stamp.cpu + glass::BeginOffset(seq));
            glass::Entry e{};
            const uint64_t w[4] = {__atomic_load_n(raw, __ATOMIC_ACQUIRE), __atomic_load_n(raw + 1, __ATOMIC_ACQUIRE),
                                   __atomic_load_n(raw + 2, __ATOMIC_ACQUIRE), __atomic_load_n(raw + 3, __ATOMIC_ACQUIRE)};
            memcpy(&e, w, sizeof(e));
            const auto check = glass::Validate(e, seq);
            if (check == glass::StampCheck::Missing) { g_glassTimeline.NoteMissing(); continue; }
            if (check == glass::StampCheck::Implausible) { g_glassTimeline.NoteImplausible(); continue; }
            const uint64_t submit = __atomic_load_n(reinterpret_cast<const uint64_t*>(ch.stamp.cpu + glass::SubmitOffset(seq)),
                                                    __ATOMIC_RELAXED);
            g_glassTimeline.Add({ch.chid, seq, submit, e.begin.ns, e.end.ns});
        }
        ch.stamp_done = done;
    }
    IrqSpinLockRelease(&g_gpuStatsLock, irq);
}
// Called under AUX with the owning file locked (or by the internal owner).
// A published bound context pins the arena generation until checked retirement.
zcull::ChannelLiveness NvdChannelLiveness(uint32_t vas, uint32_t chan) {
    // GR stop clears up under AUX before terminal shutdown changes the RM
    // flags outside AUX. Test up first to avoid reading those flags then.
    zcull::ChannelLiveness state;
    state.gr_up = g_gr.up;
    if (!state.gr_up) return state;
    state.rm_running = g_rmRunning;
    state.not_finalized = !g_finiDone;
    state.transport_certain = g_zcullTransport.MayIssue();
    state.vas_live = nvd::g_vasSlots.Live(vas);
    if (state.vas_live) {
        const auto& owner = nvd::g_vas[vas];
        state.vas_used = owner.used;
        state.vas_not_retained = owner.zcull_lifetime.MayCreate();
        state.gart_retirement_certain = !owner.gart_retire_uncertain;
    }
    state.channel_live = nvd::g_chanSlots.Live(chan);
    if (state.channel_live) {
        const auto& channel = nvd::g_chan[chan];
        state.channel_used = channel.used;
        state.owner_matches = channel.vas == vas;
        if (state.channel_used && state.owner_matches) {
            state.channel_not_dead = !g_renderRc.Dead(chan);
            state.stage = channel.zcull_ctx.stage;
        }
    }
    return state;
}

bool NvdChannelSubmit(uint32_t chan, const uint64_t* va, const uint32_t* dw,
                      const uint8_t* np, uint32_t n, uint32_t seq, bool requestNonstall) {
    namespace h = rm570::host;
    if (chan >= nvd::kMaxChans || !nvd::g_chan[chan].used) return false;
    nvd::Chan& ch = nvd::g_chan[chan];
    if (!ch.scheduled && !NvdSchedule(chan, ch)) {
        g_renderRc.MarkLocalFailure(chan);    // chan_error then fails the job
        return false;
    }
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning) return false;
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    // Terminal GR stop is allowed with owners still present. Serialize this
    // gate with that stop so a previously confirmed context cannot execute
    // after GR teardown, even before g_rmRunning is cleared.
    if (!zcull::AdmitSubmission(ch.zcull_ctx.stage,
            [&] { return NvdChannelLiveness(ch.vas, chan); },
            [&] { g_renderRc.MarkLocalFailure(chan); })) {
        NvAuxRelease(lock);
        return false;
    }
    if (!g_zcullTransport.MayIssue()) {
        NvAuxRelease(lock);
        return false;
    }
    Pramin<Bar0Bus> pr(g_bus, *c); PraminIo vio{pr};
    constexpr uint32_t entries = nvdrm::kRenderFifoEntries;
    const uint32_t get = vio.rd32(ch.s.userd + h::USERD_GP_GET) % entries;
    const uint32_t used = (ch.gp + entries - get) % entries;
    const bool cached = g_nvdGartL2Cache;
    const bool stamped = ch.glass && ch.stamp.cpu;
    const bool ok = used + n + (cached ? 2 : 1) + (stamped ? glass::kExtraGpEntries : 0) < entries;
    if (ok) {
        auto* g = reinterpret_cast<uint32_t*>(ch.gpfifo.cpu);
        auto push_entry = [&](uint64_t address, uint32_t count, bool no_prefetch) {
            g[ch.gp * 2] = uint32_t(address);
            g[ch.gp * 2 + 1] = uint32_t(address >> 32) | (count << 10) |
                               (no_prefetch ? kGpuNoPrefetch : 0);
            ch.gp = (ch.gp + 1) % entries;
        };
        const uint32_t slot_bytes = cached ? kCachedPushSlotBytes : kUncachedPushSlotBytes;
        const uint32_t offset = (seq % kGpuPushSlots) * slot_bytes;
        auto* push = reinterpret_cast<uint32_t*>(ch.kpush.cpu + offset);
        auto* p = push;
        const uint64_t kva = ch.va + 0x3000 + offset;
        if (cached) {
            p = EmitHostMemOp(p, kSysmemL2Invalidate);
            push_entry(kva, uint32_t(p - push), false);
        }
        if (stamped) GlassStampEntry(ch, seq, false, push_entry);
        for (uint32_t i = 0; i < n; ++i)
            push_entry(va[i], dw[i], cached || np[i]);
        if (stamped) GlassStampEntry(ch, seq, true, push_entry);
        auto* retire = p;
        if (cached) p = EmitCachedRetire(p);
        const bool timestamp = __atomic_load_n(&g_hwFenceOn, __ATOMIC_RELAXED);
        p = EmitRenderFence(p, ch.va + 0x2000, seq, timestamp, requestNonstall);
        if (timestamp) {   // debug only
            const uint64_t now_ns = NvdPtimerNs();
            const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
            g_hwFence[chan].Submitted(seq, now_ns);
            IrqSpinLockRelease(&g_gpuStatsLock, irq);
        }
        if (g_perfFeed.On()) g_perfFeed.Submitted(chan, seq, NowUs());
        push_entry(kva + uint64_t(retire - push) * 4, uint32_t(p - retire), false);
        if (cached) ch.cached_fence.Submit(seq);
        FlushRange(ch.gpfifo.cpu, 0x1000);
        FlushRange(ch.kpush.cpu + offset, slot_bytes);
        const uint64_t bar1 = __atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE);
        if (bar1) DrainBar1(bar1);
        vio.wr32(ch.s.userd + h::USERD_GP_PUT, ch.gp);
        (void)vio.rd32(ch.s.userd + h::USERD_GP_PUT);   // read back before the doorbell (posted-write ordering, 27 Nov)
        g_bus.wr32(c->usermode + h::kDoorbell, ch.token);
    }
    pr.Restore();
    NvAuxRelease(lock);
    return ok;
}
bool g_completionMsiNotify = false;
uint64_t g_completionFencePushes = 0;
bool NvdChanSubmit(void*, uint32_t chan, const uint64_t* va, const uint32_t* dw,
                   const uint8_t* np, uint32_t n, uint32_t seq) {
    const bool notify = __atomic_load_n(&g_completionMsiNotify, __ATOMIC_ACQUIRE);
    const bool submitted = NvdChannelSubmit(chan, va, dw, np, n, seq, notify);
    if (submitted && notify) __atomic_fetch_add(&g_completionFencePushes, uint64_t(1), __ATOMIC_RELAXED);
    return submitted;
}
uint32_t NvdChanCompleted(void*, uint32_t chan) {
    if (chan >= nvd::kMaxChans || !nvd::g_chan[chan].used) return 0;
    const uint32_t* sem = reinterpret_cast<const uint32_t*>(nvd::g_chan[chan].sem.cpu);
    const uint32_t done = __atomic_load_n(sem, __ATOMIC_ACQUIRE);
    if (nvd::g_chan[chan].glass && nvd::g_chan[chan].stamp.cpu) GlassHarvest(nvd::g_chan[chan], done);
    if (__atomic_load_n(&g_hwFenceOn, __ATOMIC_RELAXED) && g_rmRunning) {
        // The release writes the payload and its timestamp together; a second release
        // between the two reads would pair them wrongly, so read the payload again.
        const uint64_t stamp = __atomic_load_n(reinterpret_cast<const uint64_t*>(sem + 2), __ATOMIC_ACQUIRE);
        auto& hw = g_hwFence[chan];
        if (__atomic_load_n(sem, __ATOMIC_ACQUIRE) == done &&
            !(__atomic_load_n(&hw.seen_valid, __ATOMIC_RELAXED) && __atomic_load_n(&hw.seen, __ATOMIC_RELAXED) == done)) {
            const uint64_t now_ns = NvdPtimerNs();
            const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
            hw.Noticed(done, stamp, now_ns);
            IrqSpinLockRelease(&g_gpuStatsLock, irq);
        }
    }
    if (g_perfFeed.On() && g_perfFeed.Fresh(chan, done)) g_perfFeed.Completed(chan, done, NowUs());   // Glass job time (perf hold)
    if (nvgpustats::g_stats.Enabled() && g_rmRunning) NvdFenceBusySample(chan, nvd::g_chan[chan].chid, done);   // debug only
    return done;
}
bool NvdChanError(void*, uint32_t chan) {
    return chan >= nvd::kMaxChans || !nvd::g_chan[chan].used || g_renderRc.Dead(chan) || !g_rmRunning || !g_zcullTransport.MayIssue();
}
int64_t NvdChanZcullCtxswBound(void*, uint32_t vas, uint32_t chan) {
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const auto status = NvdChannelLiveness(vas, chan).Status();
    const int64_t result = status == zcull::BindingStatus::Unavailable ? nvdrm::kENODEV :
        (status == zcull::BindingStatus::Bound ? 1 : 0);
    NvAuxRelease(lock);
    return result;
}
bool NvdCaptureRead(void*, uint64_t cookie, uint64_t offset, uint64_t size, void* destination) {
    // The file's live mapping pins this backing. The system allocator already
    // zeroes the same PMM pages through the kernel direct map before publishing.
    const auto* pages = reinterpret_cast<const NvDrmSysPages*>(cookie);
    if (!pages || offset > pages->bytes || size > pages->bytes - offset) return false;
    const auto address = PhysToVirt(PhysicalAddress(pages->phys + offset));
    memcpy(destination, reinterpret_cast<const void*>(address.raw()), size);
    return true;
}
// Before a compressed BO's VRAM returns to the heap, and before a new compressed BO is first
// used: write back dirty L2 lines and their compression state, so no owner of the range has
// another owner's dirty lines evicted over its data (RM scrubs on free instead). The register
// was mapped at publish.
void NvdL2Flush(void*) {
    if (!g_rmRunning) return;
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    g_bus.wr32(kRegL2FlushDirty, 1);
    bool done = false;
    const uint64_t deadline = NowUs() + 2000;   // nouveau gf100_ltc_flush waits up to 2 s; this is a free path
    do done = !(g_bus.rd32(kRegL2FlushDirty) & 3); while (!done && NowUs() < deadline);
    NvAuxRelease(lock);
    __atomic_fetch_add(&g_nvdL2Flushes, uint64_t(1), __ATOMIC_RELAXED);
    if (!done) {
        const auto n = __atomic_add_fetch(&g_nvdL2FlushTimeouts, uint64_t(1), __ATOMIC_RELAXED);
        if (!(n & (n - 1))) KPrintf("nv-drm: L2 flush before a compressed BO free timed out (%lu)\n", (unsigned long)n);
    }
}
uint64_t NvdGpuTimeNs(void*) { return g_rmRunning ? NvdPtimerNs() : 0; }

// ---- Glass scheduling (nv_glass_sched.h) ----------------------------------
// Callers hold g_busy (a verb or the runtime policy lock). The channel table is
// re-checked inside NvdWithRm, which serializes with channel destroy.
bool GlassAnyChannel() {
    for (const auto& ch : nvd::g_chan) if (ch.used && ch.glass) return true;
    return false;
}
// Apply (set) or only read back (set == nullptr) the levels of every live
// Glass group (the renderer normally has one). The policy itself is stored by
// the caller first, so a refused live change still governs the next Glass
// channel. The status keeps the first group's RM readback.
glass::LiveResult GlassPriorityLiveApply(const bool* set) {
    auto& live = g_glassPriorityLive;
    if (!g_rmRunning || g_finiDone) return live.result = glass::LiveResult::Unavailable;
    const glass::PriorityLevels want = glass::LevelsFor(set ? *set : g_nvGlassPriority);
    uint32_t groups = 0;
    glass::LiveResult verdict = glass::LiveResult::Applied;
    if (set) { live.set_stage = nullptr; live.set_status = 0; }
    for (uint32_t i = 0; i < nvd::kMaxChans; ++i) {
        auto& ch = nvd::g_chan[i];
        if (!ch.used || !ch.glass || !ch.s.h_priority_group) continue;
        const uint32_t group = ch.s.h_priority_group, client = ch.s.base;
        glass::GroupOutcome g;
        g.setAttempted = set != nullptr;
        const char* setStage = nullptr;
        uint32_t setStatus = 0, ilStatus = 0, tsStatus = 0;
        bool open = true, ran = false;
        (void)NvdWithRm("glass priority", [&](auto& x, auto&, const ChipOps&) {
            ran = true;
            if (!ch.used || ch.s.h_priority_group != group) { open = false; return false; }
            if (set) {
                setStage = x.SetPriorityLevels(client, group, want);
                setStatus = x.api.status;
                g.setOk = !setStage;
            }
            const bool il = x.ReadInterleave(client, group, g.rm.interleave);
            ilStatus = il ? 0 : x.api.status;
            g.interleave = glass::ClassifyReadback(il, ilStatus);
            const bool ts = x.ReadTimeslice(client, group, g.rm.timesliceUs);
            tsStatus = ts ? 0 : x.api.status;
            g.timeslice = glass::ClassifyReadback(ts, tsStatus);
            return true;
        });
        if (!open) continue;   // closed under us: not a Glass group any more
        if (!ran && set) { g.setOk = false; setStage = "RM unavailable"; }
        const auto r = glass::ClassifyGroup(g, want);
        if (!groups || r == glass::LiveResult::Refused) {
            live.chid = ch.chid; live.group = group;
            live.interleave_rb = g.interleave; live.interleave_rb_status = ilStatus;
            live.timeslice_rb = g.timeslice; live.timeslice_rb_status = tsStatus;
            live.rm = g.rm;
        }
        if (set && setStage && !live.set_stage) { live.set_stage = setStage; live.set_status = setStatus; }
        verdict = glass::Worse(verdict, r);
        ++groups;
    }
    live.groups = groups;
    const glass::LiveResult result = !groups ? (GlassAnyChannel() ? glass::LiveResult::NoGroup : glass::LiveResult::NoChannel)
                                             : verdict;
    if (set) {
        ++live.changes;
        if (result == glass::LiveResult::Refused) ++live.refusals;
        else if (groups) { live.applied = want; live.applied_live = true; }
        live.result = result;
    }
    return result;
}
void GlassPrioritySet(bool on) {
    __atomic_store_n(&g_nvGlassPriority, on, __ATOMIC_RELEASE);
    const auto result = GlassPriorityLiveApply(&on);
    KPrintf("nv-drm: Glass priority %s: %s\n", on ? "on" : "off", glass::LiveResultName(result));
}
void GlassPriorityVerb(const char* arg) {
    if (!strcmp(arg, "on") || !strcmp(arg, "off")) GlassPrioritySet(!strcmp(arg, "on"));
    else if (*arg && strcmp(arg, "status")) {
        DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"glass priority expects on, off or status\"}\n");
        return;
    }
    const auto last = g_glassPriorityLive.result;
    const auto now = GlassPriorityLiveApply(nullptr);   // fresh RM readback; never a SET
    const auto& live = g_glassPriorityLive;
    const glass::PriorityLevels want = glass::LevelsFor(g_nvGlassPriority);
    // Our record: a live change RM accepted, else the levels the group was
    // created with (the policy at Glass start, which equals want until the
    // first change).
    const glass::PriorityLevels applied = live.applied_live ? live.applied : want;
    Out o;
    o.raw("{\"nv_gsp\":\"glass_priority\"");
    o.ks("policy", g_nvGlassPriority ? "on" : "off");
    o.ks("image_default", g_nvGlassImagePriority ? "on" : "off");
    o.ks("want_interleave", glass::InterleaveName(want.interleave)); o.kd("want_timeslice_us", want.timesliceUs);
    o.ks("state", glass::LiveResultName(now));
    o.ks("last_change", glass::LiveResultName(last));
    o.ks("set", !live.changes ? "no live change yet" : live.set_stage ? "refused" : "accepted");
    if (live.set_stage) { o.ks("set_stage", live.set_stage); o.kh("set_status", live.set_status); }
    if (live.groups) {
        o.ks("applied_interleave", glass::InterleaveName(applied.interleave)); o.kd("applied_timeslice_us", applied.timesliceUs);
        o.ks("applied_source", live.applied_live ? "live change accepted by RM" : "group creation");
    }
    o.kd("groups", live.groups); o.kd("chid", live.chid); o.kh("group", live.group);
    o.ks("rm_interleave_readback", glass::ReadbackName(live.interleave_rb));
    if (live.interleave_rb == glass::Readback::Ok) {
        o.ks("rm_interleave", glass::InterleaveName(live.rm.interleave)); o.kd("rm_interleave_level", live.rm.interleave);
    } else if (live.interleave_rb != glass::Readback::NotRead) o.kh("rm_interleave_status", live.interleave_rb_status);
    o.ks("rm_timeslice_readback", glass::ReadbackName(live.timeslice_rb));
    if (live.timeslice_rb == glass::Readback::Ok) o.kd("rm_timeslice_us", live.rm.timesliceUs);
    else if (live.timeslice_rb != glass::Readback::NotRead) o.kh("rm_timeslice_status", live.timeslice_rb_status);
    o.kd("changes", live.changes); o.kd("refusals", live.refusals);
    o.ks("scope", "set/applied_* is our record of what RM accepted (NVA06C SET_INTERLEAVE_LEVEL, SET_TIMESLICE); "
                  "rm_* is GSP-RM's own record where its GET controls exist (570 lacks GET_INTERLEAVE_LEVEL); "
                  "off = RM defaults (medium, 1024 us), on = high, 2000 us; a refused live change applies at the next Glass start");
    o.send();
}
// `nv-gsp glass timeline [N|reset]`: the newest N Glass GPU jobs as
// [chid, seq, submit_ns, begin_ns, end_ns] on PTIMER, plus a summary of the
// retained ring.
constexpr uint32_t kGlassTimelineDefaultRows = 16, kGlassTimelineMaxRows = 48;   // ~80 bytes a row; Out holds 6000
void GlassTimelineVerb(const char* arg) {
    if (!strcmp(arg, "reset")) {
        const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
        g_glassTimeline.Reset();
        IrqSpinLockRelease(&g_gpuStatsLock, irq);
    }
    uint32_t rows = kGlassTimelineDefaultRows;
    if (*arg >= '0' && *arg <= '9') {
        rows = 0;
        for (const char* p = arg; *p >= '0' && *p <= '9' && rows <= kGlassTimelineMaxRows; ++p) rows = rows * 10 + uint32_t(*p - '0');
        if (rows > kGlassTimelineMaxRows) rows = kGlassTimelineMaxRows;
    } else if (*arg && strcmp(arg, "reset")) {
        DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"glass timeline expects a row count or reset\"}\n");
        return;
    }
    static glass::Timeline copy;   // verbs are serialized (g_busy); too large for the stack
    static uint64_t scratch[glass::kRecords];
    {
        const auto irq = IrqSpinLockAcquire(&g_gpuStatsLock);
        copy = g_glassTimeline;
        IrqSpinLockRelease(&g_gpuStatsLock, irq);
    }
    const auto sum = copy.Summarize(scratch);
    Out o;
    o.raw("{\"nv_gsp\":\"glass_timeline\"");
    o.ks("clock", "PTIMER ns (host semaphore RELEASE_TIMESTAMP), the clock of NVK breadcrumbs and NVK_BROOK_GETPARAM_GPU_TIME");
    o.kd("now_ns", g_rmRunning ? NvdPtimerNs() : 0);
    o.kd("total", copy.Total()); o.kd("held", copy.Held());
    o.kd("missing", copy.Missing()); o.kd("implausible", copy.Implausible());
    auto pct = [&](const char* key, const glass::Percentiles& p) {
        o.k(key); o.raw("{"); o.kd("n", p.n); o.kd("p50", p.p50 / 1000); o.kd("p95", p.p95 / 1000); o.kd("max", p.max / 1000); o.raw("}");
    };
    pct("duration_us", sum.duration); pct("queue_us", sum.queue); pct("gap_us", sum.gap);
    o.k("rows"); o.raw("[");
    const uint32_t held = copy.Held(), shown = rows < held ? rows : held;
    for (uint32_t i = held - shown; i < held; ++i) {
        const auto& r = copy.At(i);
        o.raw(i == held - shown ? "[" : ",[");
        o.dec(r.chid); o.raw(","); o.dec(r.seq); o.raw(","); o.dec(r.submit_ns); o.raw(",");
        o.dec(r.begin_ns); o.raw(","); o.dec(r.end_ns); o.raw("]");
    }
    o.raw("]");
    o.ks("scope", "every EXEC on the Glass renderer's channel; begin = host front end reached the job (no WFI: "
                  "Glass holds the runlist slot), end = semaphore release after WFI; queue = begin - CPU submit; "
                  "gap = next begin - previous end on the channel. Channel-switch/preemption records are not exposed "
                  "by GSP-RM 570 controls used here (FECS context-switch trace not wired): a gap is idle or switched-out, not distinguished");
    o.send();
}
const nvdrm::Backend g_nvdBackend{nullptr, NvdVramAlloc, NvdVramFree, NvdSysAlloc, NvdSysFree, NvdVasCreate, NvdVasDestroy,
                                  NvdVasMap, NvdVasUnmap, NvdVasFlush, NvdChanCreate, NvdChanDestroy, NvdChanSubmit,
                                  NvdChanCompleted, NvdChanError, NvdVramAllocVisible, NvdMemoryStats, NvdCaptureRead,
                                  NvdL2Flush, NvdGpuTimeNs, NvdChanZcullCtxswBound};

// `nv-gsp gr clear vas2 [1|2]` (27 Nov NVK Xid 44 A/B): NVK's kernel path without NVK. One VAS
// from NvdVasCreate, N GR channels from NvdChanCreate (1 or 2, default 2; as nv-drm makes them
// for NVK), a 256x256 pitch target and a push buffer mapped with NvdVasMap, the known-good clear
// submitted through NvdChanSubmit on the last channel, then on the first. Pixels read via PRAMIN.
uint32_t ReadCompletionLeaf(uint32_t vector) {
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    auto* const leaf = g_bus.Map(TuringVfnLeafStatus(vector));
    const uint32_t status = leaf ? *leaf : ~0u;
    NvAuxRelease(lock);
    return status;
}

uint32_t g_testedCompletionVector = ~0u;
void GrVas2(uint32_t nchan, bool priv = false, const GrCompletionRoute* route = nullptr) {
    namespace h = rm570::host;
    Out o;
    if (route) {
        o.raw("{\"nv_gsp\":\"gpu completion probe\"");
        o.kd("gr0_nonstall", route->vector);
        o.kh("vfn_mask", TuringVfnLeafMask(route->vector));
    } else {
        o.raw("{\"nv_gsp\":\"gr clear vas2\"");
    }
    o.kd("channels", nchan); o.kb("priv_reg", priv); o.kd("chanmode", 2);
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c || !g_rmRunning || !g_gr.up) { o.ks("refused", "needs GSP-RM and gr golden this boot"); o.send(); return; }
    uint32_t vas = 0, ch[2] = {~0u, ~0u}, made = 0; uint64_t rt = 0, push = 0;
    const char* status = "ok";
    const uint32_t W = 256, H = 256, pitch = W * 4; const uint64_t rt_bytes = 0x200000, va_rt = 0x1000000000ull, va_push = 0x1000200000ull;
    bool vas_ok = false;
    uint32_t done_ok = 0, sample = 0;
    if (!NvdVasCreate(nullptr, 0, 0, &vas)) { status = "VAS create"; goto out; }
    vas_ok = true;
    for (; made < nchan; ++made) if (!NvdChanCreate(nullptr, vas, 1, &ch[made])) { status = "channel create"; goto out; }
    if (!NvdVramAlloc(nullptr, rt_bytes, rt_bytes, &rt)) { status = "VRAM"; goto out; }
    if (!NvdVasMap(nullptr, vas, va_rt, nvdrm::Aper::Vram, rt, 0, rt_bytes, 0)) { status = "map target"; goto out; }
    if (!NvdSysAlloc(nullptr, 0x1000, &push)) { status = "push sysmem"; goto out; }
    if (!NvdVasMap(nullptr, vas, va_push, nvdrm::Aper::Sys, push, 0, 0x1000, 0)) { status = "map push"; goto out; }
    if (!NvdVasFlush(nullptr, vas)) { status = "flush"; goto out; }
    for (uint32_t pass = 0; pass < (route ? 2u : nchan); ++pass) {
        const uint32_t k = route ? 0 : nchan - 1 - pass;   // last channel first, as NVK's chid 9
        uint32_t* w = reinterpret_cast<uint32_t*>(PhysToVirt(PhysicalAddress(reinterpret_cast<NvDrmSysPages*>(push)->phys)).raw());
        uint32_t n = 0;
        auto m1 = [&](uint32_t mthd, uint32_t v) { w[n++] = h::IncHeader(0, mthd, 1); w[n++] = v; };
        const float col[2][4] = {{1, 0, 1, 1}, {0, 1, 1, 1}};
        const uint32_t want = pass ? 0xff00ffffu : 0xffff00ffu;
        w[n++] = h::IncHeader(0, 0, 1); w[n++] = rm570::gr::TURING_A;
        if (priv) {   // 27 Nov NVK Xid 44 hypothesis: NVK's init SET_PRIV_REG (MME macro 22) as plain methods:
            // WAIT_FOR_IDLE, MME scratch FALCON_0..2 = {0, value 0, mask 8}, SET_FALCON04 = 0x419ba4
            // (FECS firmware writes the priv reg and sets scratch 0 to 1), then NOPs
            m1(0x0110, 0);
            w[n++] = h::IncHeader(0, 0x3400, 3); w[n++] = 0; w[n++] = 0; w[n++] = 8;
            m1(0x2310, 0x419ba4);
            for (int q = 0; q < 16; ++q) m1(0x0100, 0);
        }
        w[n++] = h::IncHeader(0, gr3d::SET_COLOR_TARGET_A0, 8); w[n++] = uint32_t(va_rt >> 32); w[n++] = uint32_t(va_rt);
        w[n++] = pitch; w[n++] = H; w[n++] = gr3d::FORMAT_A8R8G8B8; w[n++] = gr3d::MEMORY_LAYOUT_PITCH; w[n++] = 1; w[n++] = 0;
        m1(gr3d::SET_CT_SELECT, 1); m1(gr3d::SET_ZT_SELECT, 0);
        w[n++] = h::IncHeader(0, gr3d::SET_SURFACE_CLIP_HORIZONTAL, 2); w[n++] = W << 16; w[n++] = H << 16;
        w[n++] = h::IncHeader(0, gr3d::SET_WINDOW_OFFSET_X, 2); w[n++] = 0; w[n++] = 0;
        m1(gr3d::SET_SCISSOR_ENABLE0, 0); m1(gr3d::SET_CLEAR_SURFACE_CONTROL, 0); m1(gr3d::SET_RENDER_ENABLE_C, gr3d::RENDER_ENABLE_TRUE);
        w[n++] = h::IncHeader(0, gr3d::SET_COLOR_CLEAR_VALUE0, 4);
        for (int q = 0; q < 4; ++q) w[n++] = GrF(col[pass & 1][q]);
        m1(gr3d::CLEAR_SURFACE, gr3d::CLEAR_RGBA);
        FlushRange(reinterpret_cast<const uint8_t*>(w), n * 4);
        const uint64_t va = va_push; const uint32_t dw = n; const uint8_t np = 0;
        const uint32_t seq = route ? pass + 1 : 1;
        const bool notify = route && pass == 1;
        if (route) {
            const uint32_t before = ReadCompletionLeaf(route->vector);
            o.kh(notify ? "notify_before" : "control_before", before);
            if (before == ~0u || (before & TuringVfnLeafMask(route->vector))) {
                status = "completion route unavailable or pending before submit";
                goto out;
            }
        }
        if (!NvdChannelSubmit(ch[k], &va, &dw, &np, 1, seq, notify)) { status = "submit"; goto out; }
        const uint64_t end = NowUs() + 2000000;
        while (NowUs() < end && int32_t(NvdChanCompleted(nullptr, ch[k]) - seq) < 0 && !NvdChanError(nullptr, ch[k])) {
            SchedulerSleepMs(1);
            FlushRange(nvd::g_chan[ch[k]].sem.cpu, 64);
        }
        if (NvdChanError(nullptr, ch[k])) { status = pass ? "channel error (second pass)" : "channel error (first pass)"; goto out; }
        if (int32_t(NvdChanCompleted(nullptr, ch[k]) - seq) < 0) { status = pass ? "timeout (second pass)" : "timeout (first pass)"; goto out; }
        {
            NvAuxLock* lock = NvAuxSharedLock(); NvAuxAcquire(lock);
            Pramin<Bar0Bus> pr(g_bus, *c);
            sample = pr.rd32(rt + uint64_t(H / 2) * pitch + (W / 2) * 4);
            pr.Restore(); NvAuxRelease(lock);
        }
        if (sample != want) { status = pass ? "wrong pixels (second pass)" : "wrong pixels (first pass)"; goto out; }
        ++done_ok;
        if (route) {
            const uint32_t mask = TuringVfnLeafMask(route->vector);
            uint32_t after = ReadCompletionLeaf(route->vector);
            if (notify) {
                const uint64_t until = NowUs() + 20000;
                while (!(after & mask) && NowUs() < until) {
                    SchedulerSleepMs(1);
                    after = ReadCompletionLeaf(route->vector);
                }
            }
            o.kh(notify ? "notify_after" : "control_after", after);
            if (after == ~0u || bool(after & mask) != notify) {
                status = notify ? "expected non-stall leaf did not assert" :
                                  "non-stall leaf asserted without request";
                goto out;
            }
        }
    }
out:
    if (route && done_ok == 2 && !strcmp(status, "ok")) g_testedCompletionVector = route->vector;
    o.ks("status", status); o.kd("passes_ok", done_ok); o.kh("sample", sample);
    for (uint32_t k = 0; k < made; ++k) { o.k(k ? "chid1" : "chid0"); o.dec(nvd::g_chan[ch[k]].chid); }
    for (uint32_t k = made; k-- > 0;) NvdChanDestroy(nullptr, ch[k]);
    if (!vas_ok || NvdVasDestroy(nullptr, vas)) {
        if (push) NvdSysFree(nullptr, push);
        if (rt) NvdVramFree(nullptr, rt, rt_bytes);
    }
    KPrintf("nv-gsp: gr clear vas2 (%u channel(s)): %s, %u pass(es) ok\n", nchan, status, done_ok);
    o.send();
}
}  // namespace

bool NvGpuTelemetryRead(nvtelem::Sample* out) {
    return out && g_telemPub.Read(*out) && nvtelem::SampleFresh(*out, NowUs() / 1000);
}
uint32_t NvGpuTelemetryProcText(char* out, uint32_t cap) {
    nvtelem::Sample s;
    if (!g_telemPub.Read(s)) s = nvtelem::Sample{};
    return nvtelem::FormatProc(s, NowUs() / 1000, out, cap);
}
bool NvGspMapVisibleVram(uint64_t vram, uint64_t size, uint64_t offset,
                        uint64_t* physical, MappingBacking** life) {
    const uint64_t bar1 = __atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE);
    if (!bar1 || !VisibleSlot(vram) || (offset & 4095)) return false;
    const auto flags = IrqSpinLockAcquire(&g_visibleLock);
    const auto* bo = VisibleAt(vram);
    const bool ok = bo && bo->bytes == size && offset < size;
    if (ok) {
        const uint64_t barOffset = g_staticBar1Vram ? nvbar1::StaticBarOffset(vram - g_staticBar1Vram) : vram;
        *physical = g_dynamicBar1 ? offset : bar1 + barOffset + offset;
        *life = bo->life;
        MappingBackingRef(*life);
    }
    IrqSpinLockRelease(&g_visibleLock, flags);
    return ok;
}

bool NvGspFlushVisibleVram() {
    const uint64_t bar1 = __atomic_load_n(&g_visibleBar1, __ATOMIC_ACQUIRE);
    if (!bar1) return true;
    // An application may update coherent mapped memory on another CPU, then
    // submit from here. Drain every CPU before this EXEC can reach the poller.
    if (!ApicMemoryBarrierAllCpus()) return false;
    DrainBar1(bar1);
    return true;
}

namespace {
// `vram dump <offset> <bytes> <path>`: read-only. PRAMIN reads (one UC BAR0 round trip per
// word) under nv-aux in holds of about 1 ms, the window restored before each release, then
// the chunk goes to the file unlocked. Only the window base register is written (save/restore).
constexpr uint64_t kVramHoldUs = 1000;
constexpr uint32_t kVramStageBytes = 256u << 10, kVramGapMs = 1;
void VramDumpVerb(const char* args) {
    auto refuse = [](const char* why) {
        char b[320]; nvdump::Json j(b, sizeof(b), "nv_gsp", "vram dump"); j.kb("ok", false); j.ks("error", why); j.End(); DebugChannelSend(b);
    };
    nvdump::VramArgs a{};
    if (const char* e = nvdump::ParseVramArgs(args, &a)) { refuse(e); return; }
    if (!g_bus.bar0) { Gpu g{}; if (FindGpu(g)) g_bus.bar0 = g.bar0; }
    const ChipOps* c = g_bus.bar0 ? ChipForBoot0(g_bus.rd32(0)) : nullptr;
    if (!c) { refuse("no supported NVIDIA GPU"); return; }
    const bool fromStatic = g_staticValid && g_static.fb_length;
    const uint64_t vramBytes = fromStatic ? g_static.fb_length : FbSizeFromReg(g_bus.rd32(c->reg_fb_size));
    if (const char* e = nvdump::CheckVramRange(a.offset, a.bytes, vramBytes)) { refuse(e); return; }
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    const bool protectedRange = NvDispProtectedVramRangeLocked(a.offset, a.bytes);
    NvAuxRelease(lock);
    if (protectedRange) { refuse("range overlaps a protected scanout slot"); return; }
    const VirtualAddress va = VmmAllocPages(kVramStageBytes / 4096, VMM_WRITABLE | VMM_NO_EXEC, MemTag::KernelData, KernelPid);
    if (!va) { refuse("cannot allocate the staging buffer"); return; }
    uint32_t* stage = reinterpret_cast<uint32_t*>(va.raw());
    int error = 0;
    Vnode* file = VfsOpenModeChecked(a.path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC, 0644, &error);
    if (!file) { VmmFreePages(va, kVramStageBytes / 4096); refuse("cannot open the file"); return; }
    const uint64_t t0 = NowUs();
    uint64_t done = 0, fileOff = 0, holdMaxUs = 0, readUs = 0, writeUs = 0; uint32_t chunks = 0; int w = 0;
    nvdump::Fnv1a64 hash;
    bool protectionChanged = false;
    while (done < a.bytes && !w) {
        if (chunks) SchedulerSleepMs(kVramGapMs);
        const uint64_t want = a.bytes - done < kVramStageBytes ? a.bytes - done : kVramStageBytes;
        uint32_t words = 0;
        NvAuxAcquire(lock);
        if (NvDispProtectedVramRangeLocked(a.offset + done, want)) {
            protectionChanged = true;
            NvAuxRelease(lock);
            break;
        }
        const uint64_t h0 = NowUs();
        {
            g_bus.praminOperation = "vram dump";
            Pramin<Bar0Bus> pr(g_bus, *c);
            while (uint64_t(words) * 4 < want) {
                stage[words] = pr.rd32(a.offset + done + uint64_t(words) * 4); ++words;
                if (!(words & 255) && NowUs() - h0 >= kVramHoldUs) break;
            }
            pr.Restore();
            g_bus.praminOperation = nullptr;
        }
        const uint64_t hold = NowUs() - h0;
        NvAuxRelease(lock);
        readUs += hold; if (hold > holdMaxUs) holdMaxUs = hold; ++chunks;
        const uint64_t got = uint64_t(words) * 4;
        hash.Add(stage, got);
        const uint64_t w0 = NowUs();
        for (uint64_t put = 0; put < got && !w;) {
            const int n = VfsWrite(file, reinterpret_cast<uint8_t*>(stage) + put, got - put, &fileOff);
            if (n <= 0) w = n ? n : -5; else put += uint64_t(n);
        }
        writeUs += NowUs() - w0;
        if (!w) done += got;
    }
    VfsClose(file);
    VmmFreePages(va, kVramStageBytes / 4096);
    char b[768]; nvdump::Json j(b, sizeof(b), "nv_gsp", "vram dump");
    j.kb("ok", w == 0 && !protectionChanged);
    if (protectionChanged) j.ks("error", "range overlaps a protected scanout slot");
    if (w) { j.ks("error", "cannot write the file"); j.ki("vfs_error", w); }
    j.ks("path", a.path); j.kh("offset", a.offset); j.kd("requested", a.bytes); j.kd("bytes", done);
    j.kh("vram_bytes", vramBytes); j.ks("vram_size_from", fromStatic ? "gsp static info" : "fb size register");
    j.kh("fnv1a64", hash.h); j.kd("chunks", chunks); j.kd("hold_max_us", holdMaxUs); j.kd("read_us", readUs);
    j.kd("write_us", writeUs); j.kd("total_us", NowUs() - t0); j.End();
    DebugChannelSend(b);
}
void CompletionRouteVerb(bool submit = false);
void CompletionMsiVerb(int operation);
}  // namespace

bool NvGspHandle(const char* command) {
    constexpr char prefix[] = "bridge hardware nv-gsp ";
    if (strncmp(command, prefix, sizeof(prefix) - 1)) return false;
    const char* verb = command + sizeof(prefix) - 1;
    if (!MarkerSet("/etc/nv-gsp")) { DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"/etc/nv-gsp marker not set\"}\n"); return true; }
    constexpr char execDump[] = "gpu exec dump";
    if (!strncmp(verb, execDump, sizeof(execDump) - 1) &&
        (!verb[sizeof(execDump) - 1] || verb[sizeof(execDump) - 1] == ' ')) {
        if (DebugChannelReplyAuthenticated()) NvDrmExecDumpVerb(verb + sizeof(execDump) - 1);
        else DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"authenticated operator required\"}\n");
        return true;
    }
    if (__atomic_exchange_n(&g_busy, 1u, __ATOMIC_ACQUIRE)) { DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"busy\"}\n"); return true; }
    if (!strcmp(verb, "status")) Status();
    else if (!strcmp(verb, "p3")) P3();
    else if (!strcmp(verb, "fini")) Fini();
    else if (!strcmp(verb, "p4")) P4(false);
    else if (!strcmp(verb, "p4 keep-display")) P4(true);
    else if (!strncmp(verb, "static", 6) && (!verb[6] || verb[6] == ' ')) {
        uint32_t off = 0; for (const char* p = verb + 6; *p; ++p) if (*p >= '0' && *p <= '9') off = off * 10 + uint32_t(*p - '0');
        StaticVerb(off);
    }
    else if (!strcmp(verb, "bar1 map")) Bar1Verb(1, 16);
    else if (!strcmp(verb, "bar1 map 2m")) Bar1Verb(1, 21);
    else if (!strcmp(verb, "bar1 unmap")) Bar1Verb(2, 0);
    else if (!strcmp(verb, "bar1 status")) Bar1Verb(0, 0);
    else if (!strcmp(verb, "vm pages")) NvdPageStats();
    else if (!strcmp(verb, "vm census")) NvdPageCensusVerb("");
    else if (!strncmp(verb, "vm census ", 10)) NvdPageCensusVerb(verb + 10);
    else if (!strcmp(verb, "vm shadow")) NvdPtShadowVerb("");
    else if (!strncmp(verb, "vm shadow ", 10)) NvdPtShadowVerb(verb + 10);
    else if (!strcmp(verb, "gpu stats")) NvdGpuStatsVerb("");
    else if (!strcmp(verb, "glass priority")) GlassPriorityVerb("");
    else if (!strncmp(verb, "glass priority ", 15)) GlassPriorityVerb(verb + 15);
    else if (!strcmp(verb, "glass timeline")) GlassTimelineVerb("");
    else if (!strncmp(verb, "glass timeline ", 15)) GlassTimelineVerb(verb + 15);
    else if (!strcmp(verb, "gpu waits")) NvdGpuWaitsVerb();
    else if (!strcmp(verb, "gpu completion route")) CompletionRouteVerb();
    else if (!strcmp(verb, "gpu completion probe")) {
        if (DebugChannelReplyAuthenticated() && CompletionIrqRequested())
            CompletionRouteVerb(true);
        else DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"authenticated operator and completion IRQ marker required\"}\n");
    }
    else if (!strcmp(verb, "gpu completion status")) CompletionMsiVerb(0);
    else if (!strcmp(verb, "gpu completion arm") || !strcmp(verb, "gpu completion disarm") ||
             !strcmp(verb, "gpu completion arm-no-rearm")) {
        if (DebugChannelReplyAuthenticated() && CompletionIrqRequested())
            CompletionMsiVerb(!strcmp(verb, "gpu completion arm") ? 1 :
                              !strcmp(verb, "gpu completion disarm") ? -1 : 2);
        else DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"authenticated operator and completion IRQ marker required\"}\n");
    }
    else if (!strncmp(verb, "gpu stats ", 10)) NvdGpuStatsVerb(verb + 10);
    else if (!strncmp(verb, "vram dump", 9) && (!verb[9] || verb[9] == ' ')) VramDumpVerb(verb + 9);
    else if (!strcmp(verb, "vm heap")) NvdHeapStats(0);
    else if (!strncmp(verb, "vm heap ", 8)) {
        uint32_t offset = 0;
        const char* p = verb + 8;
        while (*p >= '0' && *p <= '9' && offset < 1000000)
            offset = 10 * offset + uint32_t(*p++ - '0');
        if (*p || p == verb + 8)
            DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"vm heap expects a decimal owner offset\"}\n");
        else NvdHeapStats(offset);
    }
    else if (!strncmp(verb, "p5", 2) && (!verb[2] || verb[2] == ' ')) {
        // p5 [chid N] [dev]
        uint32_t chid = kM2Chid; bool dev = false;
        const char* q = Find(verb, "chid ");
        if (q) { chid = 0; for (q += 5; *q >= '0' && *q <= '9'; ++q) chid = chid * 10 + uint32_t(*q - '0'); }
        if (Find(verb, " dev")) dev = true;
        const bool m3 = Find(verb, " m3") != nullptr;
        if (chid < 1 || chid > 511) DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"chid 1..511\"}\n");
        else P5(chid, dev, m3);
    }
    else if (!strcmp(verb, "gr golden")) GrVerb(1);
    else if (!strcmp(verb, "gr off")) GrVerb(2);
    else if (!strcmp(verb, "gr status")) GrVerb(0);
    else if (!strcmp(verb, "gr clear")) GrVerb(3);
    else if (!strcmp(verb, "gr compute")) GrVerb(4);
    else if (!strcmp(verb, "gr clear bl")) GrVerb(5);
    else if (!strcmp(verb, "gr clear hold")) GrVerb(6);
    else if (!strcmp(verb, "gr idle")) GrVerb(7);
    else if (!strcmp(verb, "gr mthdbuf vram") || !strcmp(verb, "gr mthdbuf sys") || !strcmp(verb, "gr mthdbuf sys-aligned")) {
        g_grMthdbufVram = verb[11] == 'v'; g_mthdbufAlign = !strcmp(verb, "gr mthdbuf sys-aligned");
        Out o; o.raw("{\"nv_gsp\":\"gr mthdbuf\""); o.ks("mthdbuf", g_grMthdbufVram ? "vram" : g_mthdbufAlign ? "sysmem, size-aligned" : "sysmem"); o.send();
    }
    else if (!strcmp(verb, "drm minobj on") || !strcmp(verb, "drm minobj off")) {
        nvd::g_minObjects = !strcmp(verb, "drm minobj on");
        DebugChannelSend(nvd::g_minObjects ? "{\"nv_gsp\":\"drm\",\"min_objects\":true}\n" : "{\"nv_gsp\":\"drm\",\"min_objects\":false}\n");
    }
    else if (!strcmp(verb, "drm zcull ctxsw status")) {
        Out o; o.raw("{\"nv_gsp\":\"drm zcull ctxsw\"");
        o.kb("boot_enabled", __atomic_load_n(&g_nvdZcullCtxsw, __ATOMIC_ACQUIRE)); o.kb("rm_running", g_rmRunning);
        const uint64_t geometry = __atomic_load_n(&g_zcullCtxGeometry, __ATOMIC_ACQUIRE);
        o.kb("geometry", (geometry >> 32) && uint32_t(geometry));
        o.kd("ctxsw_size", geometry >> 32);
        o.kd("ctxsw_align", uint32_t(geometry));
        o.kd("published_bound", __atomic_load_n(&g_zcullCtxLive, __ATOMIC_RELAXED));
        o.kd("stock_retries", __atomic_load_n(&g_zcullCtxRetry, __ATOMIC_RELAXED));
        o.kd("retained", __atomic_load_n(&g_zcullCtxRetained, __ATOMIC_RELAXED));
        o.kd("arena_owners", g_zcullCtxOwners.Count());
        o.kb("gr_reset_allowed", g_zcullCtxOwners.MayReset(false));
        o.kb("render_rm_uncertain", !g_zcullTransport.MayIssue());
        o.k("admissions"); o.raw("{");
        for (uint32_t i = 1; i < uint32_t(zcull::Stage::Count); ++i) {
            o.kd(zcull::StageName(zcull::Stage(i)), __atomic_load_n(&g_zcullCtxStages[i], __ATOMIC_RELAXED));
        }
        o.raw("}"); o.k("channels"); o.raw("[");
        bool first = true;
        for (uint32_t i = 0; i < nvd::kMaxChans; ++i) {
            const uint8_t status = __atomic_load_n(&g_zcullCtxChannels[i], __ATOMIC_ACQUIRE);
            const uint8_t stage = status & 127;
            if (!stage) continue;
            o.raw(first ? "{" : ",{"); first = false;
            o.kd("chid", nvd::kChidFirst + i);
            o.ks("admission", zcull::StageName(zcull::Stage(stage - 1)));
            o.kb("stock_retry", (status & 128) != 0);
            o.raw("}");
        }
        o.raw("]"); o.send();
    }
    else if (!strcmp(verb, "drm zcull on") || !strcmp(verb, "drm zcull off") || !strcmp(verb, "drm zcull status")) {
        // Live A/B switch for GET_ZCULL_INFO: NVK reads it at device creation, so it applies to
        // Vulkan processes started afterwards.
        if (strcmp(verb, "drm zcull status")) __atomic_store_n(&g_nvdZcull, !strcmp(verb, "drm zcull on"), __ATOMIC_RELEASE);
        const auto& z = g_nvdZcullInfo;
        Out o; o.raw("{\"nv_gsp\":\"drm zcull\"");
        o.kb("enabled", __atomic_load_n(&g_nvdZcull, __ATOMIC_ACQUIRE)); o.kb("rm_info", g_nvdZcullValid);
        o.kh("rm_status", g_nvdZcullRmStatus);
        o.kd("width_align_pixels", z.width_align_pixels); o.kd("height_align_pixels", z.height_align_pixels);
        o.kd("pixel_squares_by_aliquots", z.pixel_squares_by_aliquots); o.kd("aliquot_total", z.aliquot_total);
        o.kd("zcull_region_byte_multiplier", z.zcull_region_byte_multiplier);
        o.kd("zcull_region_header_size", z.zcull_region_header_size);
        o.kd("zcull_subregion_header_size", z.zcull_subregion_header_size); o.kd("subregion_count", z.subregion_count);
        o.kd("subregion_width_align_pixels", z.subregion_width_align_pixels);
        o.kd("subregion_height_align_pixels", z.subregion_height_align_pixels);
        o.kd("ctxsw_size", z.ctxsw_size); o.kd("ctxsw_align", z.ctxsw_align);
        o.send();
    }
    else if (!strcmp(verb, "fault dump")) FaultDump();
    else if (!strcmp(verb, "fault shadow on")) FaultShadowOn();
    else if (!strcmp(verb, "gr clear vas2") || !strcmp(verb, "gr clear vas2 2")) GrVas2(2);
    else if (!strcmp(verb, "gr clear vas2 1")) GrVas2(1);
    else if (!strcmp(verb, "gr clear vas2 priv")) GrVas2(1, true);
    else if (!strncmp(verb, "gr chanmode ", 12) && verb[12] >= '0' && verb[12] <= '2' && !verb[13]) {
        Out o; o.raw("{\"nv_gsp\":\"gr chanmode\""); o.kd("mode", 2);
        if (verb[12] != '2') o.ks("refused", "render channels require USER privilege");
        o.ks("meaning", "user with restricted map"); o.send();
    }
    else if (!strncmp(verb, "nocat ", 6)) { uint32_t k = 0; for (const char* q = verb + 6; *q >= '0' && *q <= '9'; ++q) k = k * 10 + uint32_t(*q - '0'); NocatVerb(k); }
    else if (!strcmp(verb, "perf status")) PerfVerb(0);
    else if (!strcmp(verb, "perf clock")) PerfClockVerb();
    else if (!strcmp(verb, "clk status") || !strcmp(verb, "clk")) ClkStatusVerb();
    else if (!strncmp(verb, "perf watch", 10)) {
        uint32_t v[2] = {250, 15}; int k = -1; const char* p = verb + 10;
        while (*p && k < 2) { while (*p == ' ') ++p; if (*p >= '0' && *p <= '9') { ++k; if (k < 2) { v[k] = 0; while (*p >= '0' && *p <= '9') v[k] = v[k] * 10 + uint32_t(*p++ - '0'); } } else break; }
        PerfWatchVerb(v[0], v[1]);
    }
    else if (!strcmp(verb, "perf sample on")) PerfSampleVerb("on");
    else if (!strcmp(verb, "perf sample rm on")) PerfSampleVerb("rm on");
    else if (!strcmp(verb, "perf sample rm off")) PerfSampleVerb("rm off");
    else if (!strcmp(verb, "perf sample") || !strcmp(verb, "perf sample status")) PerfSampleVerb("status");
    else if (!strncmp(verb, "perf levels ", 12)) {
        uint32_t level = 0, mask = 0; const char* p = verb + 12;
        while (*p >= '0' && *p <= '9') level = level * 10 + uint32_t(*p++ - '0');
        while (*p == ' ') ++p;
        if (p[0] == '0' && p[1] == 'x') p += 2;
        for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); ++p) mask = mask * 16 + uint32_t(*p <= '9' ? *p - '0' : *p - 'a' + 10);
        PerfLevelsVerb(level, *p ? 0u : mask);
    }
    else if (!strcmp(verb, "perf boost")) PerfVerb(1);
    else if (!strcmp(verb, "perf boost public")) PerfVerb(3);
    else if (!strcmp(verb, "perf boost public clear")) PerfBoostVerb(nvboost::BoostRequest::PublicClear, 0);
    else if (!strcmp(verb, "perf boost cuda clear")) PerfBoostVerb(nvboost::BoostRequest::CudaClear, 0);
    else if (!strcmp(verb, "perf boost cuda") || !strncmp(verb, "perf boost cuda ", 16)) {
        uint32_t s = 0; bool digits = true;
        for (const char* q = verb + 15; *q; ++q) { if (*q == ' ') continue; if (*q < '0' || *q > '9' || s > nvboost::kBoostDurationMaxSeconds) { digits = false; break; } s = s * 10 + uint32_t(*q - '0'); }
        if (!digits || s > nvboost::kBoostDurationMaxSeconds) DebugChannelSend("{\"nv_gsp\":\"perf boost\",\"refused\":\"expected perf boost cuda [1-3600 seconds]|cuda clear\"}\n");
        else PerfBoostVerb(nvboost::BoostRequest::Cuda, s);
    }
    else if (!strcmp(verb, "perf tdp")) PerfTdpVerb("");
    else if (!strncmp(verb, "perf tdp ", 9)) PerfTdpVerb(verb + 9);
    else if (!strcmp(verb, "perf clear")) PerfVerb(2);
    else if (!strcmp(verb, "perf hold")) PerfHoldVerb("");
    else if (!strncmp(verb, "perf hold ", 10)) PerfHoldVerb(verb + 10);
    else if (!strcmp(verb, "ce-present on")) CePresentVerb(1);
    else if (!strcmp(verb, "ce-present off")) CePresentVerb(2);
    else if (!strcmp(verb, "ce-present status")) CePresentVerb(0);
    else if (!strncmp(verb, "log ", 4)) {
        char which[8]{}; uint32_t i = 0; const char* p = verb + 4;
        while (*p && *p != ' ' && i < 7) which[i++] = *p++;
        uint32_t off = 0; while (*p == ' ') ++p;
        for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); ++p) off = off * 16 + uint32_t(*p <= '9' ? *p - '0' : *p - 'a' + 10);
        Log(which, off);
    }
    else if (!strncmp(verb, "trace", 5) && (!verb[5] || verb[5] == ' ')) {
        uint32_t from = 0; for (const char* p = verb + 5; *p; ++p) if (*p >= '0' && *p <= '9') from = from * 10 + uint32_t(*p - '0');
        Trace(from);
    } else DebugChannelSend("{\"nv_gsp\":\"error\",\"msg\":\"Expected status|p3|p4 [keep-display]|fini|static [off]|bar1 map [2m]|unmap|status|p5|log|trace [from]\"}\n");
    __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    return true;
}

#include "nv_gsp_runtime_features.inc"

bool NvGspFeatureImageDefault(unsigned index, char* out, unsigned capacity) {
    if (index >= features::kFlagCount || !capacity || !NvDrmNodeEnabled()) return false;
    const auto option = RuntimeOptionFor(index);
    if (option != RuntimeOption::Invalid) {
        if (!RuntimeOptionSupported(option)) return false;
        const RuntimePolicyLock lock;
        if (!lock.acquired || !g_rmRunning || g_finiDone || capacity < NvRuntimeFeatureValueSize) return false;
        char value[NvRuntimeFeatureValueSize]{};
        FormatRuntimeOption(option, RuntimeValue(option, {}), value);
        strcpy(out, value);
        return true;
    }
    const auto& flag = features::kFlags[index];
    if (!strcmp(flag.name, "nv-drm-zcull-ctxsw")) {
        if (capacity < 4) return false;
        strcpy(out, g_nvdZcullCtxswImage ? "on" : "off");
        return true;
    }
    if (strncmp(flag.name, "nv-drm-bar1-", 12)) return false;
    const auto config = Bar1ImageOptions();
    if (!strcmp(flag.name, "nv-drm-bar1-mode")) {
        const auto mode = config.strict ? (config.aperture ? "aperture" : "strict") :
                          config.pool && !config.aperture ? "pool" : "legacy";
        if (strlen(mode) >= capacity) return false;
        strcpy(out, mode);
        return true;
    }
    if (!strcmp(flag.name, "nv-drm-bar1-max-bo-kib")) {
        if (capacity < 6) return false;
        unsigned value = config.programs.max_bo_kib;
        char reverse[6]{};
        unsigned digits = 0;
        do {
            reverse[digits++] = char('0' + value % 10);
            value /= 10;
        } while (value);
        for (unsigned i = 0; i < digits; ++i) out[i] = reverse[digits - i - 1];
        out[digits] = 0;
        return true;
    }
    if (config.programs.used > capacity) return false;
    for (unsigned i = 0; i < config.programs.used; ++i)
        out[i] = config.programs.names[i] ? config.programs.names[i] : ',';
    const auto size = config.programs.used ? config.programs.used - 1 : 0;
    out[size] = 0;
    return features::ValidateValue(flag, {out, size});
}

namespace {
template <typename F> bool DpWithRmLocked(F cb)
{
    if (!g_rmRunning || !g_rm || !g_staticValid || g_finiDone) return false;
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c) return false;
    // The display and CE share nv-aux. Bound the entire operation.
    g_rm->wait_deadline_us = NowUs() + 75000;
    RmWait wait;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    return cb(api);
}

GrCompletionRoute ReadCompletionRoute(uint32_t& status, uint32_t& count, bool& read)
{
    GrCompletionRoute route{0, "RM interrupt table unavailable"};
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    read = DpWithRmLocked([&](LiveRmApi& api) {
        static RmInterruptTable table;
        table = {};
        const bool ok = api.Control(g_static.h_internal_client, g_static.h_internal_subdevice,
                                    kRmGetInterruptTable, &table, sizeof(table));
        status = api.status;
        if (ok) {
            count = table.count;
            route = FindGrCompletionRoute(table);
        }
        return ok;
    });
    NvAuxRelease(lock);
    return route;
}

constexpr uint8_t kNvCompletionMsi = 67;
struct CompletionMsi {
    Gpu gpu;
    PciMsiLayout layout;
    uint8_t cap;
    uint16_t command, control, data;
    uint32_t address, upper, mask;
    volatile uint32_t *topEnable, *topDisable, *topPending, *leaf, *leafEnable, *leafDisable, *rearm;
    uint64_t firstPush, firstHandled;
    bool rearmEach;
    uint32_t topBit, leafBit;
    bool ownLeaf, installed;
};
CompletionMsi g_completionMsi{};
IrqSpinLock g_completionMsiLock;
uint64_t g_completionInterrupts = 0, g_completionRejected = 0, g_completionRearms = 0;
uint64_t g_completionIrqTick = 0;
uint32_t g_completionIrqThisTick = 0;

extern "C" void NvCompletionIsrInner() {
    const auto flags = IrqSpinLockAcquire(&g_completionMsiLock);
    const auto& irq = g_completionMsi;
    if (irq.installed && __atomic_load_n(&g_completionMsiNotify, __ATOMIC_RELAXED)) {
        const uint32_t pending = *irq.leaf;
        const uint64_t tick = ApicTickCount();
        if (tick != g_completionIrqTick) {
            g_completionIrqTick = tick;
            g_completionIrqThisTick = 0;
        }
        if (pending != ~0u && (pending & irq.leafBit) && ++g_completionIrqThisTick <= 128) {
            AckTuringCompletion(irq.topDisable, irq.leaf, irq.topEnable,
                                irq.rearmEach ? irq.rearm : nullptr, irq.topBit, irq.leafBit);
            if (irq.rearmEach) ++g_completionRearms;
            ++g_completionInterrupts;
            NvDrmCompletionIrqNotify();
        } else {
            // Poll if the source is unexpected or produces an interrupt storm.
            *irq.topDisable = irq.topBit;
            if (irq.rearmEach) { *irq.rearm = 0; ++g_completionRearms; }
            (void)*irq.topEnable;
            PciConfigWrite16(irq.gpu.bus, irq.gpu.dev, irq.gpu.fn, irq.cap + 2, irq.control);
            __atomic_store_n(&g_completionMsiNotify, false, __ATOMIC_RELEASE);
            ++g_completionRejected;
            NvDrmCompletionIrqSetActive(false);
        }
    }
    IrqSpinLockRelease(&g_completionMsiLock, flags);
    ApicSendEoi();
}
IRQ_NAKED_HANDLER(NvCompletionIsr, NvCompletionIsrInner)

void StopCompletionIrq() {
    const auto flags = IrqSpinLockAcquire(&g_completionMsiLock);
    auto& irq = g_completionMsi;
    if (irq.installed) {
        __atomic_store_n(&g_completionMsiNotify, false, __ATOMIC_RELEASE);
        *irq.topDisable = irq.topBit;
        if (irq.ownLeaf) *irq.leafDisable = irq.leafBit;
        (void)*irq.topEnable;
        const auto b = irq.gpu.bus, d = irq.gpu.dev, f = irq.gpu.fn;
        PciConfigWrite16(b, d, f, irq.cap + 2, irq.control);
        PciConfigWrite32(b, d, f, irq.cap + 4, irq.address);
        if (irq.layout.upper) PciConfigWrite32(b, d, f, irq.layout.upper, irq.upper);
        PciConfigWrite16(b, d, f, irq.layout.data, irq.data);
        if (irq.layout.mask) PciConfigWrite32(b, d, f, irq.layout.mask, irq.mask);
        PciConfigWrite16(b, d, f, 4, irq.command);
        irq.installed = false;
        NvDrmCompletionIrqSetActive(false);
    }
    IrqSpinLockRelease(&g_completionMsiLock, flags);
}

const char* ArmCompletionIrq(const GrCompletionRoute& route, bool rearmEach) {
    if (!NvDrmNodeEnabled()) return "renderD130 is unavailable";
    if (!route.notificationTree || route.vector != g_testedCompletionVector)
        return "route needs a successful completion probe on this boot";
    if (g_completionMsi.installed) return "disarm the previous attempt first";
    CompletionMsi irq{};
    if (!FindGpu(irq.gpu) || irq.gpu.bar0 != g_bus.bar0) return "GPU PCI function mismatch";
    const auto b = irq.gpu.bus, d = irq.gpu.dev, f = irq.gpu.fn;
    irq.command = PciConfigRead16(b, d, f, 4);
    if (!(PciConfigRead16(b, d, f, 6) & (1u << 4))) return "PCI has no capability list";
    uint8_t cap = PciConfigRead8(b, d, f, 0x34);
    for (unsigned hops = 0; cap >= 0x40 && cap <= 0xfc && !(cap & 3) && hops < 48; ++hops) {
        const uint8_t id = PciConfigRead8(b, d, f, cap);
        if (id == 0x11 && (PciConfigRead16(b, d, f, cap + 2) & 0x8000))
            return "PCI MSI-X is already enabled";
        if (id == 5) {
            if (irq.cap) return "duplicate MSI capability";
            irq.cap = cap;
        }
        cap = PciConfigRead8(b, d, f, cap + 1);
    }
    if (cap || !irq.cap) return "MSI capability list invalid or absent";
    irq.control = PciConfigRead16(b, d, f, irq.cap + 2);
    if ((irq.control & 1) || !PciMsiRegisters(irq.cap, irq.control, irq.layout))
        return "MSI is already enabled or unavailable";

    const uint32_t leafStatus = TuringVfnLeafStatus(route.vector);
    const uint32_t pairedLeaves = TuringVfnLeafStatus(route.vector & ~63u);
    irq.topBit = TuringVfnTopMask(route.vector);
    irq.leafBit = TuringVfnLeafMask(route.vector);
    NvAuxLock* lock = NvAuxSharedLock();
    NvAuxAcquire(lock);
    irq.topEnable = g_bus.Map(kVfnTopEnable);
    irq.topDisable = g_bus.Map(kVfnTopDisable);
    irq.leaf = g_bus.Map(leafStatus);
    irq.leafEnable = g_bus.Map(leafStatus + 0x200);
    irq.leafDisable = g_bus.Map(leafStatus + 0x400);
    irq.topPending = g_bus.Map(kVfnTopStatus);
    irq.rearm = g_bus.Map(kTuringMsiRearm);
    irq.rearmEach = rearmEach;
    auto* lowEnable = g_bus.Map(pairedLeaves + 0x200);
    auto* highEnable = g_bus.Map(pairedLeaves + 0x204);
    // TU104 NV_PMC_INTR_EN, as well as the VFN gate, can feed host PCI delivery.
    const uint32_t pmcEnabled = g_bus.rd32(0x140) | g_bus.rd32(0x144);
    NvAuxRelease(lock);
    if (pmcEnabled) return "legacy PMC interrupt delivery is already enabled";
    if (!irq.topEnable || !irq.topDisable || !irq.leaf || !irq.leafEnable || !irq.leafDisable ||
        !irq.topPending || !irq.rearm || !lowEnable || !highEnable) return "completion MMIO unavailable";
    if (!CanOwnCompletionTree(route.vector, *irq.topEnable, *irq.topPending, *lowEnable, *highEnable))
        return "VFN CPU interrupt tree already in use";
    irq.ownLeaf = !(*irq.leafEnable & irq.leafBit);
    irq.address = PciConfigRead32(b, d, f, irq.cap + 4);
    if (irq.layout.upper) irq.upper = PciConfigRead32(b, d, f, irq.layout.upper);
    irq.data = PciConfigRead16(b, d, f, irq.layout.data);
    if (irq.layout.mask) irq.mask = PciConfigRead32(b, d, f, irq.layout.mask);
    irq.installed = true;
    const auto flags = IrqSpinLockAcquire(&g_completionMsiLock);
    irq.firstPush = __atomic_load_n(&g_completionFencePushes, __ATOMIC_RELAXED);
    irq.firstHandled = g_completionInterrupts;
    g_completionMsi = irq;
    g_completionIrqTick = ApicTickCount();
    g_completionIrqThisTick = 0;
    IdtInstallHandler(kNvCompletionMsi, reinterpret_cast<void*>(NvCompletionIsr));
    PciConfigWrite32(b, d, f, irq.cap + 4, 0xfee00000u | (uint32_t(ApicGetId()) << 12));
    if (irq.layout.upper) PciConfigWrite32(b, d, f, irq.layout.upper, 0);
    PciConfigWrite16(b, d, f, irq.layout.data, kNvCompletionMsi);
    if (irq.layout.mask) PciConfigWrite32(b, d, f, irq.layout.mask, irq.mask & ~1u);
    PciConfigWrite16(b, d, f, 4, uint16_t(irq.command | (1u << 10)));
    *irq.rearm = 0;
    ++g_completionRearms;
    // Clear only the source asserted by the completed probe.
    *irq.leaf = irq.leafBit;
    *irq.leafEnable = irq.leafBit;
    PciConfigWrite16(b, d, f, irq.cap + 2, irq.layout.enabled);
    NvDrmCompletionIrqSetActive(true);
    __atomic_store_n(&g_completionMsiNotify, true, __ATOMIC_RELEASE);
    *irq.topEnable = irq.topBit;
    const bool ok = *irq.topEnable == irq.topBit && (*irq.leafEnable & irq.leafBit) &&
                    (PciConfigRead16(b, d, f, irq.cap + 2) & 1);
    IrqSpinLockRelease(&g_completionMsiLock, flags);
    if (!ok) {
        StopCompletionIrq();
        return "PCI or VFN IRQ read-back failed";
    }
    return nullptr;
}

void CompletionMsiVerb(int operation) {
    Out out;
    out.raw("{\"nv_gsp\":\"gpu completion msi\"");
    if (operation > 0) {
        uint32_t status = 0, count = 0;
        bool read = false;
        const auto route = ReadCompletionRoute(status, count, read);
        const char* error = route.error ? route.error : ArmCompletionIrq(route, operation == 1);
        if (error) out.ks("reason", error);
    } else if (operation < 0) StopCompletionIrq();
    const auto flags = IrqSpinLockAcquire(&g_completionMsiLock);
    out.kb("armed", __atomic_load_n(&g_completionMsiNotify, __ATOMIC_ACQUIRE));
    const uint64_t pushes = __atomic_load_n(&g_completionFencePushes, __ATOMIC_RELAXED);
    out.kd("fence_pushes", pushes);
    out.kd("msi_rearms", g_completionRearms);
    if (const auto& irq = g_completionMsi; irq.installed) {
        const uint32_t leaf = *irq.leaf, top = *irq.topPending;
        out.kb("rearm_each", irq.rearmEach);
        out.kh("leaf_status", leaf);
        out.kh("top_status", top);
        out.kb("leaf_pending", leaf != ~0u && (leaf & irq.leafBit));
        out.kb("top_pending", top != ~0u && (top & irq.topBit));
        out.kd("arm_fence_pushes", pushes - irq.firstPush);
        out.kd("arm_handled", g_completionInterrupts - irq.firstHandled);
    }
    out.kd("handled", g_completionInterrupts);
    out.kd("unexpected", g_completionRejected);
    out.kd("watchdog_checks", NvDrmCompletionIrqWatchdogs());
    IrqSpinLockRelease(&g_completionMsiLock, flags);
    out.send();
}

void CompletionRouteVerb(bool submit)
{
    Out out;
    out.raw(submit ? "{\"nv_gsp\":\"gpu completion probe\"" : "{\"nv_gsp\":\"gpu completion route\"");
    uint32_t status = 0, count = 0;
    bool read = false;
    const auto route = ReadCompletionRoute(status, count, read);
    if (submit && !route.error) {
        GrVas2(1, false, &route);
        return;
    }
    out.kb("table_read", read);
    out.kh("rm_status", status);
    out.kd("entries", count);
    if (route.error) out.ks("reason", route.error);
    else {
        out.kd("gr0_nonstall", route.vector);
        out.kd("vfn_leaf", route.vector / 32);
        out.kb("notification_tree", route.notificationTree);
        out.kh("vfn_mask", TuringVfnLeafMask(route.vector));
        out.kh("vfn_status", ReadCompletionLeaf(route.vector));
    }
    out.send();
}
}

bool NvGspDpSubscribeLocked()
{
    return DpWithRmLocked([](LiveRmApi& api) {
        const auto client = g_static.h_internal_client;
        const auto subdevice = g_static.h_internal_subdevice;
        auto subscribe = [&](uint32_t handle, uint32_t index) {
            constexpr uint32_t callbackEx = 0x007e;
            struct EventAlloc {
                uint32_t client, source, cls, index;
                uint64_t callback;
            } params{client, 0, callbackEx, 0x04000000u | index, 0};
            if (!api.Alloc(client, subdevice, handle, callbackEx, &params, sizeof(params))) return false;
            struct Notification {
                uint32_t event, action;
                uint32_t state, info32, info16;
            } notify{index, 2, 0, 0, 0};
            if (api.Control(client, subdevice, 0x20800301, &notify, sizeof(notify))) return true;
            api.Free(client, subdevice, handle);
            return false;
        };
        g_dpHpdSubscribed = subscribe(kDpHpdObject, nvdisp::kRmHotplugNotify);
        g_dpIrqSubscribed = subscribe(kDpIrqObject, nvdisp::kRmDpIrqNotify);
        return g_dpHpdSubscribed && g_dpIrqSubscribed;
    });
}

uint32_t NvGspDpTakeEventsLocked(uint32_t& plug)
{
    const uint32_t mask = g_dpEventMask;
    plug = g_dpPlugMask;
    g_dpEventMask = g_dpPlugMask = 0;
    return mask;
}

// One NV5070 control on GSP-RM's NVC570 display object (nv_disp_underflow.h), allocated on first
// use on the internal device as nouveau's r535 disp oneinit does ((class << 16), no params) and
// never freed. Only the underflow GET/SET and read-only IMP GET pass; anything else is refused.
bool NvGspDispControlLocked(uint32_t cmd, void* params, uint32_t size, uint32_t& status)
{
    using namespace nvdisp;
    status = kRmStatusNoRm;
    const bool underflow = (cmd == kRmGetRgUnderflowProp || cmd == kRmSetRgUnderflowProp) && size == sizeof(RmUnderflowProp);
    const bool imp = cmd == kRmImpSetGetParameter && size == sizeof(RmImpParam) &&
                     static_cast<const RmImpParam*>(params)->operation == kImpGet;
    if (!underflow && !imp) { status = kRmStatusRefused; return false; }
    return DpWithRmLocked([&](LiveRmApi& api) {
        const auto client = g_static.h_internal_client;
        auto fail = [&](bool ok) { status = api.status ? api.status : ok ? 0 : kRmStatusTransport | uint32_t(api.q); return ok; };
        if (!g_dispObjectAllocated) {
            g_dispObjectAllocated = api.Alloc(client, g_static.h_internal_device, kRmDispObject, kRmDispClass, nullptr, 0);
            if (!g_dispObjectAllocated) {
                KPrintf("nv-gsp: NVC570 display object alloc failed (rm 0x%x)\n", api.status);
                return fail(false);
            }
            KPrintf("nv-gsp: NVC570 display object 0x%x allocated (underflow/IMP diagnostics)\n", kRmDispObject);
        }
        return fail(api.Control(client, kRmDispObject, cmd, params, size));
    });
}

// `nv-disp rm ...` spike verbs (nv_disp_rm.h): one RM_ALLOC / RM_CONTROL / RM_FREE on the
// caller's handles, each with its own 500 ms reply deadline. No allow-list: the verbs are gated
// by nv_disp_live.cpp (marker boot, prerequisites, direct driver down).
bool NvGspDispRmCallLocked(uint32_t kind, uint32_t client, uint32_t parent, uint32_t handle, uint32_t code,
                           void* params, uint32_t size, uint32_t& status)
{
    status = nvdisp::kRmStatusNoRm;
    if (!g_rmRunning || !g_rm || !g_staticValid || g_finiDone) return false;
    const ChipOps* c = ChipForBoot0(g_bus.rd32(0));
    if (!c) return false;
    g_rm->wait_deadline_us = NowUs() + 500000;
    RmWait wait;
    GspDoorbell<Bar0Bus, RmSync> bell{g_bus, *c, g_rmSync};
    alignas(8) static uint8_t scratch[kRmApiBuf];
    LiveRmApi api(g_rm->ch, g_rm->rx, g_rm->rxcap, wait, bell, scratch);
    const bool ok = kind == 0 ? api.Alloc(client, parent, handle, code, params, size)
                  : kind == 1 ? api.Control(client, handle, code, params, size)
                  : api.Free(client, parent, handle);
    status = api.status ? api.status : ok ? 0 : nvdisp::kRmStatusTransport | uint32_t(api.q);
    return ok;
}

bool NvGspColdDisplayRangeLocked(uint64_t bar1, uint64_t begin, uint64_t end)
{
    return NvGspDispRmInfoGet().rmUp && g_bar1Phys == bar1 && g_bar1Mapped &&
           g_bar1.ok() && g_bar1.invalidated && g_bar1.probes_equal == 3 &&
           g_vramLayoutReady && begin < end && end <= kDisplayVramEnd &&
           VramRangeIsClient(g_static, begin, end);
}

NvGspDispRmInfo NvGspDispRmInfoGet()
{
    NvGspDispRmInfo i{};
    i.rmUp = g_rmRunning && g_rm && g_staticValid && !g_finiDone;
    i.bar1Identity = g_bar1Mapped;
    i.internalRoot = g_dispObjectAllocated; i.internalCommon = g_dpDisplayAllocated;
    i.internalClient = g_static.h_internal_client; i.internalDevice = g_static.h_internal_device;
    i.internalSubdevice = g_static.h_internal_subdevice;
    return i;
}

// The internal client's NV04_DISPLAY_COMMON (the DP retrain's object, kept for the boot).
bool NvGspDispInternalCommonLocked(bool& allocated, uint32_t& status)
{
    allocated = false; status = 0;
    if (g_dpDisplayAllocated) return true;
    allocated = true;
    g_dpDisplayAllocated = NvGspDispRmCallLocked(0, g_static.h_internal_client, g_static.h_internal_device, kDpDisplayObject,
                                                 nvdisp::kRmDisplayCommonClass, nullptr, 0, status);
    return g_dpDisplayAllocated;
}

void NvGspSetSecondHook(void (*hook)()) { __atomic_store_n(&g_secondHook, hook, __ATOMIC_RELEASE); }

bool NvGspDpRetrainLocked(unsigned head, unsigned sor, unsigned link,
                          unsigned rate, unsigned lanes, uint8_t cap2, uint8_t cap3,
                          const nvdisp::DpRmStream& stream, nvdisp::DpRmResult& result, const char*& stage,
                          const nvdisp::DpRmTraceObserver* trace)
{
    result = {};
    stage = "invalid link";
    if (!nvdisp::DpLinkConfigValid(rate, lanes)) return false;
    stage = "RM unavailable";
    return DpWithRmLocked([&](LiveRmApi& api) {
        using namespace nvdisp;
        const auto client = g_static.h_internal_client;
        if (!g_dpDisplayAllocated) {
            stage = "display allocation";
            g_dpDisplayAllocated = api.Alloc(client, g_static.h_internal_device, kDpDisplayObject,
                                              kRmDisplayCommonClass, nullptr, 0);
            if (!g_dpDisplayAllocated) return false;
        }
        const auto control = [&](uint32_t cmd, void* params, uint32_t bytes) {
            result.command = cmd;
            result.controlOk = api.Control(client, kDpDisplayObject, cmd, params, bytes);
            result.status = api.status ? api.status : result.controlOk ? 0 :
                kRmStatusTransport | uint32_t(api.q);
            return result.controlOk;
        };
        struct ActiveObservation {
            uint64_t atUs;
            uint32_t id;
            unsigned generation;
            bool ok;
        };
        static ActiveObservation observed[2]{};
        const auto sample = [&](const char* phase, const DpRmCtrl* packet = nullptr, bool after = false) {
            if (!trace) return;
            DpRmTraceSample row{phase};
            if (packet) {
                row.training = true;
                row.wantedCommand = result.trainCommand;
                row.wantedData = result.trainData;
                row.command = packet->command;
                row.data = packet->data;
                row.error = packet->error;
                row.retryMs = packet->retryMs;
                row.status = after ? result.status : 0;
                row.controlOk = after && result.controlOk;
            }
            // Only the ordinary validated route query populates this cache.
            // An extra timed-out RM_CONTROL could leave a stale reply for
            // DP_CTRL, which uses the same outer RPC function.
            const uint64_t now = NowUs();
            for (unsigned index = 0; index < 2; ++index) {
                const auto& state = observed[index];
                if (state.generation == trace->generation && state.ok) {
                    row.activeOk |= 1u << index;
                    row.ids[index] = state.id;
                    row.ageUs[index] = now - state.atUs;
                }
            }
            trace->sample(trace->context, row);
        };
        stage = "active display";
        DpRmActive active{0, head, 0, 0};
        const bool gotActive = control(kRmGetActive, &active, sizeof(active));
        if (trace && head < 2) observed[head] = {NowUs(), active.displayId, trace->generation, gotActive};
        result.displayId = active.displayId;
        if (!gotActive || !active.displayId || (active.displayId & (active.displayId - 1))) {
            sample("no-active");
            return false;
        }
        DpRmOutput out{};
        out.displayId = active.displayId;
        stage = "SOR validation";
        if (!control(kRmGetOutput, &out, sizeof(out)) ||
            !DpRmRouteMatches(active, out, sor, link)) {
            sample("route-refused");
            return false;
        }
        auto train = DpRmTrainSink(active.displayId, rate, lanes, cap2, cap3);
        // Keep the sink training's framing consistent with the committed stream.
        if (!stream.enhancedFraming) train.command &= ~(1u << 7);
        result.trainCommand = train.command;
        result.trainData = train.data;
        const auto tracedControl = [&](uint32_t cmd, void* params, uint32_t bytes) {
            if (cmd == kRmDpCtrl) sample("before", &train);
            const bool ok = control(cmd, params, bytes);
            if (cmd == kRmDpCtrl && head == 0) sample("after", &train, true);
            return ok;
        };
        const bool ok = DpRmRestoreLink(tracedControl, train, stream, stage);
        result.trainError = train.error;
        if (!ok && (result.status == 0x03 || result.status == 0x17)) result.retryMs = train.retryMs;
        return ok;
    });
}

}  // namespace brook
