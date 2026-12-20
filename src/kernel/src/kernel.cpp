#include "last_gasp.h"
#include "platform/identity.h"
#include "brook_rust.h"
#if defined(BROOK_RUST_PANIC_TEST_HOOK)
// Feature-gated Rust export, kept out of the generated header.
extern "C" [[noreturn]] void brook_rust_test_runtime_panic(void);
#endif
#include "ia32_policy.h"
#include "platform/quirks.h"
#include "cpu_idle_policy.h"
#include "flight_recorder_runtime.h"
#include "session_lock.h"
#include "syscall_drm.h"
#include "hw_inventory.h"
#include "debug_hardware.h"
#if defined(BROOK_NV_DISPLAY)
#include "nv_disp_live.h"
#if defined(BROOK_NV_GSP)
#include "nv_gsp_live.h"
#endif
#endif
#include "boot_status.h"
#include "system_notification.h"
#include "boot_stick.h"
#include "boot_modules.h"
#include "boot_features.h"
#include "live_store.h"
#include "core_autodump.h"
#include "core_live_dump.h"
#include "fault_signal_log.h"
#include "lastlog.h"
#include "dell_input_diagnostics.h"
#include "desktop_identity.h"
namespace brook { void LifecycleChannelConfigure(); void LifecycleChannelStart(); }
#ifdef BROOK_DELL_ACPI_MONITOR
#include "dell_acpi_monitor.h"
#endif
#include "boot_protocol/boot_protocol.h"
#include "boot_protocol/efi_runtime_cache.h"
#include "boot_protocol/efi_runtime_mtrr.h"
#include "efi_runtime_inventory.h"
#include "efi_runtime_mapping.h"
#include "platform_power.h"
#include "serial.h"
#include "kprintf.h"
#include "thermal_runtime.h"
#include "panic.h"
#include "cpu.h"
#include "gdt.h"
#include "idt.h"
#include "memory/physical_memory.h"
#include "memory/oom_recovery.h"
#include "memory/virtual_memory.h"
#include "memory/heap.h"
#include "memory/file_object.h"
#include "memory/page_store_probe.h"
#include "memory/pageable_memory.h"
#include "acpi.h"
#include "tpm.h"
#include "apic.h"
#include "hard_lockup.h"
#include "input.h"
#include "keyboard.h"
#include "ksymtab.h"
#include "module.h"
#include "tty.h"
#include "font_atlas.h"
#include "device.h"
#include "pci.h"
#include "display_power.h"
#include "intel_vtd_observe.h"
#include "intel_bdw_scanout.h"
#include "ahci_observe.h"
#include "hda_observe.h"
#include "native_tsc_observe.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "device_storage_policy.h"
#include "generic_storage_boot.h"
#include "generic_running_pair.h"
#include "generic_data_check.h"
#include "generic_startup.h"
#endif
#include "ahci_readonly.h"
#include "ramdisk.h"
#include "fatfs_glue.h"
#include "vfs.h"
#include "cpu_idle.h"
#include "vfs_path.h"
#include "tmpfs.h"
#include "posix_mqueue.h"
#include "mount_namespace.h"
#include "compat_paths.h"
#include "virtio_blk.h"
#include "gpt.h"
#include "ahci_system_volume.h"
#include "panic_snapshot.h"
#if defined(BROOK_SSD_GUARD_CHECK)
#include "guard_checker_runner.h"
#endif
#include "syscall.h"
#include "process.h"
#include "scheduler.h"
#include "procfs.h"
#include "fatfs_vfs.h"
#include "writable_desktop.h"
#include "ext2_vfs.h"
#include "usb_system.h"
#include "volumes.h"
#include "fs/compressed_vfs.h"
#include "fs/ntfs_vfs.h"
#include "memory/file_page_cache.h"
#include "ext4_vfs.h"
#include "procfs_vfs.h"
#include "devtmpfs.h"
#include "device_discovery.h"
#include "net.h"
#include "compositor.h"
#include "serial_writer.h"
#include "profiler.h"
#include "smp.h"
#include "reset_cause.h"
#include "mouse.h"
#include "shell.h"
#include "boot_logo.h"
#include "klog.h"
#include "audio.h"
#if defined(BROOK_EMBEDDED_FAT_IMAGE)
#include "fat_test_image.h"
#endif
#include "fw_cfg.h"
#include "rtc.h"
#include "kvmclock.h"
#include "tsc_clock.h"
#include "vmware_clock.h"
#include "vmware_tools.h"
#include "vdso.h"
#include "watchdog.h"
#if defined(BROOK_SSD_AUTO_RECOVERY) || defined(BROOK_GENERIC_INSTALL)
#include "debug_overlay.h"
#endif
#if defined(BROOK_BRIDGE_V3)
#include "debug_bridge_v3.h"
#endif
#include "boot_timing_runtime.h"
#include "string.h"
#include "stall_watch.h"
#include "stall_record.h"
#include "sched_watchdog.h"
#include "fault_guard.h"
#include "cryptvol.h"
#include "debug_brkvol.h"
#include "boot_volume_key.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "usb_encrypted_backing.h"
#endif

// All kernel initialization and runtime — called by KernelMain after stack switch.
__attribute__((noreturn)) static void KernelMainBody(brook::BootProtocol* bootProtocol);

// Keep resolver reads, metadata and container binds on the same real initrd
// file. The initrd seeds it so this only needs an existing-file write.
static uint32_t g_resolverDns=0; // network-order DNS last written (0: fallback)
static void ConfigureResolverFile(uint32_t dns)
{
    char text[128];unsigned length=0;
    auto append=[&](const char* value){while(*value)text[length++]=*value++;};
    const uint32_t address=dns?brook::ntohl(dns):0x0a000203u;
    append("nameserver ");
    for(int shift=24;shift>=0;shift-=8) {
        const unsigned octet=(address>>shift)&255;
        if(octet>=100)text[length++]='0'+octet/100;
        if(octet>=10)text[length++]='0'+(octet/10)%10;
        text[length++]='0'+octet%10;
        if(shift)text[length++]='.';
    }
    append("\noptions single-request no-aaaa\n");
    // glibc caches the parsed file and reloads only when its inode, size,
    // mtime or ctime differ (resolv_conf.c file_change_detection). The FAT
    // initrd reports no timestamps, so a rewrite with the same length (for
    // example 10.0.2.3 -> 10.0.3.3) would leave every resolver, Chromium's
    // DnsConfigService included, on the stale server despite the inotify
    // event. Change the size on every rewrite with one extra newline.
    static uint32_t lastLength=0;
    if(length==lastLength)text[length++]='\n';
    // Normally the initrd seeds the file. An image without the seed (the
    // generic Dell capsule template had none) must still get one: create it
    // on the initrd rather than leave every glibc resolver on 127.0.0.1.
    bool created=false;
    auto* file=brook::VfsOpen("/etc/resolv.conf",brook::VFS_O_WRITE|brook::VFS_O_TRUNC);
    if(!file){
        file=brook::VfsOpen("/etc/resolv.conf",brook::VFS_O_WRITE|brook::VFS_O_TRUNC|brook::VFS_O_CREATE);
        created=file!=nullptr;
    }
    uint64_t offset=0;
    const int written=file?brook::VfsWrite(file,text,length,&offset):-2;
    if(file)brook::VfsClose(file);
    if(written==static_cast<int>(length)) {
        lastLength=length;
        g_resolverDns=dns;
    }
    else g_resolverDns=0; // let the refresh worker retry
    const uint32_t shown=address;
    static unsigned failures=0;
    if(written!=static_cast<int>(length)){
        if(failures++<3)brook::KLog("net: resolver file update failed (%d) nameserver=%u.%u.%u.%u; retrying",written,
                    shown>>24,(shown>>16)&255,(shown>>8)&255,shown&255);
    } else brook::KLog("net: resolver configuration %s nameserver=%u.%u.%u.%u (%u bytes)",
                     created?"created (initrd had no seed)":"ready",shown>>24,(shown>>16)&255,(shown>>8)&255,shown&255,length);
}

// DHCP may bind after the boot-time write (background DHCP on hardware):
// rewrite the resolver whenever the primary interface's DNS appears/changes.
static void ResolverRefreshWorker(void*)
{
    for(;;) {
        const uint32_t dns=brook::NetPrimaryDns();
        if(dns && dns!=g_resolverDns)ConfigureResolverFile(dns);
        brook::SchedulerSleepMs(1000);
    }
}

// ---------------------------------------------------------------------------
// IO Benchmark — measures sequential read throughput on a given VFS path.
// Outputs results to serial.  Uncomment RunIOBenchmarkSuite() call in boot
// sequence to enable.
// ---------------------------------------------------------------------------
#if 0 // benchmark (enable + uncomment RunIOBenchmarkSuite() call below)
static void RunIOBenchmark(const char* path, uint32_t readSize, bool warmup)
{
    using namespace brook;

    Vnode* vn = VfsOpen(path, 0);
    if (!vn) {
        SerialPrintf("BENCH: cannot open '%s'\n", path);
        return;
    }

    VnodeStat st;
    if (vn->ops->stat && vn->ops->stat(vn, &st) == 0) {
        SerialPrintf("BENCH: '%s' size=%u bytes\n", path, (unsigned)st.size);
    }

    // Allocate read buffer
    auto* buf = static_cast<uint8_t*>(kmalloc(readSize));
    if (!buf) {
        SerialPrintf("BENCH: alloc failed (%u)\n", readSize);
        VfsClose(vn);
        return;
    }

    if (warmup) {
        // Warm-up pass (populate caches)
        uint64_t off = 0;
        int64_t n;
        while ((n = VfsRead(vn, buf, readSize, &off)) > 0) {}
    }

    // Timed pass — sequential read of entire file
    uint64_t off = 0;
    uint64_t totalBytes = 0;
    uint64_t tStart = ApicTickCount();
    int64_t n;
    while ((n = VfsRead(vn, buf, readSize, &off)) > 0) {
        totalBytes += n;
    }
    uint64_t tEnd = ApicTickCount();
    uint64_t elapsedMs = tEnd - tStart;
    if (elapsedMs == 0) elapsedMs = 1;

    uint64_t kbPerSec = (totalBytes * 1000) / (elapsedMs * 1024);
    SerialPrintf("BENCH: '%s' %s read %u bytes in %u ms = %u KB/s (buf=%u)\n",
                 path, warmup ? "warm" : "cold",
                 (unsigned)totalBytes, (unsigned)elapsedMs,
                 (unsigned)kbPerSec, readSize);

    kfree(buf);
    VfsClose(vn);
}

static void RunIOBenchmarkSuite()
{
    using namespace brook;
    SerialPrintf("BENCH: === IO Benchmark Suite ===\n");

    // Cold reads (first access, no cache)
    static const uint32_t bufSizes[] = { 512, 4096, 16384, 65536, 262144 };
    for (uint32_t i = 0; i < 5; ++i) {
        RunIOBenchmark("/data/BENCH4M.DAT", bufSizes[i], false);
    }

    // Warm reads (second access, cached)
    for (uint32_t i = 0; i < 5; ++i) {
        RunIOBenchmark("/data/BENCH4M.DAT", bufSizes[i], true);
    }

    SerialPrintf("BENCH: === Suite complete ===\n");
}
#endif

// Deferred probe list: devices that couldn't be mounted during initial scan
// (e.g. ext4 VFS not yet registered). Re-probed after module loading.
struct DeferredProbe {
    brook::Device* dev;
    uint8_t pdrv;
    char label[24];
};
static DeferredProbe g_deferredProbes[16];
static uint32_t g_deferredCount = 0;

// Runs before scheduling for a volatile desktop, while the boot thread has
// explicit kernel filesystem authority. The later persistent-data path keeps
// its existing owners and never overwrites a user's settings.
static void PrepareDesktopHome()
{
    brook::VfsPath root{};
    if(brook::VfsPathRoot(&root))return;
    brook::VnodeStat homeVolume{};
    if (brook::VfsStatAt(root,root,"/data", &homeVolume) == 0 && homeVolume.isDir)
    {
        // Match experiment-image ownership for the current desktop UID.
        // Preserve existing home ownership; this is not account migration.
        uint32_t homeUid = brook::DesktopUid, homeGid = brook::DesktopGid;
        const char* directories[] = {"/data/home", "/data/home/.cache",
            "/data/home/.config", "/data/home/.config/brook", "/data/home/.local", "/data/home/.local/share"};
        for (const char* directory : directories)
        {
            brook::VnodeStat st{};
            if (brook::VfsStatAt(root,root,directory, &st) == 0 && st.isDir)
            {
                if (directory == directories[0]) { homeUid = st.uid; homeGid = st.gid; }
                continue;
            }
            if (brook::VfsMkdirAt(root,root,directory, 0755,0) != 0)
                brook::SerialPrintf("home: cannot create %s\n", directory);
            else if (brook::VfsChownAt(root,root,directory, homeUid, homeGid) != 0)
                brook::SerialPrintf("home: cannot set ownership of %s\n", directory);
        }
    }
    else brook::SerialPuts("home: persistent /data volume unavailable\n");
    const char* preferences="/data/home/.config/brook/settings.ini";
    brook::VnodeStat exists{},defaults{};
    if(brook::VfsStatAt(root,root,preferences,&exists)==-2 &&
       !brook::VfsStatAt(root,root,"/etc/desktop-defaults.ini",&defaults) && !defaults.isDir && defaults.size>0 && defaults.size<=4096) {
        char data[4096];uint64_t offset=0;auto* source=brook::VfsOpenAt(root,root,"/etc/desktop-defaults.ini",0,0,0,nullptr);
        const int bytes=source?brook::VfsRead(source,data,defaults.size,&offset):-1;
        if(source)brook::VfsClose(source);
        if(bytes==int(defaults.size)) {
            auto* target=brook::VfsOpenAt(root,root,preferences,brook::VFS_O_WRITE|brook::VFS_O_CREATE|brook::VFS_O_EXCL,0644,0,nullptr);
            if(target) {
                offset=0;const int result=brook::VfsWrite(target,data,bytes,&offset);brook::VfsClose(target);
                if(result!=bytes)brook::VfsRemoveAt(root,root,preferences,false);
                else brook::VfsChownAt(root,root,preferences,brook::DesktopUid,brook::DesktopGid);
            }
        }
    }
    brook::VfsPathRelease(root);
}
#if defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_GUARDED_DESKTOP)
namespace brook { void GuardTestPrepareDesktopHome() { PrepareDesktopHome(); } }
#endif
namespace brook { void UsbSystemPrepareDesktopHome() { PrepareDesktopHome(); } }

// Serial-only boot step timing: elapsed ms since the previous step.
[[maybe_unused]] static void BootStepTime(const char* step, uint64_t& since)
{
    const uint64_t now = brook::ApicTickCount();
    brook::SerialPrintf("BOOT step %s %lu ms\n", step, static_cast<unsigned long>(now - since));
    since = now;
}

// Probe a block device for a filesystem (FAT, ext4, or ext2), read BROOK.MNT,
// and mount at the specified path.  Returns true if mounted.
// When allowDefer is true, devices that fail to mount or find BROOK.MNT are
// queued for re-probe after module loading.
[[maybe_unused]] static bool ProbeAndMountDevice(const char* label, brook::Device* dev, uint8_t pdrv,
                                bool allowDefer = true)
{
    // NTFS (and BitLocker) volumes never reach a writable driver: they are
    // sealed read-only in the block layer and mounted at /media/<label>
    // (the device name without a label) by the volume manager.
    if (brook::NtfsProbeDevice(dev) != brook::NtfsProbeResult::None)
        return brook::VolumesMountNtfs(dev, brook::VolumeOrigin::BootProbe);
    uint32_t mountFlags=0;
    if(dev->name && dev->name[0]=='u' && dev->name[1]=='s' && dev->name[2]=='b') {
        if(auto* marker=brook::VfsOpen("/etc/usb-read-only")) {
            mountFlags=brook::MountReadOnly;brook::VfsClose(marker);
        }
    }
    const bool fatBound=mountFlags ?
        brook::FatFsBindBootReadOnlyDrive(pdrv,dev) : brook::FatFsBindDrive(pdrv,dev);
    bool mounted = fatBound && brook::VfsMount("/mnt/probe", "fatfs", pdrv);
    const char* fsType = "fatfs";

    if (!mounted) {
        Ext4BindDevice(pdrv, dev);
        mounted = brook::VfsMount("/mnt/probe", "ext4", pdrv);
        fsType = "ext4";
    }

    if (!mounted) {
        Ext2BindDevice(pdrv, dev);
        mounted = brook::VfsMount("/mnt/probe", "ext2", pdrv);
        fsType = "ext2";
    }

    if (!mounted) {
        // Queue for re-probe after modules load (ext4 may not be registered yet).
        if (allowDefer && g_deferredCount < 16) {
            auto& d = g_deferredProbes[g_deferredCount++];
            d.dev = dev;
            d.pdrv = pdrv;
            for (int i = 0; i < 23 && label[i]; ++i) d.label[i] = label[i];
            d.label[23] = '\0';
        }
        brook::SerialPrintf("%s — no recognized filesystem%s\n", label,
                           allowDefer ? " (deferred)" : "");
        return false;
    }

    brook::Vnode* mnt = brook::VfsOpen("/mnt/probe/BROOK.MNT");
    if (!mnt) {
        brook::SerialPrintf("%s — no BROOK.MNT, skipping\n", label);
        brook::VfsUnmount("/mnt/probe");
        // Defer for re-probe: a better driver loaded later may read the file.
        if (allowDefer && g_deferredCount < 16) {
            auto& d = g_deferredProbes[g_deferredCount++];
            d.dev = dev;
            d.pdrv = pdrv;
            for (int i = 0; i < 23 && label[i]; ++i) d.label[i] = label[i];
            d.label[23] = '\0';
        }
        return false;
    }

    char mntPath[64] = {};
    uint64_t off = 0;
    int n = brook::VfsRead(mnt, mntPath, sizeof(mntPath) - 1, &off);
    brook::VfsClose(mnt);

    if (n <= 0) {
        brook::SerialPrintf("%s — BROOK.MNT empty\n", label);
        brook::VfsUnmount("/mnt/probe");
        return false;
    }

    // Strip trailing whitespace/newline.
    for (int j = n - 1; j >= 0; --j) {
        if (mntPath[j] == '\n' || mntPath[j] == '\r' || mntPath[j] == ' ')
            mntPath[j] = '\0';
        else
            break;
    }

    brook::VfsUnmount("/mnt/probe");

    // Unmount any existing filesystem at this path (e.g. ext2 claimed it
    // before the ext4 module was loaded and re-probed the device).
    brook::VfsUnmount(mntPath);

    if (brook::VfsMountConfigured(mntPath, fsType, pdrv,mountFlags)) {
        brook::KPrintf("%s mounted at %s\n", label, mntPath);

        // /nix store must remain world-accessible regardless of user
        if (mntPath[0] == '/' && mntPath[1] == 'n' && mntPath[2] == 'i' &&
            mntPath[3] == 'x' && (mntPath[4] == '\0' || mntPath[4] == '/')) {
            brook::Ext2SetSkipPermChecks(pdrv, true);
        }

        // Read BROOK.CFG as sanity check.
        char cfgPath[80] = {};
        uint32_t plen = 0;
        while (mntPath[plen]) { cfgPath[plen] = mntPath[plen]; ++plen; }
        const char* suffix = "/BROOK.CFG";
        for (uint32_t j = 0; suffix[j]; ++j) cfgPath[plen++] = suffix[j];
        cfgPath[plen] = '\0';

        brook::Vnode* cfg = brook::VfsOpen(cfgPath);
        if (cfg) {
            char buf[256] = {};
            uint64_t coff = 0;
            int nr = brook::VfsRead(cfg, buf, sizeof(buf) - 1, &coff);
            brook::VfsClose(cfg);
            if (nr > 0)
                brook::KPrintf("%s (%d bytes): %s", cfgPath, nr, buf);
        }
        return true;
    }

    brook::KPrintf("%s — remount at %s failed\n", label, mntPath);
    return false;
}

// Global kernel CPU environment (needed to set syscall table after init).
// Non-static so the scheduler can update syscallStack on context switch.
KernelCpuEnv* g_kernelEnv = nullptr;

// BSP boot stack, in 4 KB pages (the stack switch in KernelMainBody). It
// carries the whole boot chain, including the VFS mounts. Debug (-O0) builds
// give every local and every temporary its own slot: VfsMountConfigureAs
// reserves about 26 KB (three value-initialised MountEntry temporaries) and
// Ext2OpenBacking about 6 KB, so 32 KB overflowed into the guard page while
// mounting ext2 (task #69). Measured Debug high-water mark at "BOOT: complete"
// in QEMU: about 38 KB, so 128 KB leaves over 3x headroom. Release frames
// share slots and keep 32 KB.
#if defined(BROOK_DEBUG)
static constexpr uint64_t BOOT_STACK_PAGES = 32; // 128 KB
#else
static constexpr uint64_t BOOT_STACK_PAGES = 8;  // 32 KB
#endif

// TSC at the first kernel instruction; read by boot_timing.cpp.
extern "C" { uint64_t g_kernelEntryTsc = 0; }

// Kernel entry point. Called by the bootloader via SysV ABI (argument in RDI).
// Immediately switches to a dedicated kernel stack, then tail-calls KernelMainBody.
extern "C" __attribute__((sysv_abi, noreturn)) void KernelMain(brook::BootProtocol* bootProtocol)
{
    // g_kernelStackTop: allocated in BSS (always mapped from kernel start).
    // Switch RSP before the compiler can spill bootProtocol anywhere on the old stack.
    // bootProtocol lives in RDI throughout; "noreturn" prevents the compiler generating
    // any callee-save/restore code that would reference the old stack after this.
    // Clobbers only RAX/RDX; RDI (bootProtocol) is untouched.
    __asm__ volatile("rdtsc\n\t"
                     "shlq $32, %%rdx\n\t"
                     "orq %%rdx, %%rax\n\t"
                     "movq %%rax, g_kernelEntryTsc(%%rip)\n\t" ::: "rax", "rdx", "memory");
    extern void* g_kernelStackTop;
    void* newSp = g_kernelStackTop;
    __asm__ volatile("movq %0, %%rsp\n\t" :: "r"(newSp) : "memory");
    KernelMainBody(bootProtocol);
    __builtin_unreachable();
}

__attribute__((noreturn)) static void KernelMainBody(brook::BootProtocol* bootProtocol)
{
    extern void* g_kernelStackTop;
    brook::SerialInit();
    brook::KPrintfInit();
    brook::KPuts("Brook kernel starting...\n");

    // Validate boot protocol
    if (bootProtocol == nullptr ||
        bootProtocol->magic != brook::BootProtocolMagic)
    {
        KernelPanic("Invalid boot protocol (ptr=%p magic=%lx expected=%lx)\n",
                    reinterpret_cast<void*>(bootProtocol),
                    bootProtocol ? static_cast<unsigned long>(bootProtocol->magic) : 0UL,
                    static_cast<unsigned long>(brook::BootProtocolMagic));
    }
    brook::BootTimingCaptureHandoff(bootProtocol);
    brook::PlatformIdentityCaptureHandoff(bootProtocol);
    brook::BootFeaturesCapture(bootProtocol);

    GdtInit();
    CpuInitFpu();
    CpuInitMemoryTypes();
    CpuInitSyscallMsrs(brook::SyscallGetEntryPoint());
    brook::KPuts("GDT+FPU+SYSCALL loaded\n");

    IdtInit(&bootProtocol->framebuffer);
    brook::KPuts("IDT loaded\n");

    if (!CpuInitExecuteDisable())
        KernelPanic("CPU execute-disable support is required before creating kernel page mappings");

    brook::PmmInit(bootProtocol);
    if (!brook::VmmInit(bootProtocol)) KernelPanic("Cannot construct or validate the kernel direct map");
    // Before anything else writes high memory: copy out the previous boot's
    // stall record (stall_record.h); the PMM already reserved its region.
    brook::StallRecordBootLoad();
    brook::LastGaspBootLoad();  // last-gasp breadcrumbs: previous boot report, then armed
    brook::CaptureBootVolumeKey(bootProtocol);
    brook::KPrintf("PMM ready: %u free pages (%u MB)\n",
                   static_cast<uint32_t>(brook::PmmGetFreePageCount()),
                   static_cast<uint32_t>((brook::PmmGetFreePageCount() * 4096) / (1024*1024)));

    brook::VmmInitFramebufferMemory(bootProtocol);
    const auto efiRuntime=brook::InspectEfiRuntime(bootProtocol);
    brook::SerialPrintf("efi-runtime: handoff=%s ranges=%u pages=%lu (not yet enabled)\n",
        efiRuntime.valid?"valid":"unavailable",efiRuntime.runtimeRanges,efiRuntime.runtimePages);
    brook::HeapInit();
    brook::PmmEnableTracking();

    // Allocate a proper kernel stack with a guard page.  The initial BSS stack
    // is contiguous with other kernel data, so we can't safely unmap below it.
    // VmmAllocPages gives us fresh pages; we skip mapping the first page (guard).
    {
        constexpr uint64_t STACK_PAGES = BOOT_STACK_PAGES; // size and why: see BOOT_STACK_PAGES
        constexpr uint64_t GUARD_PAGES = 1;   // 4 KB unmapped guard
        constexpr uint64_t TOTAL_PAGES = STACK_PAGES + GUARD_PAGES;

        // Reserve virtual address range, then map only the stack portion.
        brook::VirtualAddress base = brook::VmmAllocPages(TOTAL_PAGES, brook::VMM_WRITABLE,
                                             brook::MemTag::KernelData, brook::KernelPid);
        if (base)
        {
            brook::VmmUnmapPage(brook::KernelPageTable, base);

            void* newTop = reinterpret_cast<void*>(base.raw() + TOTAL_PAGES * 0x1000 - 16);
            g_kernelStackTop = newTop;

            // Switch to the new stack.  We're deep enough in init that nothing
            // important lives on the old BSS stack anymore.
            __asm__ volatile("movq %0, %%rsp" :: "r"(newTop) : "memory");
        }
    }

    // First Rust call: the runtime self test allocates, grows and frees through
    // the kernel heap and logs "rust: selftest ok abi=<n>". It runs here, on the
    // guarded stack, because everything it needs is ready: HeapInit and
    // PmmEnableTracking are done (and C++ kmalloc runs just below), the log goes
    // through KPrintf, and it uses no per-CPU state (the GS setup below) and no
    // LockWatch record (off at boot; the heap's IrqSpinLock only consults it).
    // Interrupts are still off here (IF=0, checked when this call was added).
    {
        const int32_t rustSelftest = brook_rust_runtime_selftest();
        if (rustSelftest != 0)
            KernelPanic("rust: selftest failed (%d)\n", rustSelftest);
#if defined(BROOK_RUST_PANIC_TEST_HOOK)
        // Test kernels only: prove the Rust panic path (smoke scenario rust-panic).
        brook::SerialPrintf("rust: panic test hook armed\n");
        brook_rust_test_runtime_panic();
#endif
    }

    // Set up per-CPU kernel environment for SWAPGS.
    // Allocate a 16KB syscall stack (with guard page) and a KernelCpuEnv.
    {
        auto* env = static_cast<KernelCpuEnv*>(brook::kmalloc(sizeof(KernelCpuEnv)));
        if (env)
        {
            constexpr uint64_t SYSCALL_STACK_PAGES = 16;  // 64 KB
            constexpr uint64_t GUARD_PAGES = 1;
            brook::VirtualAddress scBase = brook::VmmAllocPages(
                SYSCALL_STACK_PAGES + GUARD_PAGES,
                brook::VMM_WRITABLE, brook::MemTag::KernelData, brook::KernelPid);
            if (scBase)
            {
                brook::VmmUnmapPage(brook::KernelPageTable, scBase); // guard page
                uint64_t scTop = scBase.raw() + (SYSCALL_STACK_PAGES + GUARD_PAGES) * 0x1000 - 16;
                env->syscallStack = scTop;
            }
            else
            {
                env->syscallStack = 0;
            }
            env->syscallTable = 0;  // set later when syscall table is ready
            env->kernelRbp    = 0;
            env->kernelRsp    = 0;
            env->currentPid   = 0;  // kernel
            env->cpuIndex     = 0;  // BSP is always CPU 0
            env->currentProcess = 0;

            CpuSetKernelGsBase(env);
            g_kernelEnv = env;
            // gs:176 now contains a valid cpuIndex (0 for BSP); enable
            // the fast migration-safe SmpCurrentCpuIndex path.
            brook::SmpEnableFastCpuIndex();

            // Set TSS.RSP0 so ring 3 → ring 0 exception transitions
            // use the syscall stack (SYSCALL itself uses LSTAR, not TSS).
            if (env->syscallStack)
                GdtSetTssRsp0(env->syscallStack);

            brook::KPrintf("CPU: kernel GS env at %p, syscall stack top 0x%016lx\n",
                           reinterpret_cast<void*>(env), env->syscallStack);
        }
    }

    // ACPI: parse tables to get LAPIC/IOAPIC addresses.
    bool acpiOk = brook::AcpiInit(bootProtocol->acpi.rsdpPhysical,bootProtocol->memoryMap,bootProtocol->memoryMapCount);
    if(acpiOk)brook::BootTimingCaptureFirmware();
    brook::TpmDiscover();
    if(acpiOk && efiRuntime.valid) {
        auto probe=[](uint64_t address,brook::KernelAliasMapping& identity) {
            brook::KernelAliasMapping direct{};return brook::VmmInspectKernelAliases(address,identity,direct);
        };
        const auto mapping=brook::InspectEfiRuntimeMappings(bootProtocol,efiRuntime,probe);
        bool cacheMatch=false,mtrrMatch=false;
        brook::SerialPrintf("efi-runtime: identity checked=%lu unavailable=%lu wrong=%lu nx=%lu readonly=%lu complete=%u\n",
            mapping.checked,mapping.unavailable,mapping.wrongAddress,mapping.nonExecutable,mapping.nonWritable,mapping.complete?1u:0u);
        if(bootProtocol->version>=4 && bootProtocol->efiRuntimeCacheValid==1) {
            auto cacheProbe=[&](uint64_t address,uint64_t& physical,uint8_t& pat){brook::KernelAliasMapping m{};
                if(!probe(address,m) || !m.present)return false;physical=m.physical;pat=m.patIndex;return true;};
            const auto current=brook::FingerprintRuntimeCache(bootProtocol->memoryMap,bootProtocol->memoryMapCount,cacheProbe);
            uint32_t low=0,high=0;__asm__ volatile("rdmsr":"=a"(low),"=d"(high):"c"(0x277));
            const uint64_t pat=uint64_t(low)|(uint64_t(high)<<32);
            const bool match=current.valid && current.hash==bootProtocol->efiRuntimeCacheFingerprint &&
                current.slots==bootProtocol->efiRuntimePatSlots && brook::RuntimePatSlotsMatch(bootProtocol->efiRuntimePat,pat,current.slots);
            cacheMatch=match;
            brook::SerialPrintf("efi-runtime: firmware-cache-baseline=%u slots=%x pages=%lu match=%u\n",
                1u,current.slots,current.pages,match?1u:0u);
        } else brook::SerialPuts("efi-runtime: firmware-cache-baseline=0\n");
        if(bootProtocol->version>=5 && bootProtocol->efiRuntimeMtrrValid==1){
            brook::CpuCacheSnapshot snapshot{};const bool available=CpuCaptureCacheSnapshot(snapshot);
            const auto& m=snapshot.mtrrs;
            const uint64_t fingerprint=available?brook::RuntimeMtrrFingerprint(m.physicalBits,m.capability,m.defaults,m.base,m.mask,m.fixed,m.count):0;
            mtrrMatch=fingerprint && fingerprint==bootProtocol->efiRuntimeMtrrFingerprint && !snapshot.cacheDisabled && !snapshot.notWriteThrough;
            brook::SerialPrintf("efi-runtime: firmware-mtrr-baseline=1 available=%u match=%u\n",available?1u:0u,
                mtrrMatch?1u:0u);
        } else brook::SerialPuts("efi-runtime: firmware-mtrr-baseline=0\n");
        if(mapping.complete && !mapping.unavailable && !mapping.wrongAddress &&
           !mapping.nonExecutable && !mapping.nonWritable && cacheMatch && mtrrMatch)
            brook::PlatformPowerSetEfiCandidate(bootProtocol);
    }
    if (acpiOk)
    {
        // APIC: disable legacy PIC, enable LAPIC, calibrate + start timer.
        const brook::MadtInfo& madt = brook::AcpiGetMadt();
        brook::ApicInit(madt.localApicPhysical);
        brook::IoApicInit(madt.ioApicPhysical, madt.ioApicGsiBase);
        brook::ApicInitReschedIpi();
        brook::ApicInitTlbShootdown();

        // Select the elapsed clock before anchoring the CMOS wall-clock epoch.
        // Try VMware after KVM; retain delivered IRQ time on other platforms.
        brook::KvmClockInit();
        if (!brook::KvmClockAvailable()) brook::VmwareClockInit();
        brook::KvmStealInit(0);
        if (!brook::ApicInitElapsedClock())
            brook::SerialPuts("APIC: elapsed clock delivered IRQ fallback\n");
        brook::RtcInit();
        brook::RtcSetTimezoneOffset(0);

    }
    else
    {
        brook::KPuts("WARNING: ACPI init failed — running without LAPIC\n");
    }

    brook::VdsoInit();

    // TTY: map framebuffer into virtual space and initialise the text display.
    const brook::Framebuffer& fb = bootProtocol->framebuffer;
    bool ttyOk = brook::TtyInit(fb);

    if (!ttyOk)
    {
        brook::KPuts("TTY init failed — display output unavailable\n");
    }

    // Show boot logo with progress bar (TTY text goes to serial only while logo is up).
    brook::BootLogoInit();
    brook::BootLogoProgress(5, "Memory");

    // From here on KPrintf fans to both serial and TTY automatically.
    // (TTY text is suppressed visually while boot logo is displayed,
    //  but serial always gets it.)
    brook::KPuts("Brook OS\n");
    brook::KPuts("--------\n");
    brook::KPrintf("Framebuffer  %ux%u\n", fb.width, fb.height);
    brook::KPrintf("PMM          %u MB free / %u MB total\n",
                   static_cast<uint32_t>((brook::PmmGetFreePageCount() * 4096) / (1024*1024)),
                   static_cast<uint32_t>((brook::PmmGetTotalPageCount() * 4096) / (1024*1024)));

    if (acpiOk)
    {
        const brook::MadtInfo& madt = brook::AcpiGetMadt();
        brook::KPrintf("LAPIC        @ 0x%p  (%u processor(s))\n",
                       reinterpret_cast<void*>(madt.localApicPhysical),
                       madt.processorCount);
        brook::KPrintf("Timer        %u ticks/ms\n",
                       brook::ApicGetTimerTicksPerMs());
    }

    brook::KPuts("\nKernel running.\n");
    brook::BootLogoProgress(20, "ACPI");

    // ---- Device / VFS layer ----
    brook::BootLogoProgress(35, "Filesystem");
    brook::VfsInit();
    if(!brook::VfsRegisterFs("tmpfs",brook::TmpfsOperations()))
        KernelPanic("tmpfs registration failed");
    if(!brook::VfsRegisterFs("devpts",brook::TmpfsOperations()))
        brook::SerialPuts("VFS: devpts registration failed\n");
    if(!brook::MqueueRegisterFilesystem())
        brook::SerialPuts("VFS: mqueue registration failed\n");
    brook::FatFsVfsRegister();   // register "fatfs" filesystem driver
    brook::Ext2VfsRegister();    // register "ext2" filesystem driver
    brook::CompressedVfsRegister();
    brook::NtfsVfsRegister();    // register read-only "ntfs" driver
    brook::ProcFsInit();
    brook::ProcFsVfsRegister();  // register "procfs" filesystem driver
    brook::NetInit();
#if defined(BROOK_GENERIC_INSTALL)
    if (!brook::DeviceEnableGenericStorage())
        KernelPanic("generic storage admission could not start before disk registration");
    brook::BootInstallStorage genericStorage{};
    const bool genericHasStorage = brook::BootTimingHandoffInstallStorage(&genericStorage);
    const bool genericRecovery = brook::BootTimingHandoffFlags() & brook::BootTimingRecovery;
    brook::BootInstallPolicy genericPolicy{};
    const bool genericHasPolicy = !genericRecovery && brook::BootTimingHandoffInstallPolicy(&genericPolicy);
    if (genericRecovery) {
        brook::BootInstallRecoveryLog logPolicy{};
        const bool haveLogPolicy = brook::BootTimingHandoffInstallRecoveryLog(&logPolicy);
        brook::DebugBridgeV3InitializeRecovery(haveLogPolicy ? &logPolicy : nullptr);
    } else {
        brook::DebugBridgeV3Initialize(genericHasPolicy ? &genericPolicy : nullptr);
        if (genericHasStorage && genericHasPolicy)
            brook::install_boot::CaptureGenericRunningKernel(bootProtocol->kernelPhysBase,
                                                             bootProtocol->kernelPhysPages);
    }
#elif defined(BROOK_BRIDGE_V3)
    brook::DebugBridgeV3Initialize();
#endif

    // Mount initrd from bootloader (or fall back to embedded image).
    if (bootProtocol->initrdPhysBase && bootProtocol->initrdSize > 0)
    {
        brook::KPrintf("initrd: %lu bytes at phys 0x%lx\n",
                       (unsigned long)bootProtocol->initrdSize,
                       (unsigned long)bootProtocol->initrdPhysBase);

        // Map initrd physical pages into kernel virtual address space (writable).
        uint64_t rdPages = (bootProtocol->initrdSize + 4095) / 4096;
        brook::VirtualAddress rdBuf = brook::VmmAllocPages(rdPages,
            brook::VMM_WRITABLE, brook::MemTag::KernelData, brook::KernelPid);
        if (rdBuf)
        {
            // Copy from physical (identity-mapped in direct map) to writable VMM pages.
            auto* src = reinterpret_cast<const uint8_t*>(
                brook::PhysToVirt(brook::PhysicalAddress(bootProtocol->initrdPhysBase)).raw());
            auto* dst = reinterpret_cast<uint8_t*>(rdBuf.raw());
            memcpy(dst, src, bootProtocol->initrdSize);
#if defined(BROOK_BRIDGE_V3)
            brook::DebugBridgeV3MeasureInitrd(dst, bootProtocol->initrdSize);
#endif

            brook::Device* rd = brook::RamdiskCreate(dst,
                bootProtocol->initrdSize, 512, "ramdisk0");
            if (rd && brook::DeviceRegister(rd))
            {
                if (!brook::FatFsBindDrive(0, rd)) KernelPanic("initrd: drive binding refused");
                if (brook::VfsMountConfigured("/", "fatfs", 0, brook::MountVolatileBacking)) {
                    brook::KPuts("initrd: mounted at /\n");
#if defined(BROOK_GENERIC_PAIRING_RUNTIME)
                    if (genericHasStorage && genericHasPolicy && !genericRecovery)
                        brook::DebugBridgeV3CaptureDellReceivers();
#endif
                } else
                    brook::KPuts("initrd: mount failed\n");
            }
            else
            {
                brook::KPuts("initrd: ramdisk device init failed\n");
            }
        }
        else
        {
            brook::KPuts("initrd: VMM allocation failed\n");
        }
    }
#if !defined(BROOK_EMBEDDED_FAT_IMAGE)
    else
    {
        brook::KPuts("initrd: not present (no embedded FAT image: BROOK_EMBEDDED_FAT_IMAGE=OFF)\n");
    }
#else
    else
    {
        // Fallback: mount the embedded FAT16 test image as a ramdisk.
        brook::KPuts("initrd: not present, using embedded FAT image\n");
        uint64_t rdPages = (g_fatTestImageSize + 4095) / 4096;
        brook::VirtualAddress rdBuf = brook::VmmAllocPages(rdPages,
            brook::VMM_WRITABLE, brook::MemTag::KernelData, brook::KernelPid);
        if (rdBuf)
        {
            auto* dst = reinterpret_cast<uint8_t*>(rdBuf.raw());
            memcpy(dst, g_fatTestImage, g_fatTestImageSize);

            brook::Device* rd = brook::RamdiskCreate(dst, g_fatTestImageSize, 512, "ramdisk0");
            if (rd && brook::DeviceRegister(rd))
            {
                if (!brook::FatFsBindDrive(0, rd)) KernelPanic("embedded initrd: drive binding refused");
                if (!brook::VfsMountConfigured("/", "fatfs", 0, brook::MountVolatileBacking))
                    brook::KPuts("VFS: embedded ramdisk mount failed\n");
            }
            else
            {
                brook::KPuts("VFS: ramdisk init failed\n");
            }
        }
        else
        {
            brook::KPuts("VFS: ramdisk buffer allocation failed\n");
        }
    }
#endif

#if defined(BROOK_BRIDGE_V3)
    brook::DebugBridgeV3LogBoot();
#endif
    if(const int keyPolicy=brook::FatFsProtectBootKey())
        KernelPanic("initrd: hardware update key policy failed (%d)",keyPolicy);
    brook::BootFeaturesInspect();
#if defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
    brook::CompositorInitRtxPairingFixture();
#endif
    {
        constexpr char flag[] = "logical-file-io";
        const auto request = brook::BootFeatureOverride(flag);
        brook::VfsConfigureLogicalWriteAccounting(brook::features::Matches(request, "on"));
        if (request.data) brook::BootFeatureApplied(flag);
    }
#if defined(BROOK_NV_DISPLAY)
    brook::NvDispConfigureBootPolicy();
#endif
    {
        constexpr char feature[] = "nmi-hard-lockup";
        const auto request = brook::BootFeatureOverride(feature);
        const bool enabled = brook::features::Matches(request, "on");
        brook::HardLockupConfigure(enabled);
        if (request.data && !enabled) brook::BootFeatureApplied(feature);
    }
    {
        constexpr char flag[] = "sched-yield-native";
        const auto request = brook::BootFeatureOverride(flag);
        const bool enabled = brook::features::Matches(request, "on");
        brook::SyscallNativeYieldMode(enabled);
        if (request.data) brook::BootFeatureApplied(flag);
        brook::KPrintf("features: %s=%s\n", flag, enabled ? "on" : "off");
    }

#if defined(BROOK_NV_DISPLAY)
    {
        constexpr char unlock[] = "nv-aux-frame-unlock";
        constexpr char imports[] = "nv-glass-import-cache";
        const auto unlockRequest = brook::BootFeatureRuntimeInitial(unlock, brook::features::Platform::Nvidia);
        const auto importRequest = brook::BootFeatureRuntimeInitial(imports, brook::features::Platform::Nvidia);
        brook::VnodeStat marker{};
        const bool imageImports = brook::VfsStatPath("/etc/nv-glass-import-cache", &marker) == 0;
        const bool frameUnlocked = brook::features::Matches(unlockRequest, "on");
        const bool importCache = brook::features::ResolveBootSwitch(importRequest, imageImports);
        auto* aux = brook::NvAuxSharedLock();
        aux->SetImageImportCache(imageImports);
        aux->SetFrameUnlocked(frameUnlocked);
        aux->SetImportCache(importCache);
        if (unlockRequest.data) brook::BootFeatureApplied(unlock);
        if (importRequest.data) brook::BootFeatureApplied(imports);
        brook::KPrintf("features: %s=%s %s=%s\n", unlock, frameUnlocked ? "on" : "off",
                      imports, importCache ? "on" : "off");
    }
#endif

#if defined(BROOK_NV_GSP) && defined(BROOK_NV_DISPLAY)
    brook::NvGspPrepareStaticBar1(bootProtocol);
#endif

    // ---- SMP: boot Application Processors ----
    if (acpiOk)
    {
        uint32_t cpuCount = brook::SmpInit();
        brook::KPrintf("SMP          %u CPU(s) online\n", cpuCount);
        // Read-only evidence of how the previous boot ended (MCA banks, PCH
        // reset/power-failure status, TCO, BERT). Logged as "reset-cause:".
        brook::ResetCauseCaptureAndLog();
        // APs now wait in their bootstrap loop and can answer the TSC
        // rendezvous. Decide the elapsed clock before any user process.
        brook::TscClockSelect();
    }
    {
        constexpr char flag[] = "highres-deadline";
        const auto request = brook::BootFeatureOverride(flag);
        if (request.data) {
            if (!brook::features::Matches(request, "on") || brook::ApicEnableHighresDeadlines())
                brook::BootFeatureApplied(flag);
            else
                brook::KPrintf("features: %s declined (requires a stable monotonic clock and LAPIC)\n", flag);
        }
    }
    brook::BootLogoProgress(40, "SMP");

    // Child attachments require the root identity to exist first.
    brook::VfsMount("/proc", "procfs", 0);
    // Read boot options before creating the first tmpfs instance.
    brook::FwCfgInit();
    brook::ProcessConfigureIrqSignalProbe();
    brook::SyscallConfigureMemfdTrace();
    brook::Ext2ConfigureAutoSync();
    char tmpfsUnbounded[2]{};
    const uint32_t tmpfsOption=brook::FwCfgReadFile("opt/tmpfs-unbounded",tmpfsUnbounded,sizeof(tmpfsUnbounded));
    const bool unboundedTmpfs=tmpfsUnbounded[0]=='1' &&
        (tmpfsOption==1 || (tmpfsOption==2 && !tmpfsUnbounded[1]));
    brook::VnodeStat largerTmpfsMarker{};
    const bool largerTmpfs=brook::VfsStatPath("/etc/tmpfs-desktop-large",&largerTmpfsMarker)==0;
    brook::VnodeStat widerShmMarker{};
    const bool widerShm=brook::VfsStatPath("/etc/tmpfs-shm-wide",&widerShmMarker)==0;
    // Charge tmpfs lazily, within a boot-available-RAM aggregate ceiling. The
    // desktop gets half that budget; ordinary container mounts retain their
    // smaller default unless the caller requests an explicit size.
    // The PMM total is an address-space high-water mark and includes holes.
    // Diagnostic opt-in removes byte quotas, not physical allocation limits.
    // Keep the signed-offset, page-aligned maximum so statfs remains valid.
    const uint64_t tmpfsBudget=unboundedTmpfs ? 0x7ffffffffffff000ULL :
        brook::TmpfsBootBudget(brook::PmmGetFreePageCount(),largerTmpfs);
    if(brook::TmpfsConfigureByteBudget(tmpfsBudget))KernelPanic("tmpfs memory budget initialization failed");
    // Real /dev device inodes; the canonical anchors below then pin its
    // directories. On failure the initrd's /DEV directory remains in place.
    const int devMount=brook::DevtmpfsMountBoot();
    brook::SerialPrintf("VFS: /dev device tmpfs result=%d\n",devMount);
    const int nullAnchor=brook::VfsCanonicalDeviceAnchorInitialize();
    brook::SerialPrintf("VFS: canonical device parent anchor result=%d\n",nullAnchor);
    brook::DeviceDiscoveryMountBoot();
    const int drmAnchor=brook::VfsCanonicalDrmAnchorInitialize();
    if(drmAnchor)KernelPanic("canonical DRM sysfs anchor failed (rebuild initrd): %d",drmAnchor);
    const uint64_t desktopShmBytes=unboundedTmpfs ? tmpfsBudget : brook::TmpfsDesktopBudget(tmpfsBudget,widerShm);
    // A real retained filesystem must survive directory binds into containers;
    // the historical pathname-only shm broker cannot serve those namespaces.
    {
        brook::VfsPath root{},target{};
        int error=brook::VfsPathRoot(&root);
        if(!error) {
            brook::VnodeStat stat{};
            error=brook::VfsStatAt(root,root,"/dev/shm",&stat);
            if(error==-2)error=brook::VfsMkdirAt(root,root,"/dev/shm",01777,0);
            if(!error)error=brook::VfsPathResolve(root,root,"/dev/shm",&target);
        }
        if(!error) {
            // Desktop browser shared-memory pools exceed the namespace tmpfs
            // default. This is a quota, not an up-front physical reservation;
            // the global tmpfs budget still bounds aggregate allocations.
            auto* instance=brook::TmpfsCreate(0,0,nullptr,6,&error,01777,desktopShmBytes);
            if(instance) {
                error=brook::VfsMountNamespaceMountFresh(brook::VfsMountNamespaceInitial(),target,
                    "tmpfs",brook::TmpfsOperations(),instance,0,6);
                if(error)brook::TmpfsDestroy(instance);
            }
        }
        brook::VfsPathRelease(target);brook::VfsPathRelease(root);
        if(error)KernelPanic("canonical /dev/shm tmpfs mount failed: %d",error);
        // Report marker presence; the separate unbounded diagnostic option,
        // when set, takes precedence over either bounded profile.
        brook::SerialPrintf("VFS: canonical /dev/shm tmpfs ready (quota=%lu,global=%lu,larger=%u,wide=%u,01777,nodev,nosuid)\n",(unsigned long)desktopShmBytes,(unsigned long)tmpfsBudget,largerTmpfs?1u:0u,widerShm?1u:0u);
    }

    // NixOS-style /bin/sh and /usr/bin/env for system()/popen(), shebangs and
    // xkbcomp. Symlinks resolve lazily, so /nix may mount later. Non-fatal:
    // the exec-path busybox aliases still cover a missing entry.
    brook::CompatPathsProvisionBoot();
    brook::RtcConfigureBootTimezone();

    // Provision the desktop session and its legacy socket alias before any
    // services start. The root-owned parents prevent other users replacing
    // the runtime directory or alias.
    {
        constexpr char sessionPath[] = "/run/user";
        constexpr char tmpPath[] = "/tmp";
        constexpr char dataPath[] = "/data";
        static_assert(brook::DesktopUid == 1000);
        const char* paths[] = {sessionPath, tmpPath, dataPath};
        for (const char* path : paths) {
            bool genericRamData = false;
            if (path == dataPath) {
                brook::VnodeStat st{};
                if (brook::VfsStatPath("/etc/volatile-desktop", &st) != 0) {
#if defined(BROOK_GENERIC_INSTALL)
                    genericRamData = genericHasPolicy;
#endif
                    if (!genericRamData) continue;
                }
            }
            const uint16_t mode = path == tmpPath ? 01777 : 0755;
            brook::VfsPath root{}, target{};
            int error = brook::VfsPathRoot(&root);
            brook::VnodeStat stat{};
            if (!error && path == sessionPath) {
                error = brook::VfsStatAt(root, root, "/run", &stat, false);
                if (error == -2) error = brook::VfsMkdirAt(root, root, "/run", 0755, 0);
            }
            if (!error) {
                error = brook::VfsStatAt(root, root, path, &stat, false);
                if (error == -2) error = brook::VfsMkdirAt(root, root, path, mode, 0);
                if (!error) error = brook::VfsPathResolve(root, root, path, &target, false);
            }
            if (!error) {
                const uint64_t quota = path == sessionPath ? brook::TmpfsDefaultBytes :
                    desktopShmBytes / 2 & ~uint64_t{4095};
                auto* instance = brook::TmpfsCreate(0, 0, nullptr, 6, &error, mode, quota);
                if (instance) {
                    if (path == sessionPath)
                        error = brook::TmpfsSeedEntry(instance, "1000", 0040700, 0, nullptr,
                                                     brook::DesktopUid, brook::DesktopGid);
                    if (path == tmpPath)
                        error = brook::TmpfsSeedEntry(instance, "wayland-0", 0120777, 0,
                                                     "/run/user/1000/wayland-0");
                    if (!error)
                        error = brook::VfsMountNamespaceMountFresh(brook::VfsMountNamespaceInitial(), target,
                            "tmpfs", brook::TmpfsOperations(), instance, 0, 6);
                    if (error) brook::TmpfsDestroy(instance);
                }
            }
            brook::VfsPathRelease(target);brook::VfsPathRelease(root);
            if (error && genericRamData) {
                brook::KLog("generic-storage: cannot prepare RAM /data for checked home (%d)", error);
                continue;
            }
            if (error) KernelPanic("volatile desktop mount failed path=%s error=%d", path, error);
            brook::SerialPrintf("VFS: volatile desktop %s ready (RAM only, nodev,nosuid)\n", path);
        }
    }

    // ---- QEMU fw_cfg ----
    // QEMU legacy PIRQ discriminator: change only routed pin11's trigger,
    // before storage/shared-line traffic. No default or polarity change.
    char irq11Level[2]{};
    const uint32_t irq11Option=brook::FwCfgReadFile("opt/irq11-level",irq11Level,sizeof(irq11Level));
    if(irq11Level[0]=='1' && (irq11Option==1 || (irq11Option==2 && !irq11Level[1]))) {
        const bool applied=brook::IoApicSelectBootLevelPin(11);
        brook::SerialPrintf("IOAPIC: opt/irq11-level selected pin11 level trigger=%u (polarity unchanged)\n",applied?1u:0u);
    }
    brook::LifecycleChannelConfigure();

    // ---- virtio-blk: enumerate all PCI virtio drives ----
    brook::BootLogoProgress(50, "Storage");
    // Each virtio drive is probed for a BROOK.MNT file at its root.
    // BROOK.MNT contains a single line: the VFS mount path for that volume.
    // If found, the drive is mounted at that path automatically.
    // Drives without BROOK.MNT are registered but not auto-mounted.
    brook::PciScanPrint();
    brook::DrmDiscoveryInitialize();
    // Opt-in read-only inventory before observers or modules touch devices.
    brook::HwInventoryCapture(bootProtocol);
    // Read-only platform identity (DMI, ACPI OEM ids, CPU, PCI) for quirks and
    // vendor code; logged once and exposed as /proc/brook_platform.
    brook::PlatformIdentityCapture(bootProtocol);
    // Runtime platform quirks (platform/quirks.h): match the identity, apply
    // signed-initrd and Settings overrides, log each matched quirk.
    brook::QuirksApply();
    // IA-32 compat entry: closed until 32-bit userland starts (ia32_policy.h).
    brook::Ia32EntryBootPolicy();
#if defined(BROOK_GENERIC_DELL_MEDIA)
    // The frozen generic Dell loader (c0ce6cda) authenticates the signed pair
    // before it emits the install storage/volumes/access/policy records, but
    // it predates BootTimingVerifiedKernel. Accept either proof of a verified
    // normal boot; refusing on the missing flag alone disabled HDA and i915.
    constexpr uint32_t genericNormalRecords = brook::BootTimingValid | brook::BootTimingInstallStorage |
        brook::BootTimingInstallVolumes | brook::BootTimingInstallAccess | brook::BootTimingInstallPolicy;
    const bool mediaVerifiedKernel = brook::BootTimingHandoffVerifiedKernel(nullptr);
    const bool mediaInstallRecords =
        (brook::BootTimingHandoffFlags() & genericNormalRecords) == genericNormalRecords && genericHasStorage;
    const char* mediaRefusal = genericRecovery ? "Recovery boot" :
        !genericHasPolicy ? "no generic install policy record" :
        !mediaVerifiedKernel && !mediaInstallRecords ? "no verified-kernel or authenticated install records" : nullptr;
    if (mediaRefusal)
        brook::KLog("generic-startup: Dell media observers refused: %s (flags=0x%x)", mediaRefusal,
                    brook::BootTimingHandoffFlags());
    else
        brook::KLog("generic-startup: Dell media observers admitted verified_kernel=%u install_records=%u",
                    unsigned(mediaVerifiedKernel), unsigned(mediaInstallRecords));
    if (!mediaRefusal) {
#endif
        brook::DellGpuVtdObserveConfigure();
        // Observe HDA on the BSP before scheduling and before audio modules.
        brook::NativeTscObserveConfigure();
        brook::BdwGopObserveConfigure(bootProtocol);
        brook::HdaObserveConfigure(bootProtocol);
#if defined(BROOK_GENERIC_DELL_MEDIA)
    }
#endif
#if defined(BROOK_GENERIC_INSTALL)
    if (genericHasStorage) {
        brook::AhciObserveConfigure(bootProtocol);
        brook::AhciReadOnlyInit(&genericStorage);
    }
#else
    brook::AhciObserveConfigure(bootProtocol);
    brook::AhciReadOnlyInit();
#endif
#if defined(BROOK_SSD_GUARD_CHECK)
    // This dedicated check-only build must reserve the selected physical
    // disk ranges before any other storage consumer can bind or cache them.
    // Failure remains maintenance-only; it must not fall back to a mount.
    brook::Device* guardEsp=brook::AhciSystemGuardPrepare();
    brook::SerialPrintf("SSD_GUARD_RESERVATION_%s\n",guardEsp?"READY":"FAILED");
    if(!guardEsp)KernelPanic("SSD guard reservation failed; no recovery access permitted");
#endif
    brook::DisplayPowerConfigure(bootProtocol);
#if !defined(BROOK_SSD_GUARD_CHECK)
#if defined(BROOK_GENERIC_INSTALL)
    const uint32_t vioCount = 0;
#else
    uint32_t vioCount = brook::VirtioBlkInitAll();
#endif
#endif
    // Shared pdrv counter: 0 = ramdisk, 1+ = everything else.
    uint8_t nextPdrv = 1;
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    // Only the identified disposable QEMU fixture can reach this path. This
    // mount is for filesystem integration tests, not SSD boot admission.
    if (brook::AhciDisposableQemuWritable()) {
        auto* disk=brook::DeviceFind("ahci0");
        const uint32_t parts=disk?brook::GptProbeDevice(disk):0;
        auto* part=parts==1?brook::DeviceFind("ahci0p1"):nullptr;
        brook::VfsPath root{};
        int result=brook::VfsPathRoot(&root);
        if(!result) {
            brook::VnodeStat st{};result=brook::VfsStatAt(root,root,"/mnt/ahcitest",&st);
            if(!result && !st.isDir)result=-20;
            brook::VfsPathRelease(root);
        }
        const bool bound=!result && part && Ext2BindDevice(nextPdrv,part);
        const bool mounted=bound && brook::VfsMountConfigured("/mnt/ahcitest","ext2",nextPdrv,0);
        if(bound)++nextPdrv; // bindings stay occupied even when mounting fails
        if(mounted) {
            brook::SerialPuts("AHCI_QEMU_EXT2_MOUNTED\n");
        } else brook::SerialPrintf("AHCI_QEMU_EXT2_NOT_MOUNTED path=%d parts=%u part=%u bound=%u\n",result,parts,part?1u:0u,bound?1u:0u);
    }
#endif
#if !defined(BROOK_SSD_GUARD_CHECK)
    if (vioCount > 0)
    {
        brook::KPrintf("virtio: found %u device(s)\n", vioCount);

        // Probe each virtio drive: try GPT first, then whole-disk filesystem.
        for (uint32_t i = 0; i < vioCount; ++i)
        {
            char name[16] = "virtio";
            name[6] = static_cast<char>('0' + i);
            name[7] = '\0';
            brook::Device* vd = brook::DeviceFind(name);
            if (!vd) continue;

            uint32_t parts = brook::GptProbeDevice(vd);
            if (parts > 0)
            {
                // Mount each GPT partition sub-device.
                for (uint32_t p = 1; p <= parts; ++p)
                {
                    char pname[16];
                    uint32_t ni = 0;
                    for (int j = 0; name[j]; ++j) pname[ni++] = name[j];
                    pname[ni++] = 'p';
                    if (p >= 10) pname[ni++] = '0' + (p / 10);
                    pname[ni++] = '0' + (p % 10);
                    pname[ni] = '\0';

                    brook::Device* pd = brook::DeviceFind(pname);
                    if (!pd) continue;

#if defined(BROOK_VOLUME_ENCRYPTION)
                    if (brook::CryptVolClaimPartition(pd)) continue; // BRKVOL1: never probe ciphertext
#endif
                    char label[24] = "virtio-gpt: ";
                    for (uint32_t j = 0; pname[j] && j < 10; ++j) label[12 + j] = pname[j];
                    ProbeAndMountDevice(label, pd, nextPdrv++);
                }
            }
            else
            {
                // No GPT — whole-disk filesystem.
                char label[24] = "virtio: ";
                for (int j = 0; name[j]; ++j) label[8 + j] = name[j];
                ProbeAndMountDevice(label, vd, nextPdrv++);
            }
        }
    }
#endif
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    brook::CryptVolBootDisposableTest();
#endif

    // ---- Module loader ----
    brook::BootLogoProgress(65, "Modules");

    // Initialise kernel file logger now that the boot volume is available.
    brook::KLogInit();
    brook::QuirksLogBoot();
    brook::KLog("PMM: %lu MB free of %lu MB total",
                 (unsigned long)(brook::PmmGetFreePageCount() * 4 / 1024),
                 (unsigned long)(brook::PmmGetTotalPageCount() * 4 / 1024));

    // Initialise input subsystem before modules so keyboard module can register.
    brook::InputInit();
    brook::KbdLoadDefaultLayout();

    // Initialise the audio mixer before modules so HDA can register.
    brook::AudioMixerInit();
    brook::AudioMixerConfigureBoot();
    brook::HdaRuntimeRegister();

    // Phase 1: load early modules from embedded ramdisk (mounted at "/").
    //   These run before virtio, so they can't access /boot yet.
    //   Keyboard is NOT here — it needs APIC which is already set up, but
    //   we prefer loading it from the virtio disk for demonstration.
    brook::KsymDump();
    brook::NetConfigureBoot();
    brook::BootStatusConfigure();
    brook::SystemNotificationsConfigure();
    brook::BootStickConfigure();
    brook::DellInputDiagnosticsConfigure();
    brook::UsbSystemConfigure();
#if !defined(BROOK_GENERIC_INSTALL)
    const bool usbSystemRequested=brook::UsbSystemRequested();
#if defined(BROOK_VOLUME_ENCRYPTION)
    // A stick-backed key follows the managed USB path. Missing USB policy
    // leaves the volume locked even when an ordinary partition probe follows.
    brook::DiscardUnmanagedStickVolumeKey(brook::KernelBootVolumeKey(),
                                         brook::BootHasBootStick(bootProtocol), usbSystemRequested);
#endif
#endif
    brook::SerialPuts("module: Phase 1 — loading from /drivers (ramdisk)\n");
    brook::KLog("BOOT stage: early modules begin");
#if defined(BROOK_GENERIC_INSTALL)
    brook::GenericStartupLoadEarly(genericRecovery, genericHasPolicy ? &genericPolicy : nullptr);
#else
    brook::ModuleDiscoverAndLoad("/drivers");
#endif
    brook::KLog("BOOT stage: early modules complete");

    // Phase 2: load late modules from /boot/drivers (virtio disk).
    //   ps2_kbd.mod and virtio_blk.mod live here.
    brook::SerialPuts("module: Phase 2 — loading from /boot/drivers (virtio)\n");
#if !defined(BROOK_SSD_GUARD_CHECK) && !defined(BROOK_GENERIC_INSTALL)
    brook::ModuleDiscoverAndLoad("/boot/drivers");
#endif
    brook::SerialPuts("module: Phase 2 — done\n");
#if !defined(BROOK_SSD_GUARD_CHECK)
    brook::PageStoreBootProbe();
    brook::PageableMemoryBootInit();
#endif

    // ---- Re-probe deferred devices (e.g. ext4 now registered) ----
#if !defined(BROOK_SSD_GUARD_CHECK)
    if (g_deferredCount > 0) {
        brook::SerialPrintf("module: re-probing %u deferred device(s)\n", g_deferredCount);
        for (uint32_t i = 0; i < g_deferredCount; ++i) {
            auto& d = g_deferredProbes[i];
            ProbeAndMountDevice(d.label, d.dev, d.pdrv, /*allowDefer=*/false);
        }
        g_deferredCount = 0;
    }
#endif

    // ---- USB block devices: probe after xHCI module has loaded ----
    // The xHCI module registers "usb0", "usb1", etc. as block devices.
    // First scan each for GPT partition tables; then probe all resulting
    // partition sub-devices (usb0p1, usb0p2, ...) for filesystems.
    brook::KLog("BOOT stage: USB filesystem probing begin");
#if !defined(BROOK_SSD_GUARD_CHECK) && !defined(BROOK_GENERIC_INSTALL)
    bool usbScanComplete=true;
    for (uint32_t i = 0; i < (usbSystemRequested?100u:4u); ++i)
    {
        char name[8];
        brook::BootStickUsbDiskName(i,name);
        brook::Device* ud = brook::DeviceFind(name);
        if (!ud) continue;

        // Only the boot partition needs a registered alias. The system
        // adapter is private and the other partitions are never probed.
        if(usbSystemRequested) {
            const int scanned=brook::GptProbeBootPartition(ud);
            if(scanned<0) {
                brook::SerialPrintf("usb-system: incomplete GPT scan on %s (%d)\n",name,scanned);
                usbScanComplete=false;
            }
            continue;
        }
        uint32_t parts = brook::GptProbeDevice(ud,true);
        if(!parts)parts=brook::MbrProbeDevice(ud);
        if (parts > 0)
        {
            // Mount each GPT partition sub-device.
            for (uint32_t p = 1; p <= parts; ++p)
            {
                char pname[16];
                uint32_t ni = 0;
                for (int j = 0; name[j]; ++j) pname[ni++] = name[j];
                pname[ni++] = 'p';
                if (p >= 10) pname[ni++] = '0' + (p / 10);
                pname[ni++] = '0' + (p % 10);
                pname[ni] = '\0';

                brook::Device* pd = brook::DeviceFind(pname);
                if (!pd) continue;
                if (brook::LiveStoreIsStorePartition(pd)) {
                    brook::KPrintf("usb-gpt: %s is a live-store slot; not mounted (the store is copied to RAM)\n", pname);
                    continue;
                }

#if defined(BROOK_VOLUME_ENCRYPTION)
                if (brook::CryptVolClaimPartition(pd)) continue;
#endif
                char label[24] = "usb-gpt: ";
                for (uint32_t j = 0; pname[j] && j < 12; ++j) label[9 + j] = pname[j];
                ProbeAndMountDevice(label, pd, nextPdrv++);
            }
        }
        else
        {
            // No GPT — try the whole device as a single filesystem.
            char label[16] = "usb: ";
            for (int j = 0; name[j]; ++j) label[5 + j] = name[j];
            ProbeAndMountDevice(label, ud, nextPdrv++);
        }
    }
#endif

#if defined(BROOK_VOLUME_ENCRYPTION)
    if (!usbSystemRequested) brook::CryptVolFinishBoot();
#endif
    brook::KLog("BOOT stage: USB filesystem probing complete");
    brook::KLog("BOOT stage: application image mount begin");
#if defined(BROOK_GENERIC_INSTALL)
    if (genericHasStorage)
        brook::GenericBootStorageInitialize(genericStorage, genericRecovery);
    else
        brook::KLog("generic-storage: no supported firmware SATA anchor");
#else
#if !defined(BROOK_SSD_GUARD_CHECK)
    const bool usbSystemReady=usbSystemRequested && brook::UsbSystemBoot(&nextPdrv,usbScanComplete);
    // Seal the boot disk outside P1/P2/P4 and expose P3 read-only before
    // anything else (including the BRKVOL QEMU script) touches it.
    if(usbSystemRequested)brook::UsbSystemExposeDataPartitions(&nextPdrv);
#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
    brook::BrkvolRunQemuScript();
#endif
    if(!usbSystemRequested)(void)brook::LiveStoreBoot(&nextPdrv);
#else
    const bool usbSystemReady=false;
#endif
    const bool productionDirectRequested=brook::AhciSystemDirectRequested();
    bool productionDirectReady=false;
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
    const bool directDesktopRequested=brook::AhciSystemQemuLargeDesktopRequested();
#endif
#if defined(BROOK_SSD_GUARD_CHECK)
    const auto systemVolume=brook::AhciSystemBoot::Maintenance;
#else
    const auto systemVolume=usbSystemRequested?brook::AhciSystemBoot::Maintenance:brook::AhciSystemVolumeMount(&nextPdrv);
#endif
    if(systemVolume==brook::AhciSystemBoot::Ready) {
#if !defined(BROOK_SSD_GUARD_CHECK)
        brook::PanicNormalSnapshotLoad();
#endif
#if defined(BROOK_AHCI_PANIC_TEST)
        brook::AhciPanicTestPrepareFat();
#endif
        if(productionDirectRequested)productionDirectReady=brook::AhciSystemDirectDesktopMount(&nextPdrv);
        else brook::AhciSystemDataInspect();
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
        if(!productionDirectRequested && brook::AhciDisposableLargeDataWritable()) {
            if(brook::AhciSystemQemuLargeDataMount(&nextPdrv))brook::SerialPuts("AHCI_QEMU_LARGE_EXT2_MOUNTED\n");
            else brook::SerialPuts("AHCI_QEMU_LARGE_EXT2_NOT_MOUNTED\n");
        }
#endif
    }
    const auto writableDesktop=
        usbSystemRequested?(usbSystemReady?brook::WritableDesktopBoot::Ready:brook::WritableDesktopBoot::Maintenance):
        productionDirectRequested?(productionDirectReady?brook::WritableDesktopBoot::Ready:brook::WritableDesktopBoot::Maintenance):
#if defined(BROOK_AHCI_WRITE_TEST_HOOKS)
        directDesktopRequested?(brook::AhciSystemQemuLargeDesktopReady()?brook::WritableDesktopBoot::Ready:brook::WritableDesktopBoot::Maintenance):
#endif
        systemVolume==brook::AhciSystemBoot::Maintenance ? brook::WritableDesktopBoot::Maintenance :
        brook::WritableDesktopBootMount(&nextPdrv,systemVolume==brook::AhciSystemBoot::Ready ?
            brook::WritableDesktopSource::System : brook::WritableDesktopSource::Usb);
    if(writableDesktop==brook::WritableDesktopBoot::Absent || writableDesktop==brook::WritableDesktopBoot::Fallback)
        brook::CompressedVfsBootMount();
#endif
    brook::KLog("BOOT stage: application image mount complete");
    // Removable volumes after every boot storage owner has claimed its disks:
    // seal and mount the rest at /media/<label>, then watch USB hotplug.
    brook::VolumesBootScan();
    // Provision with boot-time kernel authority after every storage mount is
    // available, before scheduler kernel threads acquire ordinary credentials.
    PrepareDesktopHome();
    brook::SessionLockConfigure();

    // ---- IO Benchmark (uncomment to run before compositor starts) ----
    // RunIOBenchmarkSuite();

    // ---- Network (static config from BROOK.CFG, or DHCP) ----
    brook::KLog("BOOT stage: network configuration begin");
    if (brook::NetGetIf()) {
        brook::BootLogoProgress(75, "Network");
        brook::NetIf* nif = brook::NetGetIf();
        bool configured = brook::NetApplyStaticConfig(nif);
        if (!configured && brook::BootStatusEnabled()) {
            // The background client (boot_status) retries DHCP forever on
            // every NIC; do not hold boot for the first lease. The status
            // block reprints the bridge endpoint once the lease arrives.
            brook::KPuts("net: DHCP continues in the background (boot not held)\n");
        } else if (!configured) {
            configured = brook::DhcpDiscover(nif);
        }
        if (configured) {
            // Immediately resolve the gateway MAC while still in polling mode
            // (no scheduler yet — ArpResolve falls back to nif->poll).
            // This avoids a race later when curl runs post-scheduler and must
            // ARP for the gateway under real-time constraints.
            if (nif && nif->gateway) {
                brook::MacAddr gwMac;
                if (!brook::ArpResolve(nif->gateway, &gwMac)) {
                    // Fallback: broadcast works with QEMU/slirp because slirp
                    // ignores the destination MAC on ingress packets.
                    gwMac = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
                    brook::ArpCacheInsert(nif->gateway, gwMac);
                    brook::SerialPrintf("net: gateway ARP timed out — using broadcast MAC\n");
                }
            }
        }
        // Quick DNS test (only if we have a DNS server)
        if (nif && nif->dns) {
            brook::DnsResolve("example.com");
        }
    }

    brook::KLog("BOOT stage: network configuration complete");
    brook::HwInventoryAnnounce();
    ConfigureResolverFile(brook::NetPrimaryDns());

    // ---- Syscall table ----
    brook::BootLogoProgress(80, "Syscalls");
    brook::SyscallTableInit();
    brook::KLog("SYSCALL: table initialised");
    if (g_kernelEnv)
    {
        g_kernelEnv->syscallTable = reinterpret_cast<uint64_t>(brook::SyscallGetTable());
    }

    // Register BSP's KernelCpuEnv with the scheduler.
    brook::SchedulerSetCpuEnv(0, g_kernelEnv);

    // ---- User-mode ELF binaries ----
    // Initialise the scheduler (creates idle process) and compositor,
    // then run the boot script and enter the interactive shell.
    {
        brook::BootLogoProgress(90, "Scheduler");
        uint64_t stepStart = brook::ApicTickCount();
        brook::SchedulerInit();
        brook::BootModuleReadPreviousFailure();
#if defined(BROOK_GENERIC_INSTALL)
        brook::GenericStartupApplyScheduler();
#else
        // Opted-in RTX media select the policy before queuing desktop services.
        // This also covers the recovery console when the USB profile cannot mount.
        brook::VnodeStat schedulerDefault{};
        if (brook::VfsStatPath("/etc/sched-policy-eevdf", &schedulerDefault) == 0) {
            constexpr auto flag = "scheduler-policy";
            const auto value = brook::BootFeatureOverride(flag, brook::features::Platform::Nvidia);
            const char* requested = brook::features::Matches(value, "rr") ? "rr" : "eevdf";
            const bool applied = brook::SchedulerSwitchPolicy(requested);
            if (!applied) brook::BootModuleRequiredFailure("scheduler policy", requested);
            if (applied && value.data) brook::BootFeatureApplied(flag);
            brook::KPrintf("SCHED: boot policy requested=%s active=%s\n",
                          requested, brook::SchedulerPolicyName());
        }
        brook::DeviceDiscoveryStart();
#endif
        BootStepTime("SchedulerInit", stepStart);
#if !defined(BROOK_GENERIC_INSTALL)
        brook::CompositorInit();
        BootStepTime("CompositorInit", stepStart);
#endif
        brook::LifecycleChannelStart();
#ifdef BROOK_DELL_ACPI_MONITOR
        brook::DellAcpiMonitorConfigure();
        brook::DellAcpiMonitorStart();
#endif

        // Start the NIC polling thread now that the scheduler is initialised.
#if !defined(BROOK_SSD_GUARD_CHECK) || defined(BROOK_SSD_AUTO_RECOVERY)
        if (brook::NetGetIf() || brook::BootStatusEnabled())
            brook::NetStartPollThread();
#endif
        // Module workers (xHCI hotplug) and the opt-in status/DHCP thread.
        brook::BootStatusStartThreads();
        // USB audio, xHCI hotplug, I219 and volumes can fill the four early
        // worker slots. Start network observers after the queue drains.
        // The resolver samples immediately, including leases acquired above.
        if(!KernelWorkerStart("resolver",ResolverRefreshWorker,nullptr))
            brook::SerialPuts("net: resolver refresh worker unavailable\n");
        brook::NetlinkRouteMonitorStart();
#if defined(BROOK_GENERIC_INSTALL)
        // The listener binds the wildcard address and can be queued before
        // DHCP finishes. Generic media need no INIT.RC to start it.
        brook::DebugTcpSpawn();
        if (genericRecovery) brook::BootLogoStartRecoveryLog();
#endif
        brook::BootFeaturesStartKeepWorker();

        // BRO-179: start the PMM quarantine drain thread (scheduler is up).
        // It returns freed frames to the allocator only after an all-CPU TLB
        // barrier, closing the freed-while-mapped cross-domain reuse window.
        brook::PmmStartDrainThread();
        brook::ProcessStartCleanupWorker();
        brook::StartFaultSignalLog();
#if !defined(BROOK_SSD_GUARD_CHECK) || defined(BROOK_SSD_GUARDED_DESKTOP)
#if defined(BROOK_GENERIC_INSTALL)
        if (!genericRecovery)
#endif
        {
            brook::CoreAutoStart();
            brook::CoreLiveStart();
        }
#endif
        brook::PageableMemoryStartReserveWorker();
        brook::FilePageCacheStartReclaimWorker();
        brook::FileObjectStartWriteback();
        brook::Ext2StartWriteback();
#if defined(BROOK_VOLUME_ENCRYPTION)
        brook::CryptVolStartWorkers();
#endif
        brook::OomRecoveryStartWorker();

        // BRO-179 forensic: arm PID/seq-encoded heap poison now that the per-CPU
        // GS base is valid, so a kfree that corrupts a live struct stamps the
        // poison with the freeing PID + a callstack-ring seq.
        brook::HeapArmForensicPoison();

        BootStepTime("kernel workers", stepStart);
        // If keyboard module wasn't loaded, fall back to direct init.
        if (acpiOk && !brook::KbdIsAvailable())
        {
            brook::KPuts("KBD: ps2_kbd module not loaded — falling back to direct init\n");
            brook::KbdInit();
            BootStepTime("KbdInit", stepStart);
        }

        // If mouse module wasn't loaded, fall back to direct init.
        if (acpiOk && !brook::MouseIsAvailable())
        {
            brook::KPuts("MOUSE: ps2_mouse module not loaded — falling back to direct init\n");
            brook::MouseInitDirect();
            BootStepTime("MouseInit", stepStart);
        }

        // Prepare APs — allocate per-CPU resources while BSP has no contention.
        // Activation is deferred until just before SchedulerStart so APs don't
        // contend on serial/heap locks while BSP finishes boot.
        brook::SmpPrepareAPs();
        BootStepTime("SmpPrepareAPs", stepStart);
        brook::KLog("SMP: all APs prepared");

        brook::BootLogoProgress(92, "Desktop services");
        brook::KLog("BOOT: complete, entering shell/scheduler");
        brook::KLogSync();

        // Clear the boot logo before starting the shell/processes.
        // Keep the splash until wallpaper, icons and the first desktop frame are ready.

        // Constrain TTY to a status bar at the bottom of the screen so boot
        // script output doesn't overwrite the compositor area.
#if !defined(BROOK_GENERIC_INSTALL)
        {
            constexpr uint32_t STATUS_BAR_LINES = 6;
            uint32_t barH = STATUS_BAR_LINES * brook::TtyLineHeight();
            uint32_t fbW = 0, fbH = 0;
            brook::TtyGetFramebufferDimensions(&fbW, &fbH, nullptr);
            if (fbH > barH)
                brook::TtySetRegion(0, fbH - barH, fbW, barH);
        }
#endif

        // Start the async serial/TTY writer thread.
        brook::SerialWriterInit();

        // Start the profiler kernel thread (sampling disabled until ProfilerStart).
        brook::ProfilerInit();
        brook::FlightRecorderInit();

        // Persist the kernel log tail and compat census for post-hang reading.
        brook::LastLogStart();

        // Execute the boot script if present.
        // This may call ProfilerStart() via the "profile" command,
        // so the profiler thread must already exist.
#if defined(BROOK_SSD_GUARD_CHECK)
        if(!brook::GuardCheckerStart(guardEsp))KernelPanic("guard checker controller could not start");
#if defined(BROOK_SSD_AUTO_RECOVERY)
        if(brook::NetGetIf())brook::DebugTcpSpawn();
#endif
#else
#if defined(BROOK_GENERIC_INSTALL)
        if (!genericRecovery)
            brook::GenericDataCheckStart();
#else
        if(usbSystemRequested && !usbSystemReady) {
            // A repair thread runs e2fsck, then the boot script or console.
            if(!brook::UsbSystemRepairPending() || !brook::UsbSystemStartRepair()) {
                if(brook::UsbSealTestRunsBootInit())brook::ShellExecBootInit();
                else brook::ShellExecString("set wm\nset vfb none\nkconsole\n");
            }
        } else brook::ShellExecBootInit();
#endif
#endif

        // Start the compositor kernel thread (blits VFBs to physical FB).
#if !defined(BROOK_GENERIC_INSTALL)
        brook::CompositorStartThread();
#endif

        // Start the audio mixer drain thread.
        brook::AudioMixerThreadStart();

        // VMware Tools toolbox channel (power ops, guest IP, resize hints).
        // Returns without any backdoor I/O unless this is VMware.
        brook::VmwareToolsStart();

        // CPU/GPU temperature and power sampler (bare-metal Intel only).
        brook::ThermalSamplerStart();

        // RTX DP sink idle-off (Settings feature or diagnostic command).
        brook::DpIdleStart();
        brook::StallWatchStart();   // per-CPU timer stamps; dumps on a >500 ms watcher stall
        brook::SchedWatchdogBootStart();  // stall watchdog on (100 ms) + RAM stall record
        brook::FaultGuardBootStart();     // CR3 guard, 1 Hz descriptor/IST/PML4 checks, breadcrumbs
        brook::LastGaspLateBoot();        // TSC rate, CPU count, GS-relative CPU index
#if defined(BROOK_REGISTER_TEST_HOOKS)
        brook::HardLockupQemuSelfTestStart();
#endif
        {
            // Idle C-states: platform quirk lapic-timer-lost-deep-cstate
            // (cpu_idle_policy.h). Where it matched, HLT by default; an
            // override (/etc/cpu-idle-deep, /etc/quirks, Settings) opts back
            // into the MWAIT C1E/C3/C6 governor.
            namespace pf = brook::platform;
            const auto& quirk = pf::QuirkStateOf(pf::Quirk::LapicTimerLostDeepCState);
            const auto decision = brook::CpuIdleBootPolicyFor(quirk.matched, quirk.active);
            if (decision.explicitPolicy) {
                const bool governed = brook::CpuIdleApplyBootPolicy(decision.governor);
                if (decision.governor)
                    brook::KLog("cpu-idle: quirk lapic-timer-lost-deep-cstate overridden off by %s: MWAIT governor %s "
                                "(LAPIC tick loss in C3/C6 was measured on this machine)",
                                pf::OverrideSourceName(quirk.overriddenBy), governed ? "active" : "unavailable");
                else
                    brook::KLog("cpu-idle: HLT by default (quirk lapic-timer-lost-deep-cstate, %s %s): LAPIC "
                                "timer interrupts were lost in MWAIT C3/C6 (1.4 s stalls); add /etc/cpu-idle-deep "
                                "for deep C-states", quirk.matched ? "matched by" : "forced on by",
                                quirk.matched ? pf::MatchSourceName(quirk.matchedBy)
                                              : pf::OverrideSourceName(quirk.overriddenBy));
            }
            // Timer keep-alive while audio plays (cpu_idle_policy.h): on the
            // matched machine, independent of the idle-state override above,
            // because the 20 Dec stalls happened in HLT too.
            if (quirk.matched) {
                brook::VnodeStat optOut{};
                const bool off = brook::VfsStatPath("/etc/cpu-idle-audio-poll-off", &optOut) == 0;
                brook::CpuIdleTimerPollAllow(!off);
                brook::KLog("cpu-idle: timer keep-alive while audio plays %s (CPU 0 spins instead of halting; "
                            "/etc/cpu-idle-audio-poll-off disables)", off ? "off" : "on");
            }
        }
#if defined(BROOK_NV_DISPLAY)
        // The no-GOP path starts on the loader's RAM surface and cannot
        // adopt a firmware window. Its optional cold start owns GSP startup.
        if (brook::BootIsHeadless(bootProtocol)) {
            brook::KPuts("BOOT: headless (no GOP at boot)\n");
            brook::NvDisplayHeadlessStart();
        } else brook::NvDisplayDesktopStart();
#endif

        // Start debug channel kernel thread (connects asynchronously).
#if !defined(BROOK_SSD_GUARD_CHECK) && !defined(BROOK_GENERIC_INSTALL)
        brook::DebugChannelInit();
#endif

        // Activate APs now — BSP is about to enter the scheduler.
        brook::SmpActivateAPs();

        // GDT write-protect removed — iretq legitimately writes "accessed"
        // bits to segment descriptors, which causes #PF on read-only GDT.
        // The GDT corruption was a symptom of GS base being zero (BRO-013),
        // not direct stray writes.

        // Run TLB shootdown self-test while all CPUs are online but before
        // user processes start — any failure here is a hard boot error.
        if (!brook::TlbShootdownSelfTest())
        {
            brook::KPuts("FATAL: TLB shootdown self-test failed\n");
        }

        // Start the software watchdog (must be after APs are active so
        // per-CPU tick counters are updating on all cores).
        brook::WatchdogInit();

        // Start the scheduler on all queued processes.
        if (brook::SchedulerReadyCount() > 0)
        {
            brook::SerialPrintf("SHELL: %u processes queued, starting scheduler\n",
                                 brook::SchedulerReadyCount());
            brook::SchedulerStart();
            // SchedulerStart never returns.
        }
        else
        {
            // No processes from script — full-screen TTY for interactive shell.
            brook::TtySetRegion(0, 0, 0, 0);
            brook::ShellInteractive();
            // ShellInteractive never returns.
        }
    }

    // Unreachable — SchedulerStart/ShellInteractive are [[noreturn]].
    for (;;) { __asm__ volatile("hlt"); }
}
