#include "device.h"
#include "device_storage_policy.h"
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
#include "ahci_readonly.h"
#include "boot_timing_runtime.h"
#include "boot_protocol/boot_protocol.h"
#include "generic_storage_boot.h"
#endif
#include "serial.h"
#include "spinlock.h"
#include "write_admission.h"
#include "block_write_leases.h"
#include "block_read_only_seals.h"
#include "gpt.h"
#include "process.h"
#include "module.h"
#include "storage_io_stats.h"
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
#include "large_data_session.h"
#endif
namespace brook { __attribute__((weak)) Process* ProcessCurrent(); }

namespace brook {

static SpinLock g_writeLock;
static WriteAdmission g_writes;
static BlockWriteLeases g_blockLeases;
// Permanent read-only seals (e.g. a mounted NTFS partition). Never removed.
static BlockReadOnlySeals g_readOnlySeals;
static uintptr_t WriteCaller() {return ProcessCurrent?reinterpret_cast<uintptr_t>(ProcessCurrent()):0;}
// Temporary, thread-bound reservation for a private boot ESP operation. The
// driver window must be closed before relinquishing this reservation.
static BlockWriteLease g_privateBootWrite;

static bool PrivateBootWriteAllows(uintptr_t parent, uintptr_t caller, uint64_t start, uint64_t length) {
    const auto& reservation = g_privateBootWrite;
    if (!reservation.parent || parent != reservation.parent || !length) return true;
    if (start > ~uint64_t{0} - length) return false;
    if (start >= reservation.start + reservation.length || start + length <= reservation.start) return true;
    return caller && caller == reservation.owner && start >= reservation.start && start + length <= reservation.start + reservation.length;
}

// ---- Registry storage ----

static constexpr uint32_t DEVICE_CANARY = 0xDE41CE42;
static uint32_t g_deviceCanaryPre = DEVICE_CANARY;
static Device* g_devices[DEVICE_MAX];
static uint32_t g_deviceCount = 0;
static uint32_t g_deviceCanaryPost = DEVICE_CANARY;
static SpinLock g_deviceLock;

#include "device_storage_policy.inc"

DeviceWriteResult DeviceWriteWithAdmission(Device* dev, uint64_t offset, const void* data, uint64_t len)
{
    using Admission = DeviceWriteAdmission;
    if (!dev || dev->type != DeviceType::Block || !dev->ops || !dev->ops->write)
        return {-19, Admission::NoDevice};
    if (DeviceGenericStorageEnabled() && !TrustedVolatileBlock(dev))
        return GenericWrite(dev, nullptr, offset, data, len, {}, nullptr);
    const auto caller = WriteCaller();
    SpinLockAcquire(&g_writeLock);
    const auto identity = reinterpret_cast<uintptr_t>(dev);
    const bool rangeAllowed = g_blockLeases.AllowOrdinary(identity, offset, len) &&
        PrivateBootWriteAllows(identity, caller, offset, len) &&
        g_readOnlySeals.AllowWrite(identity, offset, len);
    const bool admitted = rangeAllowed && g_writes.Enter(caller);
    SpinLockRelease(&g_writeLock);
    if (!admitted)
        return {-30, rangeAllowed ? Admission::ShutdownBarrier : Admission::ExtentLease};
    DeviceWriteResult result{};
    if (!PartitionWriteWithAdmission(dev, offset, data, len, result))
        result = {dev->ops->write(dev, offset, data, len), Admission::Admitted};
    SpinLockAcquire(&g_writeLock);
    g_writes.Leave();
    SpinLockRelease(&g_writeLock);
    return result;
}

int DeviceWrite(Device* dev, uint64_t offset, const void* data, uint64_t len)
{
    return DeviceWriteWithAdmission(dev, offset, data, len).count;
}
int DeviceWriteLeased(Device* parent,Device* owner,uint64_t offset,const void* data,uint64_t len) {
    if(!parent || parent->type!=DeviceType::Block || !parent->ops || !parent->ops->write)return -19;
    if (DeviceGenericStorageEnabled() && !TrustedVolatileBlock(parent))
        return owner ? GenericWrite(parent, owner, offset, data, len, {}, nullptr).count : -30;
    const auto caller=WriteCaller();
    SpinLockAcquire(&g_writeLock);
    const bool admitted=g_blockLeases.AllowOwner(reinterpret_cast<uintptr_t>(parent),reinterpret_cast<uintptr_t>(owner),offset,len) &&
        g_readOnlySeals.AllowWrite(reinterpret_cast<uintptr_t>(parent),offset,len) && g_writes.Enter(caller);
    SpinLockRelease(&g_writeLock);
    if(!admitted)return -30;
    const int result=parent->ops->write(parent,offset,data,len);
    SpinLockAcquire(&g_writeLock);g_writes.Leave();SpinLockRelease(&g_writeLock);return result;
}
int DeviceUsbUnmapLeased(Device* parent,Device* owner,UsbUnmapBatch& batch) {
    if(!parent || parent->type!=DeviceType::Block || !parent->ops || !parent->ops->ioctl ||
       !batch.count || batch.count>UsbUnmapMaxRanges || !batch.ranges)return -22;
    if (DeviceGenericStorageEnabled() && !TrustedVolatileBlock(parent))
        return GenericUnmapLeased(parent, owner, batch);
    const auto caller=WriteCaller();
    SpinLockAcquire(&g_writeLock);
    bool admitted=true;
    for(uint32_t i=0;i<batch.count && admitted;++i) {
        const auto& range=batch.ranges[i];
        admitted=g_blockLeases.AllowOwner(reinterpret_cast<uintptr_t>(parent),
            reinterpret_cast<uintptr_t>(owner),range.start,range.length) &&
            g_readOnlySeals.AllowWrite(reinterpret_cast<uintptr_t>(parent),range.start,range.length);
    }
    admitted=admitted && g_writes.Enter(caller);
    SpinLockRelease(&g_writeLock);
    if(!admitted)return -30;
    const int result=parent->ops->ioctl(parent,DEVICE_IOCTL_USB_UNMAP,&batch);
    SpinLockAcquire(&g_writeLock);g_writes.Leave();SpinLockRelease(&g_writeLock);
    return result;
}
bool DeviceSealReadOnly(Device* dev) {
    if(!dev || !DeviceIsRegistered(dev) || dev->type!=DeviceType::Block || !dev->ops)return false;
    const uint64_t blocks=DeviceBlockCount(dev),blockSize=DeviceBlockSize(dev);
    if(!blocks || !blockSize || blocks>~uint64_t{0}/blockSize)return false;
    // The device itself, then every ancestor disk at the physical offset.
    BlockReadOnlySeal seals[8];uint32_t count=0;
    uint64_t start=0,length=blocks*blockSize;
    seals[count++]={reinterpret_cast<uintptr_t>(dev),0,length};
    for(Device* current=dev;;) {
        uint64_t offset=0,bytes=0;
        Device* parent=PartitionParentDevice(current);
        if(!parent)break;
        if(count==8 || !PartitionExtent(current,&offset,&bytes) || offset>~uint64_t{0}-start)return false;
        start+=offset;
        seals[count++]={reinterpret_cast<uintptr_t>(parent),start,length};
        current=parent;
    }
    SpinLockAcquire(&g_writeLock);
    const bool installed=g_readOnlySeals.Install(seals,count);
    SpinLockRelease(&g_writeLock);
    if(installed)SerialPrintf("device: %s sealed read-only until reboot (%u alias ranges)\n",dev->name,count);
    return installed;
}
bool DeviceSealRanges(Device* dev, const DeviceWriteWindow* ranges, uint32_t count) {
    if(!dev || !DeviceIsRegistered(dev) || dev->type!=DeviceType::Block || !ranges || !count || count>16)return false;
    BlockReadOnlySeal seals[16];
    for(uint32_t i=0;i<count;++i) {
        if(!ranges[i].length)return false;
        seals[i]={reinterpret_cast<uintptr_t>(dev),ranges[i].start,ranges[i].length};
    }
    SpinLockAcquire(&g_writeLock);
    const bool installed=g_readOnlySeals.Install(seals,count);
    SpinLockRelease(&g_writeLock);
    if(installed)SerialPrintf("device: %s %u range(s) sealed read-only until reboot\n",dev->name,count);
    return installed;
}
bool DeviceSealedReadOnly(Device* dev) {
    if(!dev || dev->type!=DeviceType::Block || !dev->ops)return false;
    const uint64_t length=DeviceBlockCount(dev)*DeviceBlockSize(dev);
    SpinLockAcquire(&g_writeLock);
    const bool sealed=length && g_readOnlySeals.Contains({reinterpret_cast<uintptr_t>(dev),0,length});
    SpinLockRelease(&g_writeLock);
    return sealed;
}
bool DeviceCloseWrites() {
    const auto caller=WriteCaller();SpinLockAcquire(&g_writeLock);
    const bool result=!g_privateBootWrite.owner && g_writes.Close(caller);SpinLockRelease(&g_writeLock);return result;
}
bool DeviceReopenWrites() {
    const auto caller=WriteCaller();SpinLockAcquire(&g_writeLock);
    const bool result=g_writes.Reopen(caller);SpinLockRelease(&g_writeLock);return result;
}
bool DeviceFinalSyncOwner() {
    const auto caller=WriteCaller();SpinLockAcquire(&g_writeLock);
    const bool result=g_writes.OwnedBy(caller);SpinLockRelease(&g_writeLock);return result;
}

bool DeviceReservePrivateBootWrite(Device* parent, DeviceWriteWindow range, bool finalSync) {
    const auto identity = reinterpret_cast<uintptr_t>(parent);
    const auto caller = WriteCaller();
    if (DeviceGenericStorageEnabled() || !identity || !caller || !range.length || range.start > ~uint64_t{0} - range.length) return false;
    SpinLockAcquire(&g_deviceLock);
    bool registered = false;
    for (uint32_t i = 0; i < g_deviceCount && !registered; ++i) registered = g_devices[i] == parent;
    SpinLockAcquire(&g_writeLock);
    const bool gate = finalSync ? g_writes.OwnedBy(caller) : !g_writes.Closed();
    const bool admitted = registered && parent->type == DeviceType::Block && !g_privateBootWrite.parent && gate && !g_writes.Active() &&
        g_blockLeases.AllowOrdinary(identity, range.start, range.length);
    if (admitted) g_privateBootWrite = {identity, caller, range.start, range.length};
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return admitted;
}

bool DeviceReleasePrivateBootWrite(Device* parent, bool driverWindowClosed) {
    return DeviceReleasePrivateBootWriteOwned(parent,driverWindowClosed,WriteCaller());
}

bool DeviceReleasePrivateBootWriteOwned(Device* parent,bool driverWindowClosed,uintptr_t caller) {
    const auto identity = reinterpret_cast<uintptr_t>(parent);
    SpinLockAcquire(&g_writeLock);
    const bool owned = identity && caller && g_privateBootWrite.parent == identity && g_privateBootWrite.owner == caller;
    if (owned) {
        if (driverWindowClosed) g_privateBootWrite = {};
        else g_privateBootWrite.owner = 0; // seal until reboot
    }
    SpinLockRelease(&g_writeLock);
    return owned;
}


// Boot-only: caller must have ensured no filesystem or cache can hold pending
// writes to these devices. Leases remain in force until reboot.
bool DeviceInstallBootWriteLeases(const BlockWriteLease* leases,uint32_t count) {
    if(!leases || !count || count>BlockWriteLeases::Capacity)return false;
    SpinLockAcquire(&g_deviceLock);
    bool registered=true;
    for(uint32_t i=0;i<count && registered;++i) {
        bool parent=false,owner=leases[i].owner==0;
        for(uint32_t j=0;j<g_deviceCount;++j) {
            const auto id=reinterpret_cast<uintptr_t>(g_devices[j]);
            if(id==leases[i].parent)parent=true;
            if(id==leases[i].owner)owner=true;
        }
        registered=parent && owner;
    }
    SpinLockAcquire(&g_writeLock);
    const bool result=registered && !g_privateBootWrite.parent && !g_writes.Closed() && !g_writes.Active() && g_blockLeases.Install(leases,count,true);
    SpinLockRelease(&g_writeLock);
    SpinLockRelease(&g_deviceLock);
    return result;
}

// Rolling checksum of the g_devices[] array + count.  Updated on every
// Register/Unregister.  Verified periodically from the timer tick to
// detect silent corruption of the BSS region.
static uint64_t g_deviceChecksum = 0;

static uint64_t ComputeDeviceChecksum()
{
    // Simple xor-rotate hash over the pointer array and count.
    uint64_t h = 0x12345678DEADBEEFULL ^ static_cast<uint64_t>(g_deviceCount);
    for (uint32_t i = 0; i < DEVICE_MAX; i++)
    {
        uint64_t v = reinterpret_cast<uint64_t>(g_devices[i]);
        h ^= v;
        h = (h << 7) | (h >> 57); // rotate left 7
    }
    return h;
}

static void UpdateDeviceChecksum()
{
    g_deviceChecksum = ComputeDeviceChecksum();
}

// Returns true if a Device* looks like a valid kernel heap or image pointer.
static bool DevicePtrLooksValid(const Device* d)
{
    uint64_t v = reinterpret_cast<uint64_t>(d);
    if (v == 0) return false;
    // Kernel image: 0xFFFFFFFF80000000 .. 0xFFFFFFFF80FFFFFF
    bool inImage = (v >= 0xFFFFFFFF80000000ULL && v < 0xFFFFFFFF81000000ULL);
    // Kernel heap:  0xFFFFC08000000000 .. 0xFFFFC0FF00000000
    bool inHeap  = (v >= 0xFFFFC08000000000ULL && v < 0xFFFFC0FF00000000ULL);
    return inImage || inHeap;
}

uint32_t DeviceCountRaw() { return g_deviceCount; }

bool DeviceRegistryCorrupted()
{
    return g_deviceCanaryPre != DEVICE_CANARY ||
           g_deviceCanaryPost != DEVICE_CANARY ||
           g_deviceCount > DEVICE_MAX;
}

// ---- String helpers (no libc) ----

static bool StrEq(const char* a, const char* b)
{
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a; ++b;
    }
    return *a == *b;
}

// ---- Public API ----

int DeviceFlush(Device* dev)
{
    if (!dev || dev->type != DeviceType::Block) return -19; // ENODEV
    if (DeviceGenericStorageEnabled() && !TrustedVolatileBlock(dev) &&
        dev->ops != reinterpret_cast<const DeviceOps*>(&GenericBlockOps)) return -13;
    if (!dev->ops || !dev->ops->ioctl) return -95; // EOPNOTSUPP
    int result = dev->ops->ioctl(dev, DEVICE_IOCTL_FLUSH, nullptr);
    return result <= 0 ? result : -5; // never mistake an invalid result for success
}

static bool RegisterDevice(Device* dev, const DeviceGptAlias* alias)
{
    if (!dev || !dev->name || !dev->ops)
    {
        SerialPuts("DeviceRegister: null device, name, or ops\n");
        return false;
    }

    // Published device callbacks outlive their registering module's init call.
    // Retain providers before taking the registry lock (module unload may race).
    uintptr_t callbacks[6]; uint32_t count = 0;
    if (dev->ops->read) callbacks[count++] = reinterpret_cast<uintptr_t>(dev->ops->read);
    if (dev->ops->write) callbacks[count++] = reinterpret_cast<uintptr_t>(dev->ops->write);
    if (dev->ops->ioctl) callbacks[count++] = reinterpret_cast<uintptr_t>(dev->ops->ioctl);
    if (dev->ops->close) callbacks[count++] = reinterpret_cast<uintptr_t>(dev->ops->close);
    if (dev->type == DeviceType::Block) {
        auto* ops = reinterpret_cast<const BlockDeviceOps*>(dev->ops);
        if (ops->block_count) callbacks[count++] = reinterpret_cast<uintptr_t>(ops->block_count);
        if (ops->block_size) callbacks[count++] = reinterpret_cast<uintptr_t>(ops->block_size);
    }
    if (count && !ModuleRetainAddresses(callbacks, count)) {
        SerialPrintf("DeviceRegister: '%s' refused: callbacks are not owned by a live module\n", dev->name);
        return false;
    }
    SpinLockAcquire(&g_deviceLock);

    if (g_deviceCount >= DEVICE_MAX)
    {
        SpinLockRelease(&g_deviceLock);
        SerialPuts("DeviceRegister: device table full\n");
        return false;
    }

    // Check for duplicate name.
    for (uint32_t i = 0; i < g_deviceCount; ++i)
    {
        if (StrEq(g_devices[i]->name, dev->name))
        {
            SpinLockRelease(&g_deviceLock);
            SerialPrintf("DeviceRegister: duplicate name '%s'\n", dev->name);
            return false;
        }
    }

    const auto generic = RegisterGenericBinding(dev, alias);
    const auto inflight = g_genericInflight;
    if (generic != GenericRegistration::Bound && generic != GenericRegistration::Deferred) {
        SpinLockRelease(&g_deviceLock);
        SerialPrintf("DeviceRegister: '%s' refused by generic storage: %s\n",
                     dev->name, GenericRegistrationReason(generic));
        return false;
    }
    g_devices[g_deviceCount++] = dev;
    UpdateDeviceChecksum();
    SpinLockRelease(&g_deviceLock);

    SerialPrintf("DEV: registered '%s' (type %u)\n",
                 dev->name, static_cast<unsigned>(dev->type));
    if (generic == GenericRegistration::Deferred)
        SerialPrintf("DeviceRegister: '%s' inventory change deferred until %u in-flight generic I/O drain\n",
                     dev->name, static_cast<unsigned>(inflight));
    return true;
}

bool DeviceRegister(Device* dev) { return RegisterDevice(dev, nullptr); }

bool DeviceRegisterGptAlias(Device* dev, const DeviceGptAlias& alias) {
    return RegisterDevice(dev, &alias);
}

bool DeviceUnregister(Device* dev)
{
    if (!dev) return false;

    SpinLockAcquire(&g_deviceLock);

    SpinLockAcquire(&g_writeLock);
    const auto identity = reinterpret_cast<uintptr_t>(dev);
    const bool leased = g_privateBootWrite.parent == identity || g_blockLeases.References(identity);
    SpinLockRelease(&g_writeLock);
    if(leased) { SpinLockRelease(&g_deviceLock);return false; }

    for (uint32_t i = 0; i < g_deviceCount; ++i)
    {
        if (g_devices[i] == dev)
        {
            if (!UnregisterGenericBinding(i)) {
                SpinLockRelease(&g_deviceLock);
                return false;
            }
            // Shift remaining entries down.
            for (uint32_t j = i; j + 1 < g_deviceCount; ++j)
                g_devices[j] = g_devices[j + 1];
            g_devices[--g_deviceCount] = nullptr;
            UpdateDeviceChecksum();
            SpinLockRelease(&g_deviceLock);

            SerialPrintf("DEV: unregistered '%s'\n", dev->name);
            return true;
        }
    }

    SpinLockRelease(&g_deviceLock);
    return false;
}

Device* DeviceFind(const char* name)
{
    if (!name) return nullptr;
    SpinLockAcquire(&g_deviceLock);
    for (uint32_t i = 0; i < g_deviceCount; ++i)
    {
        if (StrEq(g_devices[i]->name, name))
        {
            Device* result = g_devices[i];
            SpinLockRelease(&g_deviceLock);
            return result;
        }
    }
    SpinLockRelease(&g_deviceLock);
    return nullptr;
}

bool DeviceIsRegistered(Device* dev)
{
    if (!dev) return false;
    SpinLockAcquire(&g_deviceLock);
    for (uint32_t i = 0; i < g_deviceCount; ++i)
    {
        if (g_devices[i] == dev)
        {
            SpinLockRelease(&g_deviceLock);
            return true;
        }
    }
    SpinLockRelease(&g_deviceLock);
    return false;
}

void DeviceDumpRegistry()
{
    SerialPrintf("DEV_DUMP: count=%u canaryPre=0x%08x canaryPost=0x%08x\n",
                 g_deviceCount, g_deviceCanaryPre, g_deviceCanaryPost);
    uint32_t limit = g_deviceCount;
    if (limit > 16) limit = 16;
    for (uint32_t i = 0; i < limit; ++i)
    {
        Device* d = g_devices[i];
        if (!DevicePtrLooksValid(d))
        {
            SerialPrintf("  [%u] %p (INVALID PTR — skipping dereference)\n", i, d);
            continue;
        }
        // Even with a valid-looking pointer, the name might be garbage.
        // Print at most 32 chars, checking each byte.
        const char* name = d->name;
        char safeName[33];
        bool nameOk = false;
        if (name && DevicePtrLooksValid(reinterpret_cast<const Device*>(
                reinterpret_cast<uint64_t>(name) & ~7ULL)))
        {
            // Pointer is in a valid kernel region — cautiously copy
            for (int c = 0; c < 32; c++)
            {
                char ch = name[c];
                if (ch == '\0') { safeName[c] = '\0'; nameOk = true; break; }
                safeName[c] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
            }
            safeName[32] = '\0';
            if (!nameOk) nameOk = true; // truncated but printed
        }
        if (!nameOk)
        {
            safeName[0] = '?'; safeName[1] = '\0';
        }
        SerialPrintf("  [%u] %p name='%s' type=%u ops=%p\n",
                     i, d, safeName,
                     static_cast<unsigned>(d->type),
                     d->ops);
    }
}

bool DeviceCheckIntegrity()
{
    // Called from the timer-tick ISR (SchedulerTick). g_deviceLock is a plain
    // SpinLock also held by normal-context code (DeviceRegister/Iterate/...)
    // with interrupts enabled, so we MUST NOT block here: if the timer fired
    // on a CPU that already holds the lock, blocking would self-deadlock and
    // wedge the whole system (BRO-168). Skip this round if the lock is busy —
    // the check is periodic and best-effort, so it simply runs next tick.
    if (!SpinLockTryAcquire(&g_deviceLock))
        return true;
    bool ok = true;
    if (g_deviceCanaryPre != DEVICE_CANARY ||
        g_deviceCanaryPost != DEVICE_CANARY)
    {
        SerialPrintf("DEV_INTEGRITY: canary mismatch! pre=0x%08x post=0x%08x\n",
                     g_deviceCanaryPre, g_deviceCanaryPost);
        ok = false;
    }
    else if (g_deviceCount > DEVICE_MAX)
    {
        SerialPrintf("DEV_INTEGRITY: count=%u exceeds max=%u\n",
                     g_deviceCount, DEVICE_MAX);
        ok = false;
    }
    else
    {
        uint64_t expected = g_deviceChecksum;
        uint64_t actual   = ComputeDeviceChecksum();
        if (expected != actual)
        {
            SerialPrintf("DEV_INTEGRITY: CHECKSUM MISMATCH! expected=0x%lx actual=0x%lx count=%u\n",
                         expected, actual, g_deviceCount);
            for (uint32_t i = 0; i < g_deviceCount && i < 16; i++)
            {
                SerialPrintf("  g_devices[%u] = %p%s\n", i, g_devices[i],
                             DevicePtrLooksValid(g_devices[i]) ? "" : " (INVALID)");
            }
            ok = false;
        }
    }
    SpinLockRelease(&g_deviceLock);
    return ok;
}

void DeviceIterate(DeviceType type, bool (*cb)(Device* dev, void* ctx), void* ctx)
{
    if (!cb) return;
    SpinLockAcquire(&g_deviceLock);
    for (uint32_t i = 0; i < g_deviceCount; ++i)
    {
        if (!DevicePtrLooksValid(g_devices[i])) continue;
        if (g_devices[i]->type == type)
        {
            if (!cb(g_devices[i], ctx))
            {
                SpinLockRelease(&g_deviceLock);
                return;
            }
        }
    }
    SpinLockRelease(&g_deviceLock);
}

namespace {
StorageIoCounters g_storageIo[uint32_t(StorageIoSource::Count)];
}
extern "C" void StorageIoAccount(uint32_t source, uint32_t kind, uint64_t bytes)
{
    if (source >= uint32_t(StorageIoSource::Count)) return;
    auto& counters = g_storageIo[source];
    if (kind == 0) counters.Read(bytes);
    else if (kind == 1) counters.Write(bytes);
    else if (kind == 2) counters.Flush();
}
StorageIoTotals StorageIoRead(StorageIoSource source)
{
    const auto index = uint32_t(source);
    return index < uint32_t(StorageIoSource::Count) ? g_storageIo[index].Snapshot() : StorageIoTotals{};
}
StorageIoTotals StorageIoReadAll()
{
    StorageIoTotals sum;
    for (const auto& counters : g_storageIo) StorageIoAdd(sum, counters.Snapshot());
    return sum;
}
const char* StorageIoSourceName(StorageIoSource source)
{
    switch (source) {
    case StorageIoSource::Ahci: return "ahci";
    case StorageIoSource::Usb: return "usb";
    case StorageIoSource::Nvme: return "nvme";
    default: return "unknown";
    }
}

} // namespace brook
