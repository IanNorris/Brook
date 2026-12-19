// BRKVOL1 encrypted data volumes, kernel side. See cryptvol.h and
// docs/brkvol1-format.md. Compiled only with BROOK_VOLUME_ENCRYPTION.
#include "boot_logo.h"
#include "cryptvol.h"
#include "cryptvol_desktop.h"
#include "desktop_identity.h"

#if defined(BROOK_VOLUME_ENCRYPTION)
#include "boot_features.h"
#include "boot_volume_key.h"
#include "device.h"
#include "ext2_vfs.h"
#include "gpt.h"
#include "kprintf.h"
#include "memory/virtual_memory.h"
#include "mount_namespace.h"
#include "sync/kmutex.h"
#include "vfs.h"
#include "brkvol_ext2_format.h"
#include "cryptvol_io.h"
#include "cryptvol_parallel.h"
#include "large_data_session.h"
#include "exec_image.h"
#include "panic.h"
#include "usb_system_fsck.h"
#include "usb_system_fsck_policy.h"
#include "process.h"
#include "scheduler.h"
#include "audio.h"
#include "apic.h"
#include "shutdown.h"
#include "smp.h"
#include "sync/ksemaphore.h"
#include "ext2_trim_plan.h"
#include "usb_trim_batch.h"
#include "strong_random.h"
#if defined(BROOK_TPM_SEAL)
#include "tpm.h"
#include "tpm2/tpm2_brkvol.h"
#include "boot_stick.h"
#include "../../shared/update/pcr4_prediction.h"
#endif

extern "C" {
#include "../../shared/crypt/brkvol.h"
#include "../../shared/crypt/crypt_prims.h"
#include "../../shared/crypt/xts_aesni.h"
}

#ifndef BROOK_CRYPTVOL_ROLE
#define BROOK_CRYPTVOL_ROLE "dev"
#endif

#if defined(BROOK_TPM_SEAL)
inline void* operator new(__SIZE_TYPE__, void* storage) noexcept { return storage; }
#endif

namespace brook {
namespace {

constexpr unsigned MaxVolumes = 4;
constexpr uint32_t Unit = 4096;
#if defined(BROOK_TPM_SEAL)
using tpm2::Status;
constexpr uint32_t ArgonMaxKib = 1u << 20; // kernel cap: 1 GiB per attempt
#endif
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
constexpr char CapEvent[] = "brook: volume unlocked";
#endif

struct Volume;

// Block adapter: XTS-AES-256 over the data area of a BRKVOL1 partition.
// Offsets are plaintext byte offsets; unaligned requests go through a bounce
// unit (read, decrypt, merge, encrypt, write). Serialized per volume.
struct CryptDevice {
    Device device{};
    Volume* volume = nullptr;
    char name[24]{};
};

struct Volume {
    Device* partition = nullptr;
    brkvol_header* header = nullptr; // selected copy (~66 KiB)
    int which = 0;                   // which copy the header came from
    bool unlocked = false, mounted = false, readOnly = false;
    uint8_t vmk[32]{};
    brook_xts xts{};
    brook_xts_aesni aesni{};
    bool useAesni = false;
    uint64_t encryptNs = 0, decryptNs = 0; // wall time of whole-run transforms
    uint64_t units = 0;
    uint8_t* bounce = nullptr; // staging: bounceUnits units (one when a large buffer is unavailable)
    uint32_t bounceUnits = 0;
    CryptVolIoStats stats{};
    CryptVolEdgeCache edge{}; // plaintext of the last partially written unit
    KMutex lock{};
    CryptDevice crypt{};
    uint8_t pdrv = 0;
    char desktopView[32]{}; // /media/Encrypted while published (cryptvol_desktop.h)
    // ext2 clean flag (13 Dec): s_state is set to "not clean" (with a flush
    // and read-back) before a writable mount and back to clean only by the
    // final shutdown sync. A volume found not clean stays marked so until
    // it is checked; it is never re-marked clean over stale bitmaps.
    LargeDataSession cleanSession{};
    bool cleanTracked = false, foundUnclean = false;
    int cleanError = 0; // last tracking error (0 = none)
    // Boot check (13 Dec): a volume found not clean is checked with the
    // pinned e2fsck -p -f before /mnt/crypt is mounted (after the scheduler
    // starts); a refusal mounts it read-only. checkState: none, pending,
    // running, repaired, refused, unavailable.
    const char* checkState = "none";
    int checkExit = -1;
    uint64_t checkMs = 0;
    bool mountedReadOnly = false, checkPending = false;
};

Volume g_volumes[MaxVolumes];
unsigned g_volumeCount;
bool g_volumeFlag, g_flagsRead;
// io-perf (12 Dec): batched unit runs and ext2 readahead, both default on.
// Boot overrides cryptvol-batch=off / cryptvol-stream-io=off restore the
// per-unit adapter and the unbuffered 64 KiB ext2 read path for A/B runs.
bool g_batchFlag = true, g_streamFlag = true, g_aesniFlag = true;
// cryptvol-parallel=off keeps every XTS transform on the calling thread.
bool g_parallelFlag = true;

// Cipher helper threads (13 Dec): a 1 MiB run is split between the caller and
// up to three helpers, cutting the time between ext2's write call and the
// USB command. Shared by all volumes; a span that finds it busy runs serially.
CryptVolParallel g_parallel;
KMutex g_parallelLock;
KSemaphore g_parallelWake[CryptVolParallel::MaxHelpers];
bool g_parallelStarted;

// Same clock as the USB phase timings (/proc/brook_usb_storage).
uint64_t CipherClockNs() {
    const auto precise = AudioClockNowNs();
    return precise ? precise : ApicTickCount() * 1000000;
}

void ParallelHelper(void* arg) {
    const uint32_t helper = uint32_t(reinterpret_cast<uintptr_t>(arg));
    for (;;) {
        KSemaphoreWait(&g_parallelWake[helper]);
        g_parallel.Work(helper);
    }
}

void ReadFlags();

void StartParallelHelpers() {
    ReadFlags();
    bool any = false;
    for (unsigned n = 0; n < g_volumeCount; ++n) any = any || g_volumes[n].unlocked;
    if (g_parallelStarted || !g_parallelFlag || !any) return;
    g_parallelStarted = true;
    KMutexInit(&g_parallelLock);
    const uint32_t cpus = SmpGetCpuCount();
    uint32_t wanted = cpus > 1 ? cpus - 1 : 0;
    if (wanted > CryptVolParallel::MaxHelpers) wanted = CryptVolParallel::MaxHelpers;
    static const char* const names[CryptVolParallel::MaxHelpers] = {"cryptvol-xts0", "cryptvol-xts1", "cryptvol-xts2"};
    uint32_t started = 0;
    for (; started < wanted; ++started) {
        KSemaphoreInit(&g_parallelWake[started], 0);
        Process* thread = KernelThreadCreate(names[started], ParallelHelper,
                                             reinterpret_cast<void*>(uintptr_t(started)), 1);
        if (!thread) break;
        SchedulerAddProcess(thread);
    }
    g_parallel.wake = [](uint32_t helper) { KSemaphoreSignal(&g_parallelWake[helper]); };
    g_parallel.relax = [] { SchedulerYield(); };
    __atomic_store_n(&g_parallel.helpers, started, __ATOMIC_RELEASE);
    KPrintf("cryptvol: %u XTS helper threads (%u CPUs)\n", started, cpus);
}

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
bool g_sealFlag;
// Pre-cap PCR snapshot (SHA-256 bank, PCR 4, 7, 12 ascending) taken right after
// the authority measurement: the values a later boot of the same loader,
// Secure Boot state and authority reproduces. Enrolment seals to these.
bool g_snapshotValid, g_capped, g_tpmReady;
uint8_t g_snapshot[3][tpm2::DigestBytes];
uint8_t g_binding[16];
#endif

void ReadFlags() {
    if (g_flagsRead) return;
    g_flagsRead = true;
    const auto on = [](const char* name) {
        const auto request = BootFeatureOverride(name);
#if defined(BROOK_CRYPTVOL_QEMU_TEST) || defined(BROOK_BRKVOL_QEMU_SCRIPT)
        const bool value = !request.data || features::Matches(request, "on"); // disposable QEMU kernels only
#else
        // Image default from the signed INITRD (/etc/<name>, builder
        // --volume-encryption): a trial set needs no boot-partition staging.
        // An explicit boot override still wins either way.
        char marker[48] = "/etc/";
        for (unsigned i = 0; name[i] && i < 40; ++i) marker[5 + i] = name[i];
        VnodeStat stat{};
        const bool imageDefault = VfsStatPath(marker, &stat) == 0 && !stat.isDir;
        const bool value = request.data ? features::Matches(request, "on") : imageDefault;
#endif
        if (request.data) BootFeatureApplied(name);
        return value;
    };
    g_volumeFlag = on("volume-encryption");
    const auto defaultOn = [](const char* name) {
        const auto request = BootFeatureOverride(name);
        if (!request.data) return true;
        BootFeatureApplied(name);
        return !features::Matches(request, "off");
    };
    g_batchFlag = defaultOn("cryptvol-batch");
    g_streamFlag = defaultOn("cryptvol-stream-io");
    g_aesniFlag = defaultOn("cryptvol-aesni") && brook_aesni_available();
    g_parallelFlag = defaultOn("cryptvol-parallel");
    KPrintf("cryptvol: batch=%s stream-io=%s aesni=%s parallel=%s\n", g_batchFlag ? "on" : "off",
            g_streamFlag ? "on" : "off", g_aesniFlag ? "on" : "off", g_parallelFlag ? "on" : "off");
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    g_sealFlag = on("tpm-seal") && !KernelBootVolumeKey().Managed();
    KPrintf("cryptvol: volume-encryption=%s tpm-seal=%s role=%s\n", g_volumeFlag ? "on" : "off",
            g_sealFlag ? "on" : "off", BROOK_CRYPTVOL_ROLE);
#else
    KPrintf("cryptvol: volume-encryption=%s key-source=loader\n", g_volumeFlag ? "on" : "off");
#endif
}

void* PageAlloc(uint64_t bytes) {
    const uint64_t pages = (bytes + 4095) / 4096;
    return reinterpret_cast<void*>(VmmAllocPages(pages).raw());
}
void PageFree(void* p, uint64_t bytes) {
    if (!p) return;
    brook_crypt_wipe(p, bytes);
    VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(p)), (bytes + 4095) / 4096);
}
#if defined(BROOK_TPM_SEAL)
extern "C" void* ArgonAlloc(void*, size_t bytes) { return PageAlloc(bytes); }
extern "C" void ArgonFree(void*, void* p, size_t bytes) { PageFree(p, bytes); }

struct RngState { bool failed = false; };
extern "C" void KernelRng(void* ctx, uint8_t* out, size_t len) {
    if (!StrongRandomBytes(out, uint32_t(len))) {
        static_cast<RngState*>(ctx)->failed = true;
        brook_crypt_wipe(out, len);
    }
}
bool TpmRandom(void*, uint8_t* out, uint32_t count) { return StrongRandomBytes(out, count); }

class KernelTransport final : public tpm2::Transport {
public:
    bool Transact(const uint8_t* command, uint32_t commandBytes, uint8_t* response, uint32_t capacity,
                  uint32_t& responseBytes) override {
        const auto result = TpmSealTransact(command, commandBytes, response, capacity, responseBytes);
        if (result == TpmResult::Success) return true;
        KPrintf("cryptvol: tpm transport %s\n", TpmResultName(result));
        return false;
    }
};
// The kernel runs no global constructors: build the client in place on first use.
alignas(KernelTransport) unsigned char g_transportStorage[sizeof(KernelTransport)];
alignas(tpm2::Client) unsigned char g_clientStorage[sizeof(tpm2::Client)];
tpm2::Client* g_clientPtr;
tpm2::Client& Tpm() {
    if (!g_clientPtr) {
        auto* transport = new (g_transportStorage) KernelTransport();
        g_clientPtr = new (g_clientStorage) tpm2::Client(*transport, TpmRandom, nullptr);
    }
    return *g_clientPtr;
}
#define g_client Tpm()

void LogResult(const char* what, const tpm2::Result& r) {
    KPrintf("cryptvol: %s status=%s rc=0x%x cc=0x%x\n", what, tpm2::StatusName(r.status), r.rc, r.command);
}

#endif

// ---- Block adapter ----

// Lower adapter for cryptvol_io.h: a run of units is one partition request.
struct VolumeLower {
    Volume& v;
    int read(uint64_t unit, uint32_t count, uint8_t* out) {
        const uint64_t bytes = uint64_t(count) * Unit;
        const int n = v.partition->ops->read(v.partition, v.header->data_offset + unit * Unit, out, bytes);
        return n == int(bytes) ? 0 : (n < 0 ? n : -5);
    }
    int write(uint64_t unit, uint32_t count, uint8_t* cipher) {
        const uint64_t bytes = uint64_t(count) * Unit;
        const int n = DeviceWrite(v.partition, v.header->data_offset + unit * Unit, cipher, bytes);
        return n == int(bytes) ? 0 : (n < 0 ? n : -5);
    }
    void decrypt(uint64_t unit, uint8_t* data) {
        if (v.useAesni) brook_xts_aesni_decrypt(&v.aesni, unit, data, Unit);
        else brook_xts_decrypt(&v.xts, unit, data, Unit);
    }
    void encrypt(uint64_t unit, uint8_t* data) {
        if (v.useAesni) brook_xts_aesni_encrypt(&v.aesni, unit, data, Unit);
        else brook_xts_encrypt(&v.xts, unit, data, Unit);
    }
    void wipe(void* data, size_t bytes) { brook_crypt_wipe(data, bytes); }
    static void RunUnits(void* ctx, uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) {
        auto& volume = *static_cast<Volume*>(ctx);
        for (uint32_t i = 0; i < count; ++i, data += Unit) {
            if (volume.useAesni) {
                if (encrypt) brook_xts_aesni_encrypt(&volume.aesni, unit + i, data, Unit);
                else brook_xts_aesni_decrypt(&volume.aesni, unit + i, data, Unit);
            } else {
                if (encrypt) brook_xts_encrypt(&volume.xts, unit + i, data, Unit);
                else brook_xts_decrypt(&volume.xts, unit + i, data, Unit);
            }
        }
    }
    void transform(uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) {
        const uint64_t began = CipherClockNs();
        struct Timed {
            Volume& v; uint64_t began; bool encrypt;
            ~Timed() {
                const uint64_t ended = CipherClockNs();
                if (ended >= began) (encrypt ? v.encryptNs : v.decryptNs) += ended - began;
            }
        } timed{v, began, encrypt};
        // Helpers only ever touch this volume while the caller waits in Run().
        if (__atomic_load_n(&g_parallel.helpers, __ATOMIC_ACQUIRE) &&
            count >= 2 * g_parallel.minPartUnits && KMutexTryLock(&g_parallelLock)) {
            g_parallel.Run(RunUnits, &v, unit, count, data, encrypt);
            KMutexUnlock(&g_parallelLock);
            return;
        }
        RunUnits(&v, unit, count, data, encrypt);
    }
};

// Largest lower request: the USB system transport moves at most 1 MiB per
// SCSI command, so larger runs gain nothing.
constexpr uint32_t StagingUnits = (1u << 20) / Unit;

int CryptRead(Device* dev, uint64_t offset, void* buf, uint64_t len) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (!v.unlocked) return -5;
    const uint64_t size = v.units * Unit;
    if (offset > size || len > size - offset || len > 0x7fffffffu) return -22;
    KMutexLock(&v.lock);
    VolumeLower lower{v};
    const int error = CryptVolReadSpan(lower, offset, static_cast<uint8_t*>(buf), len, v.bounce,
                                       g_batchFlag ? StagingUnits : 1, &v.stats);
    KMutexUnlock(&v.lock);
    return error ? error : int(len);
}

int CryptWrite(Device* dev, uint64_t offset, const void* buf, uint64_t len) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (!v.unlocked || v.readOnly) return -30;
    const uint64_t size = v.units * Unit;
    if (offset > size || len > size - offset || len > 0x7fffffffu) return -22;
    KMutexLock(&v.lock);
    VolumeLower lower{v};
    const int error = CryptVolWriteSpan(lower, offset, static_cast<const uint8_t*>(buf), len, v.bounce,
                                        g_batchFlag ? v.bounceUnits : 1, &v.stats,
                                        g_batchFlag ? &v.edge : nullptr);
    KMutexUnlock(&v.lock);
    return error ? error : int(len);
}

int CryptIoctl(Device* dev, uint32_t cmd, void* arg) {
    auto& v = *static_cast<CryptDevice*>(dev->priv)->volume;
    if (cmd == DEVICE_IOCTL_FLUSH) return v.readOnly ? 0 : DeviceFlush(v.partition);
    // ext2 sizes its coalesced reads and readahead window from these.
    if (cmd == DEVICE_IOCTL_PREFERRED_READ_BYTES) return g_batchFlag ? int(StagingUnits * Unit) : -95;
    if (cmd == DEVICE_IOCTL_EXT2_STREAM_IO) return g_streamFlag ? 1 : 0;
    // Discard passthrough (12 Dec). Plaintext unit N is ciphertext unit N at
    // data_offset, so whole 4 KiB units map 1:1 onto the backing extent. The
    // device learns which units are free; that is what TRIM is for.
    if (cmd == DEVICE_IOCTL_USB_UNMAP_LIMITS)
        return v.readOnly || !v.unlocked ? -95 : v.partition->ops->ioctl(v.partition, cmd, arg);
    if (cmd == DEVICE_IOCTL_USB_UNMAP) {
        if (v.readOnly || !v.unlocked) return -30;
        if (!arg) return -22;
        const auto& plain = *static_cast<const UsbUnmapBatch*>(arg);
        if (!plain.ranges || !plain.count || plain.count > UsbUnmapMaxRanges) return -22;
        DeviceWriteWindow mapped[UsbUnmapMaxRanges];
        const uint64_t size = v.units * Unit;
        for (uint32_t i = 0; i < plain.count; ++i) {
            const auto& r = plain.ranges[i];
            if (!r.length || r.start % Unit || r.length % Unit || r.start > size || r.length > size - r.start)
                return -22;
            mapped[i] = {v.header->data_offset + r.start, r.length};
        }
        UsbUnmapBatch batch{mapped, plain.count};
        KMutexLock(&v.lock);
        v.edge.Drop(); // discarded units no longer hold the remembered image
        const int result = v.partition->ops->ioctl(v.partition, cmd, &batch);
        KMutexUnlock(&v.lock);
        return result;
    }
    if (cmd == DEVICE_IOCTL_READ_ONLY && v.readOnly) return 1;
    if (cmd == DEVICE_IOCTL_READ_ONLY && v.partition->ops->ioctl)
        return v.partition->ops->ioctl(v.partition, cmd, nullptr);
    return -95;
}
uint64_t CryptBlockCount(Device* dev) { return static_cast<CryptDevice*>(dev->priv)->volume->units * (Unit / 512); }
uint32_t CryptBlockSize(Device*) { return 512; }

BlockDeviceOps g_cryptOps = {
    .read = CryptRead,
    .write = CryptWrite,
    .ioctl = CryptIoctl,
    .close = nullptr,
    .block_count = CryptBlockCount,
    .block_size = CryptBlockSize,
};

// ---- Header I/O ----

bool ReadHeader(Device* partition, brkvol_header* h, int& which) {
    auto* copies = static_cast<uint8_t*>(PageAlloc(2 * BRKVOL_COPY_BYTES));
    if (!copies) return false;
    const int n = partition->ops->read(partition, 0, copies, 2 * BRKVOL_COPY_BYTES);
    const bool ok = n == int(2 * BRKVOL_COPY_BYTES) &&
                    brkvol_select(copies, copies + BRKVOL_COPY_BYTES, h, &which) == BRKVOL_OK;
    PageFree(copies, 2 * BRKVOL_COPY_BYTES);
    return ok;
}

#if defined(BROOK_TPM_SEAL)
// Spec 4.2 commit order: seqno+1, write one copy, flush, write the other, flush.
int CommitHeader(Volume& v) {
    if (!brkvol_writable(v.header)) return BRKVOL_E_READONLY;
    v.header->seqno += 1;
    brkvol_seal_copy(v.header, v.vmk);
    const uint64_t first = (v.header->seqno % 2) ? BRKVOL_COPY_BYTES : 0;
    const uint64_t order[2] = {first, first ? uint64_t{0} : uint64_t{BRKVOL_COPY_BYTES}};
    for (const uint64_t at : order) {
        if (DeviceWrite(v.partition, at, v.header->raw, BRKVOL_COPY_BYTES) != int(BRKVOL_COPY_BYTES) ||
            DeviceFlush(v.partition) != 0)
            return BRKVOL_E_RESOURCE;
    }
    return BRKVOL_OK;
}

#endif

// ---- Discard (TRIM) before mount ----
// Marker /etc/brkvol-trim (signed INITRD) or /nix/var/brkvol-trim uses the
// /etc/usb-system-trim grammar: empty = dry run; "run [minMiB [maxMiB]]".
// The filesystem is not mounted yet, so the clean on-disk bitmaps are
// authoritative (Ext2TrimScanClean).
void TrimBeforeMount(Volume& v, unsigned index) {
    auto* marker = VfsOpen("/etc/brkvol-trim", VFS_O_STREAM);
    if (!marker) marker = VfsOpen("/nix/var/brkvol-trim", VFS_O_STREAM);
    if (!marker) return;
    VnodeStat stat{};
    char mode[32]{};
    uint64_t offset = 0;
    const bool valid = !VfsStat(marker, &stat) && !stat.isDir && !stat.isSymlink && stat.size <= sizeof(mode) &&
                       VfsRead(marker, mode, stat.size, &offset) == int(stat.size);
    VfsRelease(marker);
    SsdTrimRequest request{};
    if (!valid || !SsdTrimParseRequest(mode, uint32_t(stat.size), request)) {
        KPrintf("BRKVOL_TRIM {\"volume\":%u,\"state\":\"invalid-marker\"}\n", index);
        return;
    }
    Device* dev = &v.crypt.device;
    UsbUnmapLimits limits{};
    int result = CryptIoctl(dev, DEVICE_IOCTL_USB_UNMAP_LIMITS, &limits);
    if (result) {
        KPrintf("BRKVOL_TRIM {\"volume\":%u,\"state\":\"probe\",\"error\":%d}\n", index, result);
        return;
    }
    UsbTrimBatchPlan plan(limits, uint64_t(request.maximumMiB) * 2048);
    auto* scan = static_cast<Ext2TrimScan*>(PageAlloc(sizeof(Ext2TrimScan)));
    if (!scan) return;
    uint8_t sb[1024];
    if (CryptRead(dev, 1024, sb, sizeof sb) != int(sizeof sb)) {
        PageFree(scan, sizeof(Ext2TrimScan));
        return;
    }
    uint32_t batches = 0;
    auto submit = [&](const DeviceWriteWindow* ranges, uint32_t count) {
        if (request.run) {
            UsbUnmapBatch batch{ranges, count};
            result = CryptIoctl(dev, DEVICE_IOCTL_USB_UNMAP, &batch);
            if (result) return false;
        }
        ++batches;
        return true;
    };
    const TrimRange bounds{0, v.units * (Unit / 512)};
    const auto scanned = Ext2TrimScanClean(bounds, sb + 104, request.minimumMiB * 256, *scan,
        [&](uint64_t at, void* data, uint32_t size) { return CryptRead(dev, at, data, size) == int(size); },
        [&](TrimRange range) { return plan.Add(range, submit); });
    PageFree(scan, sizeof(Ext2TrimScan));
    if (scanned == Ext2TrimScanResult::Ok) {
        if (plan.Drain(submit) && request.run && batches) result = DeviceFlush(v.partition);
    } else if (scanned != Ext2TrimScanResult::Cancelled) {
        result = scanned == Ext2TrimScanResult::IoError ? -5 : scanned == Ext2TrimScanResult::Dirty ? -117 : -22;
    }
    KPrintf("BRKVOL_TRIM {\"volume\":%u,\"state\":\"done\",\"mode\":\"%s\",\"batches\":%u,"
            "\"sectors\":%lu,\"error\":%d}\n", index, request.run ? "run" : "dry-run", batches,
            static_cast<unsigned long>(plan.total), result);
}

// ---- Clean-state tracking ----
int CleanRead(void* ctx, uint64_t at, void* data, uint32_t bytes) {
    return CryptRead(&static_cast<Volume*>(ctx)->crypt.device, at, data, bytes);
}
int CleanWrite(void* ctx, uint64_t at, const void* data, uint32_t bytes) {
    return CryptWrite(&static_cast<Volume*>(ctx)->crypt.device, at, data, bytes);
}
int CleanFlush(void* ctx) { return DeviceFlush(&static_cast<Volume*>(ctx)->crypt.device); }
WritableDesktopIo CleanIo(Volume& v) { return {&v, CleanRead, CleanWrite, CleanFlush}; }

// Before a writable mount: mark the filesystem not clean, durably. Volumes
// whose superblock is not the kernel's BRKVOL ext2 layout are left alone
// (tracking off), and the mount proceeds in every case, as before.
void MarkMountedUnclean(Volume& v, unsigned index) {
    uint8_t sb[1024];
    if (CryptRead(&v.crypt.device, 1024, sb, sizeof sb) != int(sizeof sb)) {
        v.cleanError = -5;
        KPrintf("cryptvol: volume %u clean-state read failed\n", index);
        return;
    }
    uint8_t uuid[16];
    __builtin_memcpy(uuid, sb + 104, sizeof uuid);
    LargeExt2Geometry geometry{};
    const uint64_t bytes = v.units * Unit;
    const auto state = LargeExt2ClassifyHeader(sb, sizeof sb, bytes, uuid, geometry);
    if (state == LargeExt2HeaderState::Invalid) {
        KPrintf("cryptvol: volume %u ext2 layout not tracked for clean state\n", index);
        return;
    }
    if (state == LargeExt2HeaderState::NeedsCheck) {
        // Only reachable if the check was skipped; never mark clean here.
        v.foundUnclean = true;
        KPrintf("cryptvol: volume %u is not clean and was not checked; it stays marked not clean\n", index);
        return;
    }
    const uint32_t capacity = (geometry.descriptorBytes + Unit - 1) / Unit * Unit;
    auto* gdt = static_cast<uint8_t*>(PageAlloc(capacity));
    if (!gdt) { v.cleanError = -12; return; }
    const int begun = v.cleanSession.Begin(CleanIo(v), bytes, uuid, gdt, capacity);
    PageFree(gdt, capacity);
    if (begun || !v.cleanSession.Arm()) {
        v.cleanError = begun ? begun : -5;
        KPrintf("cryptvol: volume %u could not mark ext2 in use (%d)\n", index, v.cleanError);
        return;
    }
    v.cleanTracked = true;
}

LargeExt2HeaderState ReadCleanState(Volume& v) {
    uint8_t sb[1024];
    if (CryptRead(&v.crypt.device, 1024, sb, sizeof sb) != int(sizeof sb)) return LargeExt2HeaderState::Invalid;
    LargeExt2Geometry geometry{};
    return LargeExt2ClassifyHeader(sb, sizeof sb, v.units * Unit, sb + 104, geometry);
}

bool CheckerPresent() {
    VnodeStat stat{};
    return VfsLstatPath(UsbSystemFsckPath, &stat) == 0 && !stat.isDir && !stat.isSymlink && stat.size;
}

// Files access (14 Dec, cryptvol_desktop.h): hand a freshly formatted root
// to the desktop user, then publish the /media view Files lists.
void ShowOnDesktop(Volume& v, unsigned index, bool readOnly) {
    VnodeStat root{};
    if (!readOnly && VfsLstatPath(CryptVolMountPoint, &root) == 0 && CryptVolRootNeedsDesktopOwner(root)) {
        const int error = VfsChownPath(CryptVolMountPoint, DesktopUid, DesktopGid);
        if (error) KPrintf("cryptvol: volume %u root stays root-owned (chown %d)\n", index, error);
        else KPrintf("cryptvol: volume %u root given to uid %u (desktop)\n", index, DesktopUid);
    }
    if (v.desktopView[0]) return;
    if (CryptVolPublishDesktopView("ext2", v.pdrv, readOnly, v.desktopView, sizeof v.desktopView))
        KPrintf("cryptvol: volume %u shown in Files at %s\n", index, v.desktopView);
    else
        KPrintf("cryptvol: volume %u: no /media view (Files will not list it)\n", index);
}

// Mount the bound drive. Writable mounts are marked not clean first.
bool MountBound(Volume& v, unsigned index, bool readOnly) {
    if (!readOnly) MarkMountedUnclean(v, index);
    if (!VfsMountConfigured("/mnt/crypt", "ext2", v.pdrv, readOnly ? MountReadOnly : 0)) {
        KPrintf("cryptvol: volume %u unlocked but ext2 mount failed (drive %u)\n", index, v.pdrv);
        return false;
    }
    v.mounted = true;
    v.mountedReadOnly = readOnly;
    // The 16 MiB cadence relies on a boot check after a crash. Without a
    // checker in this image, or on a layout whose clean state is not tracked
    // (so a crash would go unnoticed), keep the general 256-operation interval.
    if (!readOnly && (!v.cleanTracked || !CheckerPresent()) && Ext2SetAutoSyncOps(v.pdrv, 256))
        KPrintf("cryptvol: volume %u: %s, automatic sync every 256 operations\n", index,
                v.cleanTracked ? "no checker" : "clean state not tracked");
    KPrintf("cryptvol: volume %u mounted at /mnt/crypt%s (%s, %lu units)\n", index, readOnly ? " read-only" : "",
            v.crypt.name, static_cast<unsigned long>(v.units));
    ShowOnDesktop(v, index, readOnly);
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    if (auto* proof = readOnly ? nullptr : VfsOpen("/mnt/crypt/proof.txt", VFS_O_STREAM)) {
        char text[80]{};
        uint64_t offset = 0;
        const auto bytes = VfsRead(proof, text, sizeof(text) - 1, &offset);
        VfsRelease(proof);
        if (bytes > 0) {
            for (auto& ch : text) if (ch == '\n') ch = ' ';
            KPrintf("cryptvol: proof.txt: %s\n", text);
        }
    }
#endif
    return true;
}

// ---- Boot check of a volume found not clean ----
bool g_workersStarted;
void CheckThread(void* arg);

void StartCheck(unsigned index) {
    Process* thread = KernelThreadCreate("cryptvol-fsck", CheckThread, reinterpret_cast<void*>(uintptr_t(index)));
    if (!thread) {
        auto& v = g_volumes[index];
        v.checkPending = false;
        v.checkState = "refused";
        KPrintf("cryptvol: volume %u: cannot start the check thread; mounting read-only\n", index);
        (void)MountBound(v, index, true);
        return;
    }
    SchedulerAddProcess(thread);
}

void CheckThread(void* arg) {
    const unsigned index = unsigned(reinterpret_cast<uintptr_t>(arg));
    auto& v = g_volumes[index];
    const uint64_t began = CipherClockNs();
    v.checkState = "running";
    // Only unclean volumes are checked: a recovery on the boot splash.
    const int splash = BootLogoActivityBegin("Checking encrypted volume", true);
    auto finish = [&](const char* state, bool readOnly, const char* why, int code) {
        BootLogoActivityEnd(splash);
        const uint64_t ended = CipherClockNs();
        v.checkMs = ended >= began ? (ended - began) / 1000000 : 0;
        v.checkState = state;
        v.checkPending = false;
        if (readOnly)
            KPrintf("cryptvol: volume %u NOT repaired: %s (%d); mounting /mnt/crypt READ-ONLY. "
                    "Run e2fsck -f on the volume (brkvolctl decrypt, or a later boot) to restore writes\n",
                    index, why, code);
        (void)MountBound(v, index, readOnly);
        for (;;) SchedulerSleepMs(60000);
    };
    ExecutableImage checker{};
    const char* problem = nullptr;
    if (const int error = ReadPinnedBootFsck(&checker, &problem)) {
        finish("unavailable", true, problem, error);
    }
    KPrintf("cryptvol: volume %u was not cleanly unmounted; running %s -p -f before mounting /mnt/crypt\n", index,
            UsbSystemFsckPath);
    const char* argv[] = {UsbSystemFsckPath, "-p", "-f", CryptFsckDevice, nullptr};
    const char* env[] = {"PATH=/boot", "LANG=C", nullptr};
    FdEntry fds[3]{};
    fds[0].type = FdType::DevNull;
    fds[1].type = fds[2].type = FdType::DebugConsole;
    Process* child = ProcessCreateExecutable(checker, 4, argv, 2, env, fds, 0, 0);
    FreeExecutableImage(&checker);
    if (!child) finish("refused", true, "cannot start e2fsck", -12);
    child->parentPid = ProcessCurrent()->tgid;
    FdReleaseOwnedEntry(child->fds[3]);
    child->fds[3] = {};
    const uint16_t pid = child->pid;
    const uint64_t incarnation = child->incarnation;
    if (!UsbSystemFsckSessionBegin(&v.crypt.device, child, BootFsckAccess::CryptRepair)) {
        ProcessDiscardUnpublished(child);
        finish("refused", true, "device session", -13);
    }
    SchedulerAddProcess(child);
    constexpr unsigned limitMs = 15 * 60 * 1000, pollMs = 100;
    ChildWaitSnapshot result{};
    int waited = 0;
    for (unsigned elapsed = 0; elapsed < limitMs && !waited; elapsed += pollMs) {
        waited = SchedulerWaitChild(ProcessCurrent(), 1, pid, 4, &result);
        if (!waited) SchedulerSleepMs(pollMs);
    }
    if (waited == 1 && result.incarnation != incarnation) waited = -3;
    if (waited != 1) {
        const int failure = waited;
        if (auto* process = SchedulerFindProcessReference(pid)) {
            if (process->incarnation == incarnation) SchedulerRequestFatalSignal(process, 9);
            ProcessUnref(process);
        }
        for (unsigned i = 0; i < 3000 && waited == 0; ++i) {
            SchedulerSleepMs(10);
            waited = SchedulerWaitChild(ProcessCurrent(), 1, pid, 4, &result);
        }
        UsbSystemFsckSessionEnd(BootFsckAccess::CryptRepair);
        finish("refused", true, failure ? "e2fsck wait failed" : "e2fsck timed out", failure);
    }
    if (!UsbSystemFsckSessionEnd(BootFsckAccess::CryptRepair)) finish("refused", true, "device view still open", -16);
    const bool exited = result.code == 1;
    v.checkExit = exited ? (result.status >> 8) & 0xff : -1;
    // The volume is not mounted, so e2fsck's "reboot" bit (2) needs no reboot.
    const auto action = UsbSystemFsckClassify(exited, v.checkExit);
    KPrintf("CRYPTVOL_FSCK volume=%u exit=%d signal=%d action=%s\n", index, v.checkExit,
            exited ? 0 : result.status & 0x7f, action == UsbSystemFsckAction::Refuse ? "read-only" : "mount");
    if (action == UsbSystemFsckAction::Refuse)
        finish("refused", true, exited ? "e2fsck left errors uncorrected" : "e2fsck did not exit normally",
               exited ? v.checkExit : -(result.status & 0x7f));
    if (const int flushed = DeviceFlush(&v.crypt.device)) finish("refused", true, "flush after e2fsck", flushed);
    if (ReadCleanState(v) != LargeExt2HeaderState::Clean)
        finish("refused", true, "e2fsck left the filesystem marked not clean", v.checkExit);
    KPrintf("cryptvol: volume %u checked (e2fsck exit %d)\n", index, v.checkExit);
    finish("repaired", false, "", 0);
}

// ---- Unlock and mount ----

bool Activate(Volume& v, unsigned index, uint8_t* nextDrive = nullptr) {
    if (v.header->flags & BRKVOL_FLAG_REENCRYPT) {
        KPrintf("cryptvol: volume %u has an interrupted rekey; finish it with brkvolctl (not mounted)\n", index);
        return false;
    }
    uint8_t key[64];
    const int keyed = brkvol_xts_key(v.vmk, v.header, v.header->epoch, key);
    const bool keyedOk = keyed == BRKVOL_OK && brook_xts_init(&v.xts, key) == 1; // 1 = initialised
    // Same key, same unit tweak: the AES-NI path is byte-identical (test_xts_aesni).
    v.useAesni = keyedOk && g_aesniFlag && brook_xts_aesni_init(&v.aesni, key) == 1;
    brook_crypt_wipe(key, sizeof(key));
    if (!keyedOk) {
        KPrintf("cryptvol: volume %u XTS key setup failed\n", index);
        return false;
    }
    v.units = brkvol_units(v.header);
    // A 1 MiB staging buffer lets a write run go down as one request; fall
    // back to one unit (the old per-unit behaviour) if it is unavailable.
    v.bounceUnits = StagingUnits;
    v.bounce = static_cast<uint8_t*>(PageAlloc(uint64_t(StagingUnits) * Unit));
    if (!v.bounce) {
        v.bounceUnits = 1;
        v.bounce = static_cast<uint8_t*>(PageAlloc(Unit));
    }
    v.edge = {};
    v.edge.plain = static_cast<uint8_t*>(PageAlloc(CryptVolEdgeCache::Slots * Unit)); // optional: null disables it
    if (!v.bounce) {
        KPrintf("cryptvol: volume %u bounce allocation failed\n", index);
        return false;
    }
    KMutexInit(&v.lock);
    auto& c = v.crypt;
    c.volume = &v;
    const char prefix[] = "crypt";
    unsigned n = 0;
    for (; prefix[n]; ++n) c.name[n] = prefix[n];
    c.name[n++] = char('0' + index);
    c.name[n] = 0;
    c.device = {reinterpret_cast<const DeviceOps*>(&g_cryptOps), c.name, DeviceType::Block, &c};
    if (!DeviceRegister(&c.device)) {
        KPrintf("cryptvol: volume %u device registration failed\n", index);
        return false;
    }
    if (!v.readOnly) TrimBeforeMount(v, index);
    for (uint8_t slot = nextDrive ? *nextDrive : 1; slot < 16; ++slot) {
        if (!Ext2DriveAvailable(slot) || !Ext2BindDevice(slot, &c.device)) continue;
        if (nextDrive) *nextDrive = slot + 1;
        v.pdrv = slot;
        if (!v.readOnly && ReadCleanState(v) == LargeExt2HeaderState::NeedsCheck) {
            v.foundUnclean = true;
            if (!CheckerPresent()) {
                v.checkState = "unavailable";
                KPrintf("cryptvol: volume %u NOT clean and %s is missing; mounting /mnt/crypt READ-ONLY\n", index,
                        UsbSystemFsckPath);
                return MountBound(v, index, true);
            }
            // e2fsck needs the scheduler: the drive stays bound, the mount waits.
            v.checkState = "pending";
            v.checkPending = true;
            KPrintf("cryptvol: volume %u not clean; e2fsck before mounting /mnt/crypt\n", index);
            if (g_workersStarted) StartCheck(index);
            return true;
        }
        return MountBound(v, index, v.readOnly);
    }
    KPrintf("cryptvol: no free ext2 drive slot\n");
    return false;
}

#if defined(BROOK_TPM_SEAL)
void FillMemory(brkvol_factors& f) {
    f.argon_alloc = ArgonAlloc;
    f.argon_free = ArgonFree;
    f.argon_max_kib = ArgonMaxKib;
}
#endif

#if defined(BROOK_CRYPTVOL_QEMU_TEST)

// One unlock attempt with the given factors; mounts on success.
int TryUnlock(unsigned index, brkvol_factors& f, const char* via) {
    auto& v = g_volumes[index];
    if (v.unlocked) return BRKVOL_OK;
    FillMemory(f);
    int slot = -1;
    const int r = brkvol_unlock(v.header, &f, v.vmk, &slot);
    if (r != BRKVOL_OK) {
        brook_crypt_wipe(v.vmk, sizeof(v.vmk));
        KPrintf("cryptvol: volume %u unlock via %s failed: %s\n", index, via, brkvol_error_name(r));
        return r;
    }
    v.unlocked = true;
    KPrintf("cryptvol: volume %u unlocked via %s slot=%d factors=0x%x\n", index, via, slot,
            brkvol_slot_factors(v.header, unsigned(slot)));
    Activate(v, index);
    return BRKVOL_OK;
}

bool HasTpmSlotForUs(const Volume& v) {
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        if (!brkvol_slot_active(v.header, i) || !(brkvol_slot_factors(v.header, i) & BRKVOL_F_TPM)) continue;
        if (brook_crypt_equal(brkvol_slot(v.header, i) + 132, g_binding, 16)) return true;
    }
    return false;
}

int TpmUnlock(unsigned index, const uint8_t* pin, size_t pinBytes) {
    auto& v = g_volumes[index];
    if (!g_tpmReady) return BRKVOL_E_TPM;
    if (!HasTpmSlotForUs(v)) {
        KPrintf("cryptvol: volume %u has no TPM slot bound to this TPM (no unseal attempted)\n", index);
        return BRKVOL_E_NOMATCH;
    }
    tpm2::Srk srk;
    const auto opened = g_client.OpenSrk(srk);
    if (!opened.Ok()) {
        LogResult("srk", opened);
        return BRKVOL_E_TPM;
    }
    tpm2::UnsealContext ctx(&g_client, &srk);
    brkvol_factors f{};
    f.tpm_binding = srk.binding;
    f.tpm_unseal = tpm2::BrkvolTpmUnseal;
    f.tpm_ctx = &ctx;
    f.passphrase = pin;
    f.passphrase_len = pinBytes;
    f.exact_factors = pin ? (BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE) : BRKVOL_F_TPM;
    const uint32_t before = g_client.CommandsSent();
    const int r = TryUnlock(index, f, pin ? "tpm+pin" : "tpm");
    if (r != BRKVOL_OK && ctx.attempts) {
        LogResult("unseal", ctx.last);
        if (ctx.last.status == Status::PolicyMismatch)
            KPrintf("cryptvol: PCR policy differs from the sealed policy; TPM2_Unseal not sent\n");
    }
    KPrintf("cryptvol: tpm attempts=%u commands=%u\n", ctx.attempts, g_client.CommandsSent() - before);
    const auto flushed = g_client.FlushContext(srk.handle);
    if (!flushed.Ok()) LogResult("flush srk", flushed);
    return r;
}

// ---- PCR 12 authority (design 5.4) ----

int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// "BRKPCR12 authority v1" | role | update signer public key (32 bytes, zero
// when the image has none). The floor (anti-rollback generation) joins this
// event when the update floor ships; see REVIEW-BRIEF.md.
uint16_t AuthorityEvent(uint8_t (&event)[96]) {
    constexpr char tag[] = "BRKPCR12 authority v1";
    uint16_t n = 0;
    for (unsigned i = 0; tag[i]; ++i) event[n++] = uint8_t(tag[i]);
    event[n++] = 0;
    constexpr char role[] = BROOK_CRYPTVOL_ROLE;
    for (unsigned i = 0; role[i] && i < 16; ++i) event[n++] = uint8_t(role[i]);
    event[n++] = 0;
    uint8_t key[32]{};
    if (auto* file = VfsOpen("/etc/rtx-update-signer", VFS_O_STREAM)) {
        char text[66]{};
        uint64_t offset = 0;
        const auto bytes = VfsRead(file, text, sizeof(text), &offset);
        VfsRelease(file);
        if (bytes >= 64) {
            for (unsigned i = 0; i < 32; ++i) {
                const int hi = Hex(text[2 * i]), lo = Hex(text[2 * i + 1]);
                if (hi < 0 || lo < 0) { brook_crypt_wipe(key, sizeof(key)); break; }
                key[i] = uint8_t(16 * hi + lo);
            }
        }
    }
    for (uint8_t b : key) event[n++] = b;
    return n;
}

void Cap() {
    if (!g_tpmReady || g_capped) return;
    const auto r = g_client.PcrEvent(reinterpret_cast<const uint8_t*>(CapEvent), sizeof(CapEvent) - 1);
    g_capped = r.Ok();
    if (g_capped) KPrintf("cryptvol: PCR 12 capped\n");
    else LogResult("PCR 12 cap", r);
}

// Disposable QEMU kernels only: secrets from initrd files stand in for the
// console prompt so the proof can run unattended.
size_t ReadSecretFile(const char* path, uint8_t* out, size_t capacity) {
    auto* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return 0;
    uint64_t offset = 0;
    const auto bytes = VfsRead(file, out, capacity, &offset);
    VfsRelease(file);
    if (bytes <= 0) return 0;
    size_t n = size_t(bytes);
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) --n;
    return n;
}

int Enroll(unsigned index, bool withPin, const uint8_t* pin, size_t pinBytes) {
    auto& v = g_volumes[index];
    if (!v.unlocked) return BRKVOL_E_ARG;
    if (!g_tpmReady || !g_snapshotValid) return BRKVOL_E_TPM;
    tpm2::Srk srk;
    auto r = g_client.OpenSrk(srk);
    if (!r.Ok()) {
        LogResult("srk", r);
        return BRKVOL_E_TPM;
    }
    const uint16_t factors = withPin ? (BRKVOL_F_TPM | BRKVOL_F_PASSPHRASE) : BRKVOL_F_TPM;
    uint8_t policy[tpm2::DigestBytes];
    tpm2::PolicyPcrDigest(tpm2::DefaultPcrMask, g_snapshot, policy);
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        const uint8_t* s = brkvol_slot(v.header, i);
        if (brkvol_slot_active(v.header, i) && brkvol_slot_factors(v.header, i) == factors &&
            brook_crypt_equal(s + 132, srk.binding, 16) && brook_crypt_equal(s + 156, policy, sizeof(policy))) {
            KPrintf("cryptvol: volume %u already has this %s slot (%u)\n", index, withPin ? "tpm+pin" : "tpm-only", i);
            g_client.FlushContext(srk.handle);
            return BRKVOL_OK;
        }
    }
    const int free = brkvol_free_slot(v.header);
    auto* e = static_cast<tpm2::Enrolment*>(PageAlloc(sizeof(tpm2::Enrolment)));
    int result = free < 0 ? free : (e ? BRKVOL_OK : BRKVOL_E_RESOURCE);
    if (result == BRKVOL_OK) {
        r = tpm2::EnrollSecret(g_client, srk, tpm2::DefaultPcrMask, g_snapshot, TpmRandom, nullptr, *e);
        if (!r.Ok()) {
            LogResult("seal", r);
            result = BRKVOL_E_TPM;
        }
    }
    g_client.FlushContext(srk.handle);
    if (result == BRKVOL_OK) {
        brkvol_slot_spec spec{};
        spec.factors = factors;
        spec.label = withPin ? "tpm+pin" : "tpm-only";
        tpm2::FillSlotSpec(srk, *e, spec);
        if (withPin) {
            spec.passphrase = pin;
            spec.passphrase_len = pinBytes;
            spec.argon_m_kib = 256 * 1024;
            spec.argon_t = 3;
            spec.argon_p = 1;
        }
        RngState rng;
        brkvol_factors mem{};
        FillMemory(mem);
        result = brkvol_build_slot(v.header, unsigned(free), v.vmk, &spec, KernelRng, &rng, &mem);
        if (result == BRKVOL_OK && rng.failed) result = BRKVOL_E_RESOURCE;
        if (result == BRKVOL_OK) result = CommitHeader(v);
        if (result == BRKVOL_OK)
            KPrintf("cryptvol: volume %u enrolled %s slot %d (PCR mask 0x%x, seqno %lu)\n", index,
                    withPin ? "tpm+pin" : "tpm-only", free, tpm2::DefaultPcrMask,
                    static_cast<unsigned long>(v.header->seqno));
    }
    PageFree(e, sizeof(tpm2::Enrolment));
    return result;
}

#endif

bool StrEq(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

void Status() {
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    KPrintf("cryptvol: %u volume(s); tpm=%s capped=%s snapshot=%s\n", g_volumeCount, g_tpmReady ? "ready" : "off",
            g_capped ? "yes" : "no", g_snapshotValid ? "yes" : "no");
#else
    KPrintf("cryptvol: %u volume(s); key-source=loader\n", g_volumeCount);
#endif
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        const auto& v = g_volumes[n];
        KPrintf("cryptvol: volume %u on %s seqno=%lu epoch=%u %s%s\n", n, v.partition->name,
                static_cast<unsigned long>(v.header->seqno), v.header->epoch, v.unlocked ? "unlocked" : "locked",
                v.mounted ? " mounted" : "");
        for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
            if (!brkvol_slot_active(v.header, i)) continue;
            const uint16_t factors = brkvol_slot_factors(v.header, i);
            KPrintf("cryptvol:   slot %u factors=0x%x\n", i, factors);
        }
    }
}

} // namespace

bool CryptVolEnabled() {
    ReadFlags();
    return g_volumeFlag;
}

namespace {
struct FormatRng { bool failed = false; };
void FormatRandom(void* ctx, uint8_t* out, size_t len) {
    if (len > 0xffffffffu || !StrongRandomBytes(out, uint32_t(len))) {
        static_cast<FormatRng*>(ctx)->failed = true;
        brook_crypt_wipe(out, len);
    }
}
} // namespace

CryptVolFormatResult CryptVolFormat(Device* view, const uint8_t* chosenUuid, bool overwrite) {
    CryptVolFormatResult out{};
    auto fail = [&](const char* stage, int error) { out.stage = stage; out.error = error; return out; };
    ReadFlags();
    if (!g_volumeFlag) return fail("volume-encryption-off", -1);
    if (!view || !view->ops || !view->ops->ioctl || view->ops->ioctl(view, DEVICE_IOCTL_READ_ONLY, nullptr) != 0)
        return fail("target-not-writable", -30);
    for (unsigned i = 0; i < g_volumeCount; ++i)
        if (g_volumes[i].partition == view && g_volumes[i].unlocked) return fail("target-in-use", -16);
    const uint64_t partBytes = DeviceBlockCount(view) * 512;
    char magic[8]{};
    if (view->ops->read(view, 0, magic, sizeof magic) != int(sizeof magic)) return fail("read", -5);
    if (brook_crypt_equal(magic, BRKVOL_MAGIC, 8) && !overwrite) return fail("already-brkvol", -17);

    // Geometry: header area, then an ext2 sized exactly to the data area.
    const uint64_t dataOffset = BRKVOL_DEFAULT_DATA_OFFSET;
    if (partBytes <= dataOffset) return fail("too-small", -28);
    BrkvolExt2Layout layout{};
    if (!BrkvolExt2Plan(partBytes - dataOffset, 256, layout)) return fail("ext2-geometry", -22);
    const uint64_t dataBytes = uint64_t(layout.blocks) * BrkvolExt2Block;

    auto* header = static_cast<brkvol_header*>(PageAlloc(sizeof(brkvol_header)));
    const uint32_t scratchBlocks = 16 + layout.descriptorBlocks;
    auto* scratch = static_cast<uint8_t*>(PageAlloc(uint64_t(scratchBlocks) * Unit));
    auto* cipher = static_cast<uint8_t*>(PageAlloc(16 * Unit));
    auto* zero = static_cast<uint8_t*>(PageAlloc(BRKVOL_COPY_BYTES));
    struct Secrets { uint8_t vmk[32], recovery[32], xtsKey[64]; brook_xts xts; } secrets{};
    auto cleanup = [&]() {
        brook_crypt_wipe(&secrets, sizeof secrets);
        PageFree(header, sizeof(brkvol_header));
        PageFree(scratch, uint64_t(scratchBlocks) * Unit);
        PageFree(cipher, 16 * Unit);
        PageFree(zero, BRKVOL_COPY_BYTES);
    };
    if (!header || !scratch || !cipher || !zero) { cleanup(); return fail("memory", -12); }
    brook_crypt_wipe(zero, BRKVOL_COPY_BYTES);

    FormatRng rng{};
    if (chosenUuid) __builtin_memcpy(out.uuid, chosenUuid, 16);
    else FormatRandom(&rng, out.uuid, 16);
    FormatRandom(&rng, secrets.vmk, 32);
    FormatRandom(&rng, secrets.recovery, 32);
    int r = rng.failed ? BRKVOL_E_RESOURCE : brkvol_init_header(header, out.uuid, dataOffset, dataBytes);
    if (r == BRKVOL_OK) {
        brkvol_slot_spec spec{};
        spec.factors = BRKVOL_F_RECOVERY;
        spec.label = "recovery";
        spec.recovery = secrets.recovery;
        r = brkvol_build_slot(header, 0, secrets.vmk, &spec, FormatRandom, &rng, nullptr);
        if (rng.failed) r = BRKVOL_E_RESOURCE;
    }
    if (r == BRKVOL_OK) r = brkvol_xts_key(secrets.vmk, header, header->epoch, secrets.xtsKey);
    if (r == BRKVOL_OK && brook_xts_init(&secrets.xts, secrets.xtsKey) != 1) r = BRKVOL_E_RESOURCE;
    if (r != BRKVOL_OK) { cleanup(); return fail("header", r); }

    // 1. Invalidate any previous header first: a crash from here on leaves
    //    "no volume", never a stale volume over new data.
    for (unsigned copy = 0; copy < 2; ++copy)
        if (DeviceWrite(view, copy * BRKVOL_COPY_BYTES, zero, BRKVOL_COPY_BYTES) != int(BRKVOL_COPY_BYTES)) {
            cleanup();
            return fail("clear-header", -5);
        }
    if (DeviceFlush(view)) { cleanup(); return fail("flush", -5); }

    // 2. ext2 metadata through the cipher (unit N at dataOffset + N*4096).
    const int formatted = BrkvolExt2Format(layout, out.uuid, 0, scratch, scratchBlocks,
        [&](uint64_t block, uint32_t count, const uint8_t* data) {
            if (count > 16 || block + count > layout.blocks) return false;
            __builtin_memcpy(cipher, data, uint64_t(count) * Unit);
            for (uint32_t i = 0; i < count; ++i)
                brook_xts_encrypt(&secrets.xts, block + i, cipher + uint64_t(i) * Unit, Unit);
            const uint64_t bytes = uint64_t(count) * Unit;
            return DeviceWrite(view, dataOffset + block * Unit, cipher, bytes) == int(bytes);
        });
    if (formatted || DeviceFlush(view)) { cleanup(); return fail("ext2", formatted ? formatted : -5); }

    // 3. Header last: seqno 1, copy 0, flush, copy 1, flush; then read back.
    header->seqno = 1;
    brkvol_seal_copy(header, secrets.vmk);
    for (unsigned copy = 0; copy < 2; ++copy)
        if (DeviceWrite(view, copy * BRKVOL_COPY_BYTES, header->raw, BRKVOL_COPY_BYTES) != int(BRKVOL_COPY_BYTES) ||
            DeviceFlush(view)) {
            cleanup();
            return fail("write-header", -5);
        }
    auto* check = static_cast<brkvol_header*>(PageAlloc(sizeof(brkvol_header)));
    int which = -1;
    const bool readBack = check && ReadHeader(view, check, which) &&
                          brook_crypt_equal(check->uuid, out.uuid, 16) && brkvol_mac_ok(check, secrets.vmk);
    PageFree(check, sizeof(brkvol_header));
    if (!readBack) { cleanup(); return fail("read-back", -5); }

    out.dataOffset = dataOffset;
    out.dataBytes = dataBytes;
    out.ext2Blocks = layout.blocks;
    out.ext2Groups = layout.groups;
    static_assert(sizeof out.recovery >= BRKVOL_RECOVERY_TEXT, "recovery key text buffer");
    brkvol_recovery_encode(secrets.recovery, out.recovery);

    // 4. Mount it now with the key in hand (no reboot needed for the trial).
    const unsigned index = g_volumeCount;
    if (CryptVolClaimPartition(view) && g_volumeCount == index + 1) {
        auto& v = g_volumes[index];
        __builtin_memcpy(v.vmk, secrets.vmk, 32);
        v.readOnly = false;
        v.unlocked = true;
        out.mounted = Activate(v, index, nullptr);
        brook_crypt_wipe(v.vmk, sizeof v.vmk);
        if (!out.mounted) v.unlocked = false;
    }
    cleanup();
    out.stage = "formatted";
    return out;
}

bool CryptVolClaimPartition(Device* partition) {
    ReadFlags();
    if (!partition || (!g_volumeFlag && !KernelBootVolumeKey().Managed())) return false;
    char magic[8]{};
    if (partition->ops->read(partition, 0, magic, sizeof(magic)) != int(sizeof(magic))) return false;
    if (!brook_crypt_equal(magic, BRKVOL_MAGIC, 8)) return false;
    if (!g_volumeFlag || g_volumeCount >= MaxVolumes) return true;
    auto& v = g_volumes[g_volumeCount];
    v.header = static_cast<brkvol_header*>(PageAlloc(sizeof(brkvol_header)));
    if (!v.header || !ReadHeader(partition, v.header, v.which)) {
        KPrintf("cryptvol: %s has BRKVOL1 magic but no valid header copy\n", partition->name);
        PageFree(v.header, sizeof(brkvol_header));
        v.header = nullptr;
        return true; // never probe it as a plain filesystem
    }
    v.partition = partition;
    KPrintf("cryptvol: claimed %s as volume %u (seqno %lu, epoch %u, %lu data bytes)\n", partition->name,
            g_volumeCount, static_cast<unsigned long>(v.header->seqno), v.header->epoch,
            static_cast<unsigned long>(v.header->data_bytes));
    ++g_volumeCount;
    return true;
}

#if defined(BROOK_TPM_SEAL)
// ---- Reseal option C (13 Dec): TPM-only slots across loader updates ----
//
// The loader hands over, beside the key, the PCR 4/7/12 values it read
// before its cap and this boot's PCR 4 event digests (BootTpmContext). With
// them the kernel can:
//   * pre-seal: before an authorized loader promotion, seal a new TPM-only
//     slot ("tpm-next") to PCR 4 as the candidate loader will measure it,
//     keeping PCR 7 and 12 (same Secure Boot state and loader authority);
//   * prune: on a confirmed root/catalog boot unlocked by a TPM-only slot,
//     remove other TPM-only slots bound to this TPM whose policy no longer
//     matches (an old loader's), keeping any slot sealed this boot.
// The VMK of the boot volume stays in kernel memory only on such boots
// (the XTS keys it derives are resident anyway) so the header can be
// re-MACed. The TPM path is armed only for the pre-seal's commands:
// CreatePrimary, Create, FlushContext (tpm2::SealCommandAllowed); no NV,
// persistent handles, hierarchy, DA or auth changes. Prune sends nothing.
namespace {
int g_bootVolume = -1;
int g_presealSlot = -1;   // slot sealed this boot (never pruned this boot)
struct TpmResealLog {
    char preseal[160] = "none";
    char prune[120] = "none";
};
TpmResealLog g_resealLog;

void SetLog(char* out, unsigned capacity, const char* a, const char* b = nullptr, const char* c = nullptr) {
    unsigned n = 0;
    const char* parts[] = {a, b, c};
    for (const char* part : parts) {
        for (; part && *part && n + 1 < capacity; ++part) out[n++] = *part;
    }
    out[n] = 0;
}

void HexText(char* out, const uint8_t* bytes, unsigned count) {
    static constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < count; ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * count] = 0;
}

void ContextPolicy(const BootTpmContext& c, const uint8_t* pcr4, uint8_t (&policy)[tpm2::DigestBytes]) {
    uint8_t values[3][tpm2::DigestBytes];
    for (unsigned i = 0; i < 32; ++i) {
        values[0][i] = pcr4[i];
        values[1][i] = c.pcr7[i];
        values[2][i] = c.pcr12[i];
    }
    tpm2::PolicyPcrDigest(tpm2::DefaultPcrMask, values, policy);
}

bool TpmOnlySlot(const brkvol_header* h, unsigned i) {
    return brkvol_slot_active(h, i) && brkvol_slot_factors(h, i) == BRKVOL_F_TPM &&
           brkvol_slot_epoch(h, i) == h->epoch;
}

Volume* ResealVolume() {
    if (g_bootVolume < 0) return nullptr;
    auto& v = g_volumes[g_bootVolume];
    if (!v.unlocked || v.readOnly || !v.header || !brkvol_writable(v.header) || !brkvol_mac_ok(v.header, v.vmk))
        return nullptr;
    return &v;
}

// At mount of the loader-keyed volume on a confirmed boot.
void PruneTpmSlots() {
    const auto* c = KernelBootTpmContext();
    auto* v = ResealVolume();
    if (!c || !v) return;
    if (!(c->flags & (BootTpmUnlockedByTpm | BootTpmResealed)) || c->unlockSlot < 0 ||
        unsigned(c->unlockSlot) >= BRKVOL_SLOT_COUNT) {
        SetLog(g_resealLog.prune, sizeof g_resealLog.prune, "skipped reason=not-tpm-unlocked");
        return;
    }
    if (!BootStickRunningConfirmed()) {
        SetLog(g_resealLog.prune, sizeof g_resealLog.prune, "deferred reason=unconfirmed-or-fallback-boot");
        return;
    }
    const unsigned keep = unsigned(c->unlockSlot);
    uint8_t policy[tpm2::DigestBytes];
    ContextPolicy(*c, c->pcr4, policy);
    const uint8_t* kept = brkvol_slot(v->header, keep);
    // The slot that opened (or was resealed in) this boot must carry exactly
    // the current policy; otherwise nothing here is trusted enough to prune by.
    if (!TpmOnlySlot(v->header, keep) || !brook_crypt_equal(kept + BRKVOL_S_TPM_POLICY, policy, sizeof policy)) {
        SetLog(g_resealLog.prune, sizeof g_resealLog.prune, "skipped reason=unlock-slot-policy-mismatch");
        return;
    }
    unsigned removed = 0;
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        if (i == keep || int(i) == g_presealSlot || !TpmOnlySlot(v->header, i)) continue;
        const uint8_t* s = brkvol_slot(v->header, i);
        if (!brook_crypt_equal(s + BRKVOL_S_TPM_BIND, kept + BRKVOL_S_TPM_BIND, 16)) continue;  // other TPM
        if (brook_crypt_equal(s + BRKVOL_S_TPM_POLICY, policy, sizeof policy)) continue;       // current twin
        if (brkvol_remove_slot(v->header, i) == BRKVOL_OK) ++removed;
    }
    if (!removed) {
        SetLog(g_resealLog.prune, sizeof g_resealLog.prune, "ok removed=0");
        return;
    }
    const int committed = CommitHeader(*v);
    char text[48];
    unsigned n = 0;
    const char* head = committed == BRKVOL_OK ? "ok removed=" : "failed commit removed=";
    for (; head[n]; ++n) text[n] = head[n];
    text[n++] = char('0' + removed);
    text[n] = 0;
    SetLog(g_resealLog.prune, sizeof g_resealLog.prune, text, committed == BRKVOL_OK ? nullptr : " ",
           committed == BRKVOL_OK ? nullptr : brkvol_error_name(committed));
    KPrintf("cryptvol: tpm prune %s (kept slot %u)\n", g_resealLog.prune, keep);
}

} // namespace

int CryptVolPresealLoader(const uint8_t* current, uint32_t currentBytes, const uint8_t* staged, uint32_t stagedBytes) {
    auto& log = g_resealLog.preseal;
    const auto refuse = [&](const char* reason, int code) {
        SetLog(log, sizeof log, code ? "refused reason=" : "skipped reason=", reason);
        KPrintf("cryptvol: tpm pre-seal %s\n", log);
        return code;
    };
    const auto* c = KernelBootTpmContext();
    if (!c) return refuse("no-tpm-context", -19);
    if (!(c->flags & BootTpmEventsValid)) return refuse("no-event-log", -19);
    auto* v = ResealVolume();
    if (!v) return refuse("volume-not-writable", -30);
    uint8_t currentHash[32], candidateHash[32];
    if (pcr4::Authenticode(current, currentBytes, currentHash) != pcr4::PeError::None)
        return refuse("current-loader-not-pe", -22);
    if (pcr4::Authenticode(staged, stagedBytes, candidateHash) != pcr4::PeError::None)
        return refuse("candidate-not-pe", -22);
    pcr4::Event events[BootTpmContextEvents];
    for (unsigned e = 0; e < c->eventCount; ++e) {
        events[e].type = c->events[e].type;
        events[e].reserved = 0;
        for (unsigned i = 0; i < 32; ++i) events[e].sha256[i] = c->events[e].sha256[i];
    }
    uint8_t predicted[32];
    const auto prediction = pcr4::Predict(events, c->eventCount, c->pcr4, currentHash, candidateHash, predicted);
    if (prediction == pcr4::Prediction::Unchanged) return refuse("candidate-is-current", 0);
    if (prediction != pcr4::Prediction::Ok) return refuse(pcr4::PredictionName(prediction), -22);
    uint8_t policy[tpm2::DigestBytes];
    ContextPolicy(*c, predicted, policy);
    char predictedHex[65];
    HexText(predictedHex, predicted, 32);

    TpmSealArm();
    tpm2::Srk srk;
    auto r = g_client.OpenSrk(srk);
    if (!r.Ok()) {
        TpmSealDisarm();
        LogResult("pre-seal srk", r);
        return refuse("tpm-srk", -5);
    }
    for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
        const uint8_t* s = brkvol_slot(v->header, i);
        if (TpmOnlySlot(v->header, i) && brook_crypt_equal(s + BRKVOL_S_TPM_BIND, srk.binding, 16) &&
            brook_crypt_equal(s + BRKVOL_S_TPM_POLICY, policy, sizeof policy)) {
            g_client.FlushContext(srk.handle);
            TpmSealDisarm();
            g_presealSlot = int(i);
            SetLog(log, sizeof log, "ok already-sealed pcr4=", predictedHex);
            KPrintf("cryptvol: tpm pre-seal slot %u already matches pcr4 %s\n", i, predictedHex);
            return 0;
        }
    }
    const int free = brkvol_free_slot(v->header);
    auto* e = free < 0 ? nullptr : static_cast<tpm2::Enrolment*>(PageAlloc(sizeof(tpm2::Enrolment)));
    if (e) {
        uint8_t values[3][tpm2::DigestBytes];
        for (unsigned i = 0; i < 32; ++i) {
            values[0][i] = predicted[i];
            values[1][i] = c->pcr7[i];
            values[2][i] = c->pcr12[i];
        }
        r = tpm2::EnrollSecret(g_client, srk, tpm2::DefaultPcrMask, values, TpmRandom, nullptr, *e);
    }
    const auto flushed = g_client.FlushContext(srk.handle);
    TpmSealDisarm();
    if (free < 0) return refuse("no-free-slot", -28);
    if (!e) return refuse("memory", -12);
    if (!r.Ok() || !flushed.Ok()) {
        LogResult("pre-seal", r.Ok() ? flushed : r);
        PageFree(e, sizeof(tpm2::Enrolment));
        return refuse("tpm-seal", -5);
    }
    brkvol_slot_spec spec{};
    spec.factors = BRKVOL_F_TPM;
    spec.label = "tpm-next";
    tpm2::FillSlotSpec(srk, *e, spec);
    RngState rng;
    brkvol_factors mem{};
    FillMemory(mem);
    int result = brkvol_build_slot(v->header, unsigned(free), v->vmk, &spec, KernelRng, &rng, &mem);
    PageFree(e, sizeof(tpm2::Enrolment));
    if (result == BRKVOL_OK && rng.failed) result = BRKVOL_E_RESOURCE;
    if (result == BRKVOL_OK) result = CommitHeader(*v);
    if (result != BRKVOL_OK) return refuse(brkvol_error_name(result), -5);
    g_presealSlot = free;
    char slotText[] = "ok slot=0 pcr4=";
    slotText[8] = char('0' + free);
    SetLog(log, sizeof log, slotText, predictedHex);
    KPrintf("cryptvol: tpm pre-seal sealed slot %d for the staged loader (pcr4 %s, seqno %lu)\n", free,
            predictedHex, static_cast<unsigned long>(v->header->seqno));
    return 0;
}

const char* CryptVolPresealStatus() { return g_resealLog.preseal; }
#endif

static void MountBootVolumeKey(unsigned index, const BootVolumeKeyIdentity& identity, uint8_t* nextDrive) {
    auto& inbox = KernelBootVolumeKey();
    auto& v = g_volumes[index];
    const auto bytes = identity.sectors * 512;
    if ((v.header->flags & BRKVOL_FLAG_REENCRYPT) || v.header->data_offset > bytes ||
        v.header->data_bytes > bytes - v.header->data_offset || !inbox.Take(identity, v.vmk) ||
        !brkvol_mac_ok(v.header, v.vmk)) {
        inbox.Discard();
        brook_crypt_wipe(v.vmk, sizeof v.vmk);
        KPrintf("cryptvol: boot volume header rejected\n");
        return;
    }

    // Writable only when usb_system admitted the extent with its own lease and
    // driver window (UsbSystemAdmitBrkvolTarget); otherwise read-only.
    v.readOnly = !v.partition->ops->ioctl || v.partition->ops->ioctl(v.partition, DEVICE_IOCTL_READ_ONLY, nullptr) != 0;
    v.unlocked = true;
    const bool mounted = Activate(v, index, nextDrive);
#if defined(BROOK_TPM_SEAL)
    // Keep the VMK only where the loader's TPM context allows a later
    // pre-seal or prune of this volume's header.
    if (mounted && !v.readOnly && KernelBootTpmContext() && g_bootVolume < 0) {
        g_bootVolume = int(index);
        PruneTpmSlots();
    } else {
        brook_crypt_wipe(v.vmk, sizeof v.vmk);
    }
#else
    brook_crypt_wipe(v.vmk, sizeof v.vmk);
#endif
    if (!mounted) {
        v.unlocked = false;
        if (DeviceIsRegistered(&v.crypt.device)) DeviceUnregister(&v.crypt.device);
        PageFree(v.bounce, uint64_t(v.bounceUnits) * Unit);
        v.bounce = nullptr;
        v.bounceUnits = 0;
        if (v.edge.plain) {
            brook_crypt_wipe(v.edge.plain, CryptVolEdgeCache::Slots * Unit);
            PageFree(v.edge.plain, CryptVolEdgeCache::Slots * Unit);
        }
        v.edge = {};
        brook_crypt_wipe(&v.xts, sizeof v.xts);
        brook_crypt_wipe(&v.aesni, sizeof v.aesni);
        v.useAesni = false;
    }
}

void CryptVolMountUsbBacking(Device* view, const BootVolumeKeyIdentity& scope, uint8_t* nextDrive) {
    ReadFlags();
    auto& inbox = KernelBootVolumeKey();
    if (!g_volumeFlag || !view || !nextDrive || !inbox.MatchesPartition(scope)) return;
    const unsigned index = g_volumeCount;
    if (!CryptVolClaimPartition(view) || g_volumeCount == index) {
        KPrintf("cryptvol: admitted USB extent does not contain a readable BRKVOL header\n");
        return;
    }
    auto identity = scope;
    __builtin_memcpy(identity.volumeUuid, g_volumes[index].header->uuid, sizeof identity.volumeUuid);
    MountBootVolumeKey(index, identity, nextDrive);
}

void CryptVolFinishBoot() {
    auto& inbox = KernelBootVolumeKey();
    if (!inbox.Pending()) return;
    ReadFlags();
    if (!g_volumeFlag) {
        inbox.Discard();
        return;
    }

    unsigned match = MaxVolumes;
    BootVolumeKeyIdentity identity{};
    for (unsigned i = 0; i < g_volumeCount; ++i) {
        const auto& v = g_volumes[i];
        BootVolumeKeyIdentity candidate{};
        if (!v.header || !PartitionVerifiedVolumeIdentity(v.partition, candidate)) continue;
        __builtin_memcpy(candidate.volumeUuid, v.header->uuid, sizeof candidate.volumeUuid);
        if (!inbox.Matches(candidate)) continue;
        if (match != MaxVolumes) {
            inbox.Discard();
            KPrintf("cryptvol: boot volume identity is ambiguous\n");
            return;
        }
        match = i;
        identity = candidate;
    }
    if (match == MaxVolumes) {
        inbox.Discard();
        KPrintf("cryptvol: no verified partition for the boot key\n");
        return;
    }

    MountBootVolumeKey(match, identity, nullptr);
}

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
void CryptVolBootDisposableTest() {
    if (KernelBootVolumeKey().Managed()) return;
    ReadFlags();
    if (g_sealFlag && TpmDiscoveredTransport() != TpmTransport::None) {
        TpmSealArm();
        uint8_t event[96];
        const auto measured = g_client.PcrEvent(event, AuthorityEvent(event));
        brook_crypt_wipe(event, sizeof(event));
        if (!measured.Ok()) {
            LogResult("PCR 12 authority", measured);
        } else {
            const auto read = g_client.PcrRead(tpm2::DefaultPcrMask, g_snapshot);
            g_snapshotValid = read.Ok();
            if (!read.Ok()) LogResult("PCR read", read);
            tpm2::Srk srk;
            const auto opened = g_client.OpenSrk(srk);
            if (opened.Ok()) {
                for (unsigned i = 0; i < 16; ++i) g_binding[i] = srk.binding[i];
                g_client.FlushContext(srk.handle);
                g_tpmReady = true;
                KPrintf("cryptvol: tpm binding %02x%02x%02x%02x pcr12 %02x%02x%02x%02x\n", g_binding[0],
                        g_binding[1], g_binding[2], g_binding[3], g_snapshot[2][0], g_snapshot[2][1],
                        g_snapshot[2][2], g_snapshot[2][3]);
            } else {
                LogResult("srk", opened);
            }
        }
    }
    if (g_volumeFlag) {
        for (unsigned n = 0; n < g_volumeCount; ++n) {
            if (!g_volumes[n].header) continue;
            // A test PIN file means "prove TPM+PIN": try it before TPM-only.
            uint8_t secret[128];
            if (g_tpmReady) {
                if (const size_t pin = ReadSecretFile("/etc/cryptvol-test-pin", secret, sizeof(secret)))
                    TpmUnlock(n, secret, pin);
            }
            if (g_tpmReady && !g_volumes[n].unlocked) TpmUnlock(n, nullptr, 0); // TPM-only: the dev default
            if (!g_volumes[n].unlocked) {
                if (const size_t pass = ReadSecretFile("/etc/cryptvol-test-passphrase", secret, sizeof(secret))) {
                    brkvol_factors f{};
                    f.passphrase = secret;
                    f.passphrase_len = pass;
                    TryUnlock(n, f, "passphrase");
                }
            }
            brook_crypt_wipe(secret, sizeof(secret));
            if (!g_volumes[n].unlocked)
                KPrintf("cryptvol: volume %u stays locked (unlock with the passphrase or recovery key)\n", n);
        }
    }
    // Nothing later in this boot can satisfy a PCR 12 policy again.
    Cap();
}

#endif

#if defined(BROOK_CRYPTVOL_QEMU_TEST)
uint32_t g_iotestMiB;
bool g_iotestReboot, g_iotestPanic;
void IoTestThread(void*) {
    const uint32_t mib = g_iotestMiB;
    // A volume under its boot check mounts later: wait for it (10 min cap).
    for (unsigned waited = 0; g_volumes[0].checkPending && waited < 6000; ++waited) SchedulerSleepMs(100);
    if (g_iotestPanic) {
        // Crash fixture: allocate and write without any sync, then panic
        // before the 16 MiB / 5 s cadence persists the bitmaps.
        auto* chunk = static_cast<uint8_t*>(PageAlloc(1u << 20));
        Vnode* crash = chunk ? VfsOpen("/mnt/crypt/crash.bin", VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC) : nullptr;
        uint64_t at = 0;
        for (uint32_t m = 0; crash && m < mib; ++m) {
            for (uint32_t i = 0; i < (1u << 20); ++i) chunk[i] = uint8_t(i ^ m);
            if (VfsWrite(crash, chunk, 1u << 20, &at) != int(1u << 20)) break;
        }
        Ext2SyncProbe probe{};
        (void)Ext2GetSyncProbe(g_volumes[0].pdrv, probe);
        KPrintf("cryptvol: crash fixture wrote %lu bytes, %u allocations pending; panicking\n",
                static_cast<unsigned long>(at), probe.pendingOps);
        KernelPanic("cryptvol crash fixture\n");
    }
    auto* buffer = static_cast<uint8_t*>(PageAlloc(1u << 20));
    auto pattern = [](uint64_t at) { return uint8_t((at * 7) ^ (at >> 12) ^ (at >> 20)); };
    int result = buffer ? 0 : -12;
    Vnode* file = result ? nullptr : VfsOpen("/mnt/crypt/iotest.bin", VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (!file && !result) result = -2;
    uint64_t offset = 0;
    const auto began = CipherClockNs();
    for (uint32_t m = 0; !result && m < mib; ++m) {
        for (uint32_t i = 0; i < (1u << 20); ++i) buffer[i] = pattern(offset + i);
        if (VfsWrite(file, buffer, 1u << 20, &offset) != int(1u << 20)) result = -5;
    }
    if (!result) result = VfsSync(file);
    const auto wrote = CipherClockNs();
    if (file) VfsClose(file);
    file = result ? nullptr : VfsOpen("/mnt/crypt/iotest.bin", VFS_O_READ);
    offset = 0;
    for (uint32_t m = 0; file && !result && m < mib; ++m) {
        const uint64_t base = offset;
        if (VfsRead(file, buffer, 1u << 20, &offset) != int(1u << 20)) { result = -5; break; }
        for (uint32_t i = 0; i < (1u << 20); ++i)
            if (buffer[i] != pattern(base + i)) { result = -74; break; }
    }
    if (file) VfsClose(file);
    if (buffer) PageFree(buffer, 1u << 20);
    const auto& p = g_parallel.stats;
    KPrintf("cryptvol: iotest %u MiB result=%d writeMs=%lu spans=%lu helperUnits=%lu claimedUnits=%lu\n", mib,
            result, static_cast<unsigned long>((wrote - began) / 1000000), static_cast<unsigned long>(p.spans),
            static_cast<unsigned long>(p.helperUnits), static_cast<unsigned long>(p.claimedUnits));
    if (g_iotestReboot) ShutdownDesktopRequest(true, ShutdownOrigin::Console);
    for (;;) SchedulerSleepMs(1000);
}
#endif

int CryptVolCommand(int argc, const char* const* argv) {
    if (argc < 2 || StrEq(argv[1], "status")) {
        Status();
        return 0;
    }
#if defined(BROOK_CRYPTVOL_QEMU_TEST)
    if (KernelBootVolumeKey().Managed()) return -1;
    const unsigned index = 0;
    if (index >= g_volumeCount || !g_volumes[index].header) {
        KPrintf("cryptvol: no volume\n");
        return -1;
    }
    // iotest <MiB> [reboot]: on a kernel thread (process context, so the XTS
    // helpers take part), write a patterned file in 1 MiB VFS writes, fsync
    // it and read it back (13 Dec); then optionally reboot. The harness
    // checks the decrypted image on the host.
    if (StrEq(argv[1], "iotest") && argc >= 3) {
        uint32_t mib = 0;
        for (const char* p = argv[2]; *p >= '0' && *p <= '9'; ++p) mib = mib * 10 + uint32_t(*p - '0');
        if (!mib || mib > 64) return -1;
        g_iotestMiB = mib;
        g_iotestReboot = argc >= 4 && StrEq(argv[3], "reboot");
        g_iotestPanic = argc >= 4 && StrEq(argv[3], "panic");
        Process* thread = KernelThreadCreate("cryptvol-iotest", IoTestThread, nullptr);
        if (!thread) return -1;
        SchedulerAddProcess(thread);
        return 0;
    }
    if (StrEq(argv[1], "enroll")) {
        // Ian, 11 Dec: TPM-only is the default enrolment on dev/test machines.
        const bool withPin = argc >= 3 && StrEq(argv[2], "tpm-pin");
        if (argc >= 3 && !withPin && !StrEq(argv[2], "tpm-only")) return -1;
        uint8_t pin[128];
        size_t pinBytes = 0;
        if (withPin) {
            pinBytes = argc >= 4 ? ReadSecretFile(argv[3], pin, sizeof(pin)) : 0;
            if (!pinBytes) {
                KPrintf("cryptvol: PIN prompt not implemented yet (QEMU test kernels: enroll tpm-pin FILE)\n");
                return -1;
            }
        }
        const int r = Enroll(index, withPin, pin, pinBytes);
        brook_crypt_wipe(pin, sizeof(pin));
        if (r) KPrintf("cryptvol: enroll failed: %s\n", brkvol_error_name(r));
        return r ? -1 : 0;
    }
    if (StrEq(argv[1], "unlock") && argc >= 3) {
        // Passphrase / recovery after boot. The interactive prompt is a later
        // step; QEMU test kernels read the secret from a file.
        if (argc >= 4) {
            uint8_t text[128], recovery[32];
            const size_t n = ReadSecretFile(argv[3], text, sizeof(text));
            brkvol_factors f{};
            int r = BRKVOL_E_ARG;
            if (n && StrEq(argv[2], "passphrase")) {
                f.passphrase = text;
                f.passphrase_len = n;
                r = TryUnlock(index, f, "passphrase");
            } else if (n && StrEq(argv[2], "recovery")) {
                r = brkvol_recovery_decode(reinterpret_cast<const char*>(text), n, recovery);
                if (r == BRKVOL_OK) {
                    f.recovery = recovery;
                    r = TryUnlock(index, f, "recovery");
                }
            }
            brook_crypt_wipe(text, sizeof(text));
            brook_crypt_wipe(recovery, sizeof(recovery));
            return r ? -1 : 0;
        }
        KPrintf("cryptvol: passphrase prompt not implemented yet\n");
        return -1;
    }
    if (StrEq(argv[1], "cap")) {
        Cap();
        return 0;
    }
#else
    KPrintf("cryptvol: unlock and enrolment are handled by the boot loader\n");
#endif
    return -1;
}

bool CryptVolWithdrawDesktopViews() {
    bool all = true;
    for (unsigned n = 0; n < g_volumeCount; ++n) all = CryptVolWithdrawDesktopView(g_volumes[n].desktopView) && all;
    return all;
}

uint32_t CryptVolStatsText(char* out, uint32_t capacity) {
    if (!out || !capacity) return 0;
    uint32_t used = 0;
    auto put = [&](const char* text) {
        while (*text && used + 1 < capacity) out[used++] = *text++;
    };
    auto num = [&](uint64_t value) {
        char digits[24];
        int n = 0;
        do { digits[n++] = char('0' + value % 10); value /= 10; } while (value);
        while (n && used + 1 < capacity) out[used++] = digits[--n];
    };
    put("batch ");
    put(g_batchFlag ? "on" : "off");
    put(" stream-io ");
    put(g_streamFlag ? "on" : "off");
    put(" aesni ");
    put(g_aesniFlag ? "on" : "off");
    put(" parallel ");
    put(g_parallelFlag ? "on" : "off");
    put("\nhelpers spans helperUnits claimedUnits inlineUnits\n");
    {
        const auto p = g_parallel.stats;
        const uint64_t values[] = {g_parallel.helpers, p.spans, p.helperUnits, p.claimedUnits, p.inlineUnits};
        for (unsigned i = 0; i < 5; ++i) {
            if (i) put(" ");
            num(values[i]);
        }
    }
    put("\nvol check exit checkMs mountedReadOnly\n");
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        const auto& v = g_volumes[n];
        if (!v.unlocked) continue;
        num(n);
        put(" ");
        put(v.checkState);
        put(" ");
        if (v.checkExit < 0) put("-"); else num(uint64_t(v.checkExit));
        put(" ");
        num(v.checkMs);
        put(v.mountedReadOnly ? " 1\n" : " 0\n");
    }
    put("vol dev reads writes readBytes writeBytes lowerReads lowerReadUnits lowerWrites lowerWriteUnits "
        "rmwUnits edgeHits errors stagingUnits avgLowerReadKiB avgLowerWriteKiB encryptMs decryptMs "
        "cleanTracked foundUnclean cleanError\n");
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        const auto& v = g_volumes[n];
        if (!v.unlocked) continue;
        const auto s = v.stats; // racy snapshot of plain counters is fine here
        num(n);
        put(" ");
        put(v.crypt.name);
        const uint64_t values[] = {s.reads, s.writes, s.readBytes, s.writeBytes, s.lowerReads, s.lowerReadUnits,
                                   s.lowerWrites, s.lowerWriteUnits, s.rmwUnits, v.edge.hits, s.errors, v.bounceUnits,
                                   s.lowerReads ? s.lowerReadUnits * 4 / s.lowerReads : 0,
                                   s.lowerWrites ? s.lowerWriteUnits * 4 / s.lowerWrites : 0,
                                   v.encryptNs / 1000000, v.decryptNs / 1000000, v.cleanTracked ? 1u : 0u,
                                   v.foundUnclean ? 1u : 0u, uint64_t(int64_t(-v.cleanError))};
        for (auto value : values) {
            put(" ");
            num(value);
        }
        put("\n");
    }
#if defined(BROOK_TPM_SEAL)
    if (const auto* c = KernelBootTpmContext()) {
        put("tpm context flags ");
        num(c->flags);
        put(" events ");
        num(c->eventCount);
        put(" unlock-slot ");
        if (c->unlockSlot < 0) put("-"); else num(uint64_t(c->unlockSlot));
        put("\n");
    } else {
        put("tpm context none\n");
    }
    if (g_bootVolume >= 0 && g_volumes[g_bootVolume].header) {
        const auto* h = g_volumes[g_bootVolume].header;
        put("tpm slots");
        for (unsigned i = 0; i < BRKVOL_SLOT_COUNT; ++i) {
            if (!brkvol_slot_active(h, i)) continue;
            const uint8_t* s = brkvol_slot(h, i);
            put(" ");
            num(i);
            put(":");
            const uint16_t f = brkvol_slot_factors(h, i);
            put(f == BRKVOL_F_TPM ? "tpm" : f == BRKVOL_F_RECOVERY ? "recovery" : f == BRKVOL_F_PASSPHRASE ? "pass" : "other");
            put(":");
            char label[33]{};
            for (unsigned k = 0; k < 32; ++k) label[k] = char(s[BRKVOL_S_LABEL + k]);
            put(label);
            if (f == BRKVOL_F_TPM) {
                char policy[9];
                HexText(policy, s + BRKVOL_S_TPM_POLICY, 4);
                put(":");
                put(policy);
            }
        }
        put("\n");
    }
    put("tpm pre-seal ");
    put(g_resealLog.preseal);
    put("\ntpm prune ");
    put(g_resealLog.prune);
    put("\n");
#endif
    out[used] = 0;
    return used;
}

void CryptVolStartWorkers() {
    StartParallelHelpers();
    g_workersStarted = true;
    for (unsigned n = 0; n < g_volumeCount; ++n)
        if (g_volumes[n].checkPending) StartCheck(n);
}

int CryptVolFinalSync(int syncError) {
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        auto& v = g_volumes[n];
        if (!v.mounted || !v.cleanTracked) continue;
        // A failed VFS sync leaves the volume marked not clean for a check.
        const int error = syncError ? syncError : v.cleanSession.Finish(CleanIo(v), DeviceFinalSyncOwner());
        if (error) v.cleanError = error;
        KPrintf("cryptvol: volume %u final sync clean=%u (%d)\n", n, error ? 0u : 1u, error);
    }
    return 0; // the volume's own state records the outcome; never fails the shutdown
}

void CryptVolWipeKeys() {
    KernelBootVolumeKey().Discard();
    for (unsigned n = 0; n < g_volumeCount; ++n) {
        auto& v = g_volumes[n];
        brook_crypt_wipe(v.vmk, sizeof(v.vmk));
        // The XTS schedule stays: mounted ext2 may still flush. Power-off follows.
    }
}

} // namespace brook
#endif
