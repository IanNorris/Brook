// fatfs_glue.cpp — bridges FatFS's diskio interface to our Device registry.
//
// FatFS uses a "physical drive number" (pdrv) to identify storage.
// We map each pdrv slot to a registered block Device*.
// Call FatFsMount(pdrv, device) before mounting any FatFS volume on that drive.
//
// Compiled as C++ but exposes the C functions FatFS expects.

#include "fatfs_glue.h"
#include "ramdisk.h"
#include "kprintf.h"
#include "rtc.h"
#include "device.h"
#include "device_storage_policy.h"
#include "process.h"
#include "serial.h"
#include "spinlock.h"

// FatFS headers (C)
extern "C" {
#include "ff.h"
#include "diskio.h"
}

namespace brook {

__attribute__((weak)) Process* ProcessCurrent();
__attribute__((weak)) const char* FatFsCurrentWritePath();

static constexpr uint8_t FATFS_MAX_DRIVES = FF_VOLUMES;
static Device* g_fatfsDrives[FATFS_MAX_DRIVES] = {};
static bool g_driveReadOnly[FATFS_MAX_DRIVES] = {};
static bool g_driveMounted[FATFS_MAX_DRIVES] = {};
static bool g_driveExclusive[FATFS_MAX_DRIVES] = {};
static bool g_driveBootUpdate[FATFS_MAX_DRIVES] = {};
static uint64_t g_driveBootOwner[FATFS_MAX_DRIVES] = {};
static IrqSpinLock g_driveLock;
static bool g_drivePrivateBootWriter[FATFS_MAX_DRIVES] = {};
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
static uint64_t g_driveGenericEspWriter[FATFS_MAX_DRIVES]{};
#if defined(BROOK_GENERIC_INSTALL)
static bool g_driveGenericEspReader[FATFS_MAX_DRIVES]{};
static bool GenericEspReaderLocked(uint8_t pdrv) { return g_driveGenericEspReader[pdrv]; }
#else
static bool GenericEspReaderLocked(uint8_t) { return false; }
#endif
static uint64_t GenericEspWriter(uint8_t pdrv)
{
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    const auto writer = g_driveGenericEspWriter[pdrv];
    IrqSpinLockRelease(&g_driveLock, flags);
    return writer;
}
// A generic ESP writer or reader holds this binding (g_driveLock held).
static bool GenericEspHeldLocked(uint8_t pdrv)
{
    return g_driveGenericEspWriter[pdrv] || GenericEspReaderLocked(pdrv);
}
#else
static bool GenericEspHeldLocked(uint8_t) { return false; }
#endif

// FatFS ignores some secondary-FAT/FSInfo write results. Report any such
// failure at every checked sync until drive rebind: successful later I/O
// cannot establish that the lost metadata was repaired. FLUSH-only failures
// do not set this latch and remain retryable.
static uint32_t g_fatfsWriteErrors[FATFS_MAX_DRIVES] = {};
static bool KernelPtrLooksCanonical(const void* ptr)
{
#ifdef BROOK_HOST_TEST
    return ptr != nullptr;
#else
    uint64_t v = reinterpret_cast<uint64_t>(ptr);
    return v != 0 && (v >> 47) == 0x1FFFFULL;
#endif
}

static bool FatFsDeviceReady(uint8_t pdrv, Device** out)
{
    if (out) *out = nullptr;
    if (pdrv >= FATFS_MAX_DRIVES) return false;

    Device* dev = g_fatfsDrives[pdrv];
    bool registered = DeviceIsRegistered(dev);
    const BlockDeviceOps* ops = (registered && KernelPtrLooksCanonical(dev->ops))
        ? reinterpret_cast<const BlockDeviceOps*>(dev->ops)
        : nullptr;
    if (!registered || dev->type != DeviceType::Block || !ops ||
        !ops->read || !ops->write || !ops->block_count || !ops->block_size)
    {
        static volatile uint32_t warnCount = 0;
        uint32_t n = __atomic_fetch_add(&warnCount, 1, __ATOMIC_RELAXED);
        if (n == 0)
        {
            extern uint32_t DeviceCountRaw();
            extern bool DeviceRegistryCorrupted();
            extern void DeviceDumpRegistry();
            bool corrupt = DeviceRegistryCorrupted();
            uint32_t cnt = DeviceCountRaw();
            SerialPrintf("FatFS: drive %u FIRST FAILURE dev=%p registered=%u ops=%p devCount=%u corrupt=%u\n",
                         pdrv, dev, registered ? 1u : 0u,
                         (registered && dev) ? dev->ops : nullptr,
                         cnt, corrupt ? 1u : 0u);
            DeviceDumpRegistry();
        }
        return false;
    }

    if (out) *out = dev;
    return true;
}

Device* FatFsBoundDevice(uint8_t pdrv)
{
    if(pdrv>=FATFS_MAX_DRIVES)return nullptr;
    const auto flags=IrqSpinLockAcquire(&g_driveLock);
    Device* result=g_fatfsDrives[pdrv];
    IrqSpinLockRelease(&g_driveLock,flags);
    return result;
}

static bool BindDrive(uint8_t pdrv, Device* dev, bool exclusive, bool bootReadOnly=false)
{
    bool registered = DeviceIsRegistered(dev);
    const BlockDeviceOps* ops = (registered && KernelPtrLooksCanonical(dev->ops))
        ? reinterpret_cast<const BlockDeviceOps*>(dev->ops)
        : nullptr;
    if (pdrv >= FATFS_MAX_DRIVES || !registered ||
        dev->type != DeviceType::Block || !ops || !ops->read ||
        !ops->write || !ops->block_count || !ops->block_size)
    {
        SerialPrintf("FatFS: refusing invalid drive %u dev=%p\n", pdrv, dev);
        return false;
    }
    const int roResult=dev->ops->ioctl ? dev->ops->ioctl(dev,DEVICE_IOCTL_READ_ONLY,nullptr) : -95;
    if(exclusive && roResult!=0 && roResult!=1)return false;
    const bool readOnly=bootReadOnly || roResult==1;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
    if (g_driveGenericEspWriter[pdrv]) {
        IrqSpinLockRelease(&g_driveLock, flags);
        return false;
    }
#endif
    if (g_fatfsDrives[pdrv] == dev && !exclusive && !g_driveExclusive[pdrv]) {
        const bool compatible=readOnly==g_driveReadOnly[pdrv];
        IrqSpinLockRelease(&g_driveLock, flags);
        return compatible; // Never erase a live drive's error latch or policy.
    }
    if (g_driveMounted[pdrv] || g_driveExclusive[pdrv] ||
        (exclusive && g_fatfsDrives[pdrv])) {
        IrqSpinLockRelease(&g_driveLock, flags);
        return false;
    }
    for(uint8_t i=0;i<FATFS_MAX_DRIVES;++i) {
        if(g_fatfsDrives[i]==dev && (exclusive || g_driveExclusive[i] || g_drivePrivateBootWriter[i] ||
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
                                   g_driveGenericEspWriter[i] ||
#endif
                                   g_driveReadOnly[i]!=readOnly)) {
            IrqSpinLockRelease(&g_driveLock,flags);return false;
        }
    }
    g_fatfsDrives[pdrv] = dev;
    g_driveReadOnly[pdrv] = readOnly;
    g_driveExclusive[pdrv] = exclusive;
    g_driveBootUpdate[pdrv] = false;
    g_driveBootOwner[pdrv] = 0;
    __atomic_store_n(&g_fatfsWriteErrors[pdrv], 0, __ATOMIC_RELAXED);
    IrqSpinLockRelease(&g_driveLock, flags);
    SerialPrintf("FatFS: drive %u → '%s'\n", pdrv, dev->name);
    return true;
}
bool FatFsBindDrive(uint8_t pdrv, Device* dev) {return BindDrive(pdrv,dev,false);}
bool FatFsSetBootStickWritable(uint8_t pdrv,Device* dev,bool writable,uint64_t ownerIncarnation)
{
    if (pdrv >= FATFS_MAX_DRIVES || !dev) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    const bool ok = g_fatfsDrives[pdrv] == dev && !g_driveMounted[pdrv] && !g_driveExclusive[pdrv];
    if (ok) {
        g_driveReadOnly[pdrv] = !writable;
        g_driveBootUpdate[pdrv] = writable;
        g_driveBootOwner[pdrv] = writable?ownerIncarnation:0;
        __atomic_store_n(&g_fatfsWriteErrors[pdrv], 0, __ATOMIC_RELAXED);
    }
    IrqSpinLockRelease(&g_driveLock, flags);
    return ok;
}
bool FatFsBootStickHasOwner(uint8_t pdrv)
{
    if(pdrv>=FATFS_MAX_DRIVES)return false;
    const auto flags=IrqSpinLockAcquire(&g_driveLock);
    const bool owned=g_driveBootOwner[pdrv]!=0;
    IrqSpinLockRelease(&g_driveLock,flags);
    return owned;
}

bool FatFsAcquirePrivateBootWriter(uint8_t pdrv, Device* dev) {
    if (pdrv >= FATFS_MAX_DRIVES || !dev) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    bool valid = g_fatfsDrives[pdrv] == dev && g_driveReadOnly[pdrv] &&
        !g_driveMounted[pdrv] && !g_driveExclusive[pdrv];
    for (uint8_t i = 0; i < FATFS_MAX_DRIVES && valid; ++i)
        if (i != pdrv && g_fatfsDrives[i] == dev) valid = false;
    if (valid) {
        g_driveMounted[pdrv] = true;
        g_driveReadOnly[pdrv] = false;
        g_drivePrivateBootWriter[pdrv] = true;
        __atomic_store_n(&g_fatfsWriteErrors[pdrv], 0, __ATOMIC_RELAXED);
    }
    IrqSpinLockRelease(&g_driveLock, flags);
    return valid;
}

void FatFsReleasePrivateBootWriter(uint8_t pdrv) {
    if (pdrv >= FATFS_MAX_DRIVES) return;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    if (g_drivePrivateBootWriter[pdrv]) {
        g_driveReadOnly[pdrv] = true;
        g_driveMounted[pdrv] = false;
        g_drivePrivateBootWriter[pdrv] = false;
    }
    IrqSpinLockRelease(&g_driveLock, flags);
}

#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
bool FatFsAcquireGenericEspWriter(uint8_t pdrv, Device* esp, uint64_t writer)
{
    if (pdrv >= FATFS_MAX_DRIVES || !DeviceOwnsGenericEspWriter(esp, writer)) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    bool available = !g_fatfsDrives[pdrv] && !g_driveMounted[pdrv] && !g_driveExclusive[pdrv];
    for (uint8_t i = 0; i < FATFS_MAX_DRIVES && available; ++i)
        if (g_fatfsDrives[i] == esp || g_driveGenericEspWriter[i]) available = false;
    if (available) {
        g_fatfsDrives[pdrv] = esp;
        g_driveReadOnly[pdrv] = false;
        g_driveMounted[pdrv] = true;
        g_driveGenericEspWriter[pdrv] = writer;
        __atomic_store_n(&g_fatfsWriteErrors[pdrv], 0, __ATOMIC_RELAXED);
    }
    IrqSpinLockRelease(&g_driveLock, flags);
    return available;
}

void FatFsReleaseGenericEspWriter(uint8_t pdrv, uint64_t writer)
{
    if (pdrv >= FATFS_MAX_DRIVES || !DeviceOwnsGenericEspWriter(FatFsBoundDevice(pdrv), writer)) return;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    if (g_driveGenericEspWriter[pdrv] == writer) {
        g_driveGenericEspWriter[pdrv] = 0;
        g_fatfsDrives[pdrv] = nullptr;
        g_driveReadOnly[pdrv] = true;
        g_driveMounted[pdrv] = false;
    }
    IrqSpinLockRelease(&g_driveLock, flags);
}
#endif

#if defined(BROOK_GENERIC_INSTALL)
bool FatFsAcquireGenericEspReader(uint8_t pdrv, Device* esp)
{
    if (pdrv >= FATFS_MAX_DRIVES || !esp) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    bool available = !g_fatfsDrives[pdrv] && !g_driveMounted[pdrv] && !g_driveExclusive[pdrv];
    for (uint8_t i = 0; i < FATFS_MAX_DRIVES && available; ++i)
        if (g_fatfsDrives[i] == esp || g_driveGenericEspWriter[i]) available = false;
    if (available) {
        g_fatfsDrives[pdrv] = esp;
        g_driveReadOnly[pdrv] = true;
        g_driveMounted[pdrv] = true;
        g_driveGenericEspReader[pdrv] = true;
        __atomic_store_n(&g_fatfsWriteErrors[pdrv], 0, __ATOMIC_RELAXED);
    }
    IrqSpinLockRelease(&g_driveLock, flags);
    return available;
}

void FatFsReleaseGenericEspReader(uint8_t pdrv, Device* esp)
{
    if (pdrv >= FATFS_MAX_DRIVES || !esp) return;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    if (g_driveGenericEspReader[pdrv] && g_fatfsDrives[pdrv] == esp) {
        g_driveGenericEspReader[pdrv] = false;
        g_fatfsDrives[pdrv] = nullptr;
        g_driveMounted[pdrv] = false;
    }
    IrqSpinLockRelease(&g_driveLock, flags);
}
#endif

bool FatFsBindBootReadOnlyDrive(uint8_t pdrv, Device* dev) {return BindDrive(pdrv,dev,false,true);}
bool FatFsBindExclusiveDrive(uint8_t pdrv, Device* dev) {return BindDrive(pdrv,dev,true);}
void FatFsReleaseIdleBinding(Device* dev)
{
    if (!dev) return;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    for (uint8_t i = 1; i < FATFS_MAX_DRIVES; ++i) {
        if (g_fatfsDrives[i] != dev || g_driveMounted[i] || g_driveExclusive[i] || g_drivePrivateBootWriter[i] ||
            g_driveBootUpdate[i] || g_driveBootOwner[i] || GenericEspHeldLocked(i)) continue;
        g_fatfsDrives[i] = nullptr;
        g_driveReadOnly[i] = false;
    }
    IrqSpinLockRelease(&g_driveLock, flags);
}

bool FatFsAcquireDrive(uint8_t pdrv, bool* readOnly, bool* bootUpdate)
{
    if (pdrv >= FATFS_MAX_DRIVES || !readOnly) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    const bool valid = g_fatfsDrives[pdrv] && !g_driveMounted[pdrv] && !g_driveExclusive[pdrv];
    if (valid) {
        g_driveMounted[pdrv] = true;
        *readOnly = g_driveReadOnly[pdrv];
        if (bootUpdate) *bootUpdate = g_driveBootUpdate[pdrv];
    }
    IrqSpinLockRelease(&g_driveLock, flags);
    return valid;
}
bool FatFsAcquireExclusiveDrive(uint8_t pdrv,Device* expected,bool* readOnly)
{
    if(pdrv>=FATFS_MAX_DRIVES || !expected || !readOnly)return false;
    const auto flags=IrqSpinLockAcquire(&g_driveLock);
    const bool valid=g_driveExclusive[pdrv] && g_fatfsDrives[pdrv]==expected && !g_driveMounted[pdrv];
    if(valid) {g_driveMounted[pdrv]=true;*readOnly=g_driveReadOnly[pdrv];}
    IrqSpinLockRelease(&g_driveLock,flags);return valid;
}
void FatFsReleaseDrive(uint8_t pdrv)
{
    if (pdrv >= FATFS_MAX_DRIVES) return;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    if(!g_driveExclusive[pdrv] && !g_drivePrivateBootWriter[pdrv]
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
       && !g_driveGenericEspWriter[pdrv]
#endif
#if defined(BROOK_GENERIC_INSTALL)
       && !g_driveGenericEspReader[pdrv]
#endif
       ) g_driveMounted[pdrv] = false;
    IrqSpinLockRelease(&g_driveLock, flags);
}
bool FatFsDriveReadOnly(uint8_t pdrv)
{
    if (pdrv >= FATFS_MAX_DRIVES) return false;
    const auto flags = IrqSpinLockAcquire(&g_driveLock);
    bool readOnly = g_driveReadOnly[pdrv];
    IrqSpinLockRelease(&g_driveLock, flags);
    return readOnly;
}

int FatFsFlushDrive(uint8_t pdrv)
{
    Device* dev = nullptr;
    if (!FatFsDeviceReady(pdrv, &dev)) return -19;
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
    const auto writer = GenericEspWriter(pdrv);
    const int error = writer ? DeviceFlushGenericEsp(dev, writer) : DeviceFlush(dev);
#else
    const int error = DeviceFlush(dev);
#endif
    if (error) return error;
    return __atomic_load_n(&g_fatfsWriteErrors[pdrv], __ATOMIC_RELAXED) ? -5 : 0;
}

} // namespace brook

// ---------------------------------------------------------------------------
// FatFS diskio callbacks (must be C linkage)
// ---------------------------------------------------------------------------

extern "C" {

DSTATUS disk_status(BYTE pdrv)
{
    if (!brook::FatFsDeviceReady(pdrv, nullptr))
        return STA_NOINIT | STA_NODISK;
    return brook::FatFsDriveReadOnly(pdrv) ? STA_PROTECT : 0; // present and initialised
}

DSTATUS disk_initialize(BYTE pdrv)
{
    if (!brook::FatFsDeviceReady(pdrv, nullptr))
        return STA_NOINIT;
    return brook::FatFsDriveReadOnly(pdrv) ? STA_PROTECT : 0;
}

DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count)
{
    brook::Device* dev = nullptr;
    if (!brook::FatFsDeviceReady(pdrv, &dev)) return RES_NOTRDY;

    // FF_MIN_SS == FF_MAX_SS == 512, so block size is always 512.
    static constexpr uint32_t SECTOR_SIZE = 512;
    uint64_t offset = static_cast<uint64_t>(sector) * SECTOR_SIZE;
    uint64_t len    = static_cast<uint64_t>(count)  * SECTOR_SIZE;

    int ret = dev->ops->read(dev, offset, buff, len);
    return (ret == static_cast<int>(len)) ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count)
{
    if (brook::FatFsDriveReadOnly(pdrv)) return RES_WRPRT;
    brook::Device* dev = nullptr;
    if (!brook::FatFsDeviceReady(pdrv, &dev)) return RES_NOTRDY;

    static constexpr uint32_t SECTOR_SIZE = 512;
    uint64_t offset = static_cast<uint64_t>(sector) * SECTOR_SIZE;
    uint64_t len    = static_cast<uint64_t>(count)  * SECTOR_SIZE;

#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
    const auto espWriter = brook::GenericEspWriter(pdrv);
    const auto result = espWriter ? brook::DeviceWriteResult{
        brook::DeviceWriteGenericEsp(dev, espWriter, offset, buff, len), brook::DeviceWriteAdmission::Admitted
    } : brook::DeviceWriteWithAdmission(dev, offset, buff, len);
#else
    const auto result = brook::DeviceWriteWithAdmission(dev, offset, buff, len);
#endif
    if (result.count == static_cast<int>(len)) return RES_OK;
    // A refused sector reached no driver, but the same FatFS operation may
    // already have written other metadata sectors. Keep checked sync honest.
    if (!__atomic_exchange_n(&brook::g_fatfsWriteErrors[pdrv], 1, __ATOMIC_RELAXED)) {
        using Admission = brook::DeviceWriteAdmission;
        const char* reason = result.count < 0 ? "device-error" : "short-transfer";
        switch (result.admission) {
            case Admission::NoDevice: reason = "no-device"; break;
            case Admission::ExtentLease: reason = "extent-lease"; break;
            case Admission::ShutdownBarrier: reason = "shutdown-barrier"; break;
            case Admission::Admitted: break;
        }
        const auto* writer = brook::ProcessCurrent ? brook::ProcessCurrent() : nullptr;
        const char* path = brook::FatFsCurrentWritePath ? brook::FatFsCurrentWritePath() : nullptr;
        if (!path || !*path) path = "<fat-metadata>";
        brook::KPrintf("fatfs: first sector write failure pdrv=%u tid=%u pid=%u reason=%s sector=%lu count=%u result=%d path=%s\n",
                           unsigned(pdrv), writer ? unsigned(writer->pid) : 0,
                           writer ? unsigned(writer->tgid) : 0, reason,
                           static_cast<unsigned long>(sector), count, result.count, path);
    }
    return RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buff)
{
    brook::Device* dev = nullptr;
    if (!brook::FatFsDeviceReady(pdrv, &dev)) return RES_NOTRDY;

    switch (cmd)
    {
    case CTRL_SYNC:
        return brook::FatFsFlushDrive(pdrv) == 0 ? RES_OK : RES_ERROR;

    case GET_SECTOR_COUNT:
        {
            uint64_t sectors = brook::DeviceBlockCount(dev);
            *static_cast<LBA_t*>(buff) = static_cast<LBA_t>(sectors);
        }
        return RES_OK;

    case GET_SECTOR_SIZE:
        *static_cast<WORD*>(buff) = static_cast<WORD>(brook::DeviceBlockSize(dev));
        return RES_OK;

    case GET_BLOCK_SIZE:
        *static_cast<DWORD*>(buff) = 1; // erase block = 1 sector
        return RES_OK;

    default:
        return RES_PARERR;
    }
}

} // extern "C"

// get_fattime() — required by FatFS when FF_FS_NORTC == 0.
// Returns current RTC time in packed FAT format.
// Format: bits 31:25=year-1980, 24:21=month, 20:16=day, 15:11=hour, 10:5=min, 4:0=sec/2
extern "C" DWORD get_fattime(void)
{
    uint64_t epoch = brook::RtcNow();
    if (epoch == 0) // RTC not yet initialized
        return ((2026u - 1980u) << 25) | (1u << 21) | (1u << 16);

    uint64_t rem = epoch;
    uint32_t sec = rem % 60; rem /= 60;
    uint32_t min = rem % 60; rem /= 60;
    uint32_t hr  = rem % 24; rem /= 24;
    uint64_t days = rem;
    uint32_t yr = 1970;
    while (true) {
        uint32_t diy = ((yr % 4 == 0 && yr % 100 != 0) || yr % 400 == 0) ? 366 : 365;
        if (days < diy) break;
        days -= diy;
        yr++;
    }
    static const uint16_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    uint32_t mon = 1;
    for (uint32_t m = 0; m < 12; m++) {
        uint32_t dim = mdays[m];
        if (m == 1 && ((yr % 4 == 0 && yr % 100 != 0) || yr % 400 == 0)) dim = 29;
        if (days < dim) { mon = m + 1; break; }
        days -= dim;
    }
    uint32_t day = static_cast<uint32_t>(days) + 1;
    return ((yr - 1980u) << 25) | (mon << 21) | (day << 16) |
           (hr << 11) | (min << 5) | (sec / 2);
}

#if defined(BROOK_EFI_SHUTDOWN_TEST)
#include "string.h"

bool brook::FatFsInjectRamWriteFailureForTest()
{
    auto* device = FatFsBoundDevice(0);
    if (!device || strcmp(device->name, "ramdisk0")) return false;
    BYTE data[512]{};
    // One sector past the RAM disk produces a short transfer without
    // modifying media. Exercise the same sticky path as a real failure.
    return disk_write(0, data, DeviceBlockCount(device), 1) == RES_ERROR &&
           FatFsFlushDrive(0) == -5;
}
#endif
