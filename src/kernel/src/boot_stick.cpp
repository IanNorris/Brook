// Boot-stick update gate: see src/shared/brook_boot_stick.h.
//
// Inert unless the initrd carries /etc/boot-stick-update and the loader
// handed over a BootStick volume identity. The only write authority it ever
// grants is a USB write window over the one partition the firmware loaded
// this boot from, and only between ARM(RW) and DISARM.
#include "boot_stick.h"
#include "boot_modules.h"
#include "ahci_system_volume.h"
#include "guard_checker_runner.h"
#include "boot_catalog_desktop.h"
#include "boot_stick_inventory.h"
#include "boot_features.h"
#include "apic.h"
#include "compositor.h"
#include "guarded_feature_journal.h"
#include "scheduler.h"
#include "debug_jobs.h"
#include "process.h"
#include "session_lock.h"
#include "../../shared/gpu_output_abi.h"
#include "debug_epoch.h"
#include "nv_gsp_live.h"
#include "usb_system.h"
#include "live_store_record.h"
#include "memory/virtual_memory.h"
#include "memory/heap.h"
#include "boot_timing_runtime.h"
#include "boot_volume_scan.h"
#include "boot_protocol/boot_protocol.h"
#include "device.h"
#include "fatfs_glue.h"
#include "fatfs_vfs.h"
#include "gpt.h"
#include "mount_namespace.h"
#include "serial.h"
#include "rtc.h"
#include "tpm_shutdown_log.h"
#include "sync/kmutex.h"
#include "kprintf.h"
#include "fatfs_glue.h"
#include "vfs.h"
#include "vfs_path.h"
#include "string.h"
#include "../../shared/brook_boot_stick.h"
#include "../../shared/brook_system_esp.h"
#include "../../shared/update/payload.h"
#if defined(BROOK_TPM_SEAL)
#include "cryptvol.h"
#endif
#include "../../shared/update/stick_set.h"
#include "../../shared/update/feature_flag_boot.h"
#include "../../shared/update/feature_flag_history.h"
#include "../../shared/update/stick_slots.h"
#include "../../shared/update/boot_catalog_approval.h"
#if defined(BROOK_BRIDGE_V3)
#include "debug_bridge_v3.h"
#endif

namespace brook {
namespace {

KMutex g_lock{};
bool g_enabled = false;
bool g_managedStick = false;
Process* g_pairedStickOwner = nullptr; // exact writer, retained through disarm and exit cleanup

uint32_t g_armed = 0;
int32_t g_lastRefusal = 0;
uint32_t g_runningLocation = 0; // where ARM last found the running pair
Device* g_partition = nullptr;
Device* g_managedBootPartition = nullptr;
constexpr uint32_t kUsbDiskNames = 100; // usb0..usb99, as the xHCI driver names them
Device* g_scanned[kUsbDiskNames];
BootDiskVerdict g_verdicts[kUsbDiskNames];
uint32_t g_scannedDisks = 0;
uint8_t g_pdrv = 0xff;
BootStick g_stick{};
BootCatalogHandoff g_catalog{};
bool g_stickPresent = false;

constexpr const char* MountPath = BROOK_BOOT_STICK_MOUNT;
constexpr const char* DellMountPath = "/media/system";
bool IsCatalogMember(Vnode* node, uint32_t platform) {
    return platform != BROOK_BOOT_CATALOG_DELL || AhciSystemVolumeOwnsMember(node);
}

int Refuse(int code, const char* why)
{
    g_lastRefusal = code;
    KPrintf("STICK: update refused (%s)\n", why);
    return -1; // EPERM
}

void Hex(char* out, const uint8_t* bytes, unsigned count)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < count; ++i) { out[2 * i] = digits[bytes[i] >> 4]; out[2 * i + 1] = digits[bytes[i] & 15]; }
    out[2 * count] = 0;
}

// Exactly one registered USB GPT partition must carry the loader's identity.
// A USB system boot settled that at startup. A stick plugged in later never
// takes part, and an unplugged boot disk is never replaced by another one.
Device* FindPartition(int* code)
{
    Device* found = nullptr;
    unsigned matches = 0;
    if(UsbSystemRequested()) {
        uint8_t guid[16]; uint32_t entry=0; uint64_t first=0,sectors=0;
        if(g_managedBootPartition && PartitionGptIdentity(g_managedBootPartition,guid,&entry,&first,&sectors) &&
           entry==g_stick.partitionNumber && first==g_stick.firstLba && sectors==g_stick.sectors &&
           BrookUpdateEqual(guid,g_stick.partitionGuid,16)) {
            *code=0;
            return g_managedBootPartition;
        }
        *code=BROOK_BOOT_STICK_REFUSED_NO_DEVICE;
        return nullptr;
    }
    for (unsigned disk = 0; disk < 10u; ++disk) {
        char name[8];
        const unsigned end=BootStickUsbDiskName(disk,name);
        name[end]='p';
        name[end+2]=0;
        for (unsigned part = 1; part <= 9u; ++part) {
            name[end+1]=char('0'+part);
            Device* dev = DeviceFind(name);
            if (!dev) continue;
            uint8_t guid[16]; uint32_t entry = 0; uint64_t first = 0, sectors = 0;
            if (!PartitionGptIdentity(dev, guid, &entry, &first, &sectors)) continue;
            if (entry != g_stick.partitionNumber || first != g_stick.firstLba || sectors != g_stick.sectors ||
                !BrookUpdateEqual(guid, g_stick.partitionGuid, 16)) continue;
            found = dev; ++matches;
        }
    }
    *code = matches == 1 ? 0 : matches ? BROOK_BOOT_STICK_REFUSED_AMBIGUOUS : BROOK_BOOT_STICK_REFUSED_NO_DEVICE;
    return matches == 1 ? found : nullptr;
}

bool LabelMatches(Device* dev)
{
    alignas(16) uint8_t sector[512];
    if (!dev->ops || !dev->ops->read || dev->ops->read(dev, 0, sector, 512) != 512) return false;
    static const uint8_t label[11] = {'B', 'R', 'O', 'O', 'K', '_', 'R', 'T', 'X', ' ', ' '};
    static const uint8_t type[8] = {'F', 'A', 'T', '3', '2', ' ', ' ', ' '};
    return sector[510] == 0x55 && sector[511] == 0xaa && BrookUpdateEqual(sector + 0x47, label, 11) &&
           BrookUpdateEqual(sector + 0x52, type, 8);
}

bool HashFile(const char* path, uint64_t expectedBytes, uint8_t out[32], uint32_t platform = BROOK_BOOT_CATALOG_RTX)
{
    Vnode* node = VfsOpen(path, VFS_O_STREAM);
    if (!node) return false;
    if (!IsCatalogMember(node, platform)) {
        VfsRelease(node);
        return false;
    }
    static uint8_t chunk[65536];
    BrookSha256 hash; BrookShaInit(&hash);
    uint64_t offset = 0, total = 0;
    bool ok = true;
    for (;;) {
        const int n = VfsRead(node, chunk, sizeof(chunk), &offset);
        if (n < 0) { ok = false; break; }
        if (!n) break;
        BrookShaAdd(&hash, chunk, static_cast<BrookUpdateSize>(n));
        total += static_cast<uint64_t>(n);
        if (total > expectedBytes) { ok = false; break; }
    }
    VfsClose(node);
    if (!ok || total != expectedBytes) return false;
    BrookShaFinish(&hash, out);
    return true;
}

// The pair the loader booted must be on the volume, byte for byte, as the
// root set or as PREV/ (after an update the running set lives in PREV/).
[[maybe_unused]] bool SetMatches(unsigned slot)
{
    char path[64];
    auto join = [&](const char* tail) {
        unsigned n = 0;
        for (const char* p = MountPath; *p; ++p) path[n++] = *p;
        for (const char* p = tail; *p && n < sizeof(path) - 1; ++p) path[n++] = *p;
        path[n] = 0;
        return path;
    };
    static const char* const records[] = {"/SET.BIN", "/PREV/SET.BIN", "/PREV2/SET.BIN"};
    static const char* const kernels[] = {"/KERNEL/BROOK.ELF", "/PREV/BROOK.ELF", "/PREV2/BROOK.ELF"};
    static const char* const initrds[] = {"/INITRD.IMG", "/PREV/INITRD.IMG", "/PREV2/INITRD.IMG"};
    const unsigned index = slot - 1;
    Vnode* record = VfsOpen(join(records[index]));
    if (!record) return false;
    uint8_t set[BROOK_STICK_SET_BYTES + 1];
    uint64_t offset = 0;
    const int n = VfsRead(record, set, sizeof(set), &offset);
    VfsClose(record);
    if (n != int(BROOK_STICK_SET_BYTES) || !BrookStickSetValid(set) ||
        !BrookUpdateEqual(BrookStickSetKernelSha(set), g_stick.kernelSha256, 32) ||
        !BrookUpdateEqual(BrookStickSetInitrdSha(set), g_stick.initrdSha256, 32)) return false;
    uint8_t digest[32];
    if (!HashFile(join(kernels[index]), BrookStickSetKernelBytes(set), digest) ||
        !BrookUpdateEqual(digest, g_stick.kernelSha256, 32)) return false;
    if (!HashFile(join(initrds[index]), BrookStickSetInitrdBytes(set), digest) ||
        !BrookUpdateEqual(digest, g_stick.initrdSha256, 32)) return false;
    return true;
}

bool CatalogFileMatches(uint64_t id, const char* leaf, uint64_t size, const uint8_t* expected,
                        uint32_t platform = BROOK_BOOT_CATALOG_RTX)
{
    char name[BROOK_BOOT_CATALOG_PATH_BYTES], path[128];
    if (!BrookBootCatalogPath(name, id, leaf)) return false;
    const char* mount = platform == BROOK_BOOT_CATALOG_DELL ? DellMountPath : MountPath;
    unsigned i = 0;
    for (; mount[i]; ++i) path[i] = mount[i];
    path[i++] = '/';
    for (unsigned j = 0; name[j]; ++j) path[i++] = name[j];
    path[i] = 0;
    uint8_t actual[32];
    return HashFile(path, size, actual, platform) && BrookUpdateEqual(expected, actual, 32);
}

[[maybe_unused]] bool CatalogPairMatches()
{
    if (!g_catalog.id || g_catalog.platform != BROOK_BOOT_CATALOG_RTX) return false;
    return CatalogFileMatches(g_catalog.id, "KERNEL.ELF", g_catalog.kernelBytes, g_stick.kernelSha256) &&
           CatalogFileMatches(g_catalog.id, "INITRD.IMG", g_catalog.initrdBytes, g_stick.initrdSha256);
}

bool RunningPayloadMatches()
{
    if (!BrookStickSlotValid(g_stick.set) && g_stick.set != 4) return false;
#if defined(BROOK_BRIDGE_V3)
    // Independent of the loader: the kernel hashed the initrd it was given.
    char initrdHex[65]; Hex(initrdHex, g_stick.initrdSha256, 32);
    const char* measured = DebugBridgeV3InitrdSha256();
    if (!measured) return false;
    for (unsigned i = 0; i < 65; ++i) if (measured[i] != initrdHex[i]) return false;
    if (g_stick.set == 4) {
        if (!CatalogPairMatches()) return false;
        g_runningLocation = 4;
        return true;
    }
    if (SetMatches(g_stick.set)) { g_runningLocation = g_stick.set; return true; }
    for (unsigned slot = BROOK_STICK_ROOT; slot <= BROOK_STICK_PREV2; ++slot) {
        if (slot != g_stick.set && SetMatches(slot)) {
            g_runningLocation = slot;
            return true;
        }
    }
    return false;
#else
    return false;
#endif
}

int SetWindow(bool open)
{
    Device* parent = PartitionParentDevice(g_partition);
    if (!parent || !parent->ops || !parent->ops->ioctl) return -5;
    DeviceWriteWindow window{};
    if (open) {
        window.start = g_stick.firstLba * 512; window.length = g_stick.sectors * 512;
        if (!UsbSystemAllowsBootUpdates(parent, window.start, window.length)) return -30;
    }
    return parent->ops->ioctl(parent, DEVICE_IOCTL_WRITE_WINDOW, &window);
}

uint8_t BoundDrive(Device* dev)
{
    for (uint8_t i = 0; i < FF_VOLUMES; ++i) if (FatFsBoundDevice(i) == dev) return i;
    for (uint8_t i = 1; i < FF_VOLUMES; ++i)
        if (!FatFsBoundDevice(i) && FatFsBindBootReadOnlyDrive(i, dev)) return i;
    return 0xff;
}

bool MountBootStick(uint8_t drive,uint64_t attributes,const Process* owner)
{
    return owner ? VfsMountConfiguredForOwner(MountPath,"fatfs",drive,attributes,owner->incarnation)
                 : VfsMountConfigured(MountPath,"fatfs",drive,attributes);
}

void SetPairedStickOwner(Process* owner)
{
    g_pairedStickOwner=owner;
    if(owner)ProcessRef(owner);
}

int DisarmLocked(bool exiting=false)
{
    if (!g_armed) return 0;
    auto* owner=g_pairedStickOwner;
    if(owner && !exiting && owner!=ProcessCurrent())return -16;
    int result = 0;
    if (g_armed == BROOK_BOOT_STICK_RW) {
        if (DeviceFlush(g_partition) != 0) result = -5;
        const bool closed=SetWindow(false)==0;
        if(!closed)result=-5;
        if(owner && !DeviceReleasePrivateBootWriteOwned(PartitionParentDevice(g_partition),
                                                        closed,reinterpret_cast<uintptr_t>(owner)))
            result=-5;
    }
    const bool unmounted = owner ? VfsUnmountClosingOwner(MountPath, owner->incarnation, result)
                                 : VfsUnmount(MountPath);
    if (!unmounted && !result) result = -16;
    if (g_armed == BROOK_BOOT_STICK_RW && !FatFsSetBootStickWritable(g_pdrv, g_partition, false)) {
        // The window is already closed, so no write can reach the device.
        KPuts("STICK: FAT binding still writable (mount busy); USB window closed\n");
        result = -16;
    }
    KPrintf("STICK: disarmed (%s)\n", result ? "with errors" : "clean");
    g_armed = 0;
    g_pairedStickOwner=nullptr;
    if(owner)ProcessUnref(owner);
    return result;
}

const char* SetName(uint32_t set);

int ArmLocked(uint32_t mode,Process* pairedOwner=nullptr,bool confirmRoot=false)
{
    if (!g_enabled) return Refuse(BROOK_BOOT_STICK_REFUSED_DISABLED, "no /etc/boot-stick-update");
    if (!g_stickPresent || !g_stick.volumeValid)
        return Refuse(BROOK_BOOT_STICK_REFUSED_NO_LOADER_VOLUME, "loader reported no boot volume");
    if (g_armed) return Refuse(BROOK_BOOT_STICK_REFUSED_BUSY, "already armed");
    int code = 0;
    Device* part = FindPartition(&code);
    if (!part) return Refuse(code, code == BROOK_BOOT_STICK_REFUSED_AMBIGUOUS ?
                             "several partitions match the boot volume" : "boot volume not found on USB");
    if (!LabelMatches(part)) return Refuse(BROOK_BOOT_STICK_REFUSED_LABEL, "volume is not FAT32 labelled BROOK_RTX");
    const uint8_t pdrv = BoundDrive(part);
    if (pdrv == 0xff) return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "no FAT drive slot");
    g_partition = part; g_pdrv = pdrv;
    if (!MountBootStick(pdrv,MountReadOnly,pairedOwner))
        return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "read-only mount failed");
    g_armed = BROOK_BOOT_STICK_RO;
    SetPairedStickOwner(pairedOwner);
    if (!RunningPayloadMatches()) {
        DisarmLocked();
        return Refuse(g_stick.set ? BROOK_BOOT_STICK_REFUSED_PAYLOAD : BROOK_BOOT_STICK_REFUSED_LEGACY_SET,
                      "running kernel/initrd differ from the booted set on the volume");
    }
    if(confirmRoot && (g_stick.set!=BROOK_STICK_ROOT || g_runningLocation!=BROOK_STICK_ROOT)) {
        DisarmLocked();
        return Refuse(BROOK_BOOT_STICK_REFUSED_PAYLOAD,"only the verified running root can be confirmed");
    }
    if (mode == BROOK_BOOT_STICK_RW) {
        if(pairedOwner) {
            if(DisarmLocked())return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT,"paired read mount busy");
        } else {
            VfsUnmount(MountPath);
            g_armed=0;
        }
        if (!FatFsSetBootStickWritable(pdrv,part,true,pairedOwner?pairedOwner->incarnation:0))
            return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "FAT binding busy");
        auto* parent=PartitionParentDevice(part);
        if(pairedOwner && (g_stick.firstLba>~uint64_t{0}/512 || g_stick.sectors>~uint64_t{0}/512 ||
           !DeviceReservePrivateBootWrite(parent,{g_stick.firstLba*512,g_stick.sectors*512}))) {
            FatFsSetBootStickWritable(pdrv,part,false);
            return Refuse(BROOK_BOOT_STICK_REFUSED_BUSY,"paired write extent busy");
        }
        if (SetWindow(true) != 0) {
            if(pairedOwner)DeviceReleasePrivateBootWrite(parent,SetWindow(false)==0);
            FatFsSetBootStickWritable(pdrv, part, false);
            return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "USB write window refused");
        }
        g_armed = BROOK_BOOT_STICK_RW;
        SetPairedStickOwner(pairedOwner);
        if (!MountBootStick(pdrv,0,pairedOwner)) {
            DisarmLocked();
            return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "writable mount failed");
        }
    }
    g_lastRefusal = 0;
    KPrintf("STICK: armed %s %s (set=%s)\n", mode == BROOK_BOOT_STICK_RW ? "read-write" : "read-only",
            part->name, SetName(g_stick.set));
    return 0;
}

int ReadbackLocked(Process* pairedOwner=nullptr)
{
    if (g_armed != BROOK_BOOT_STICK_RW) return -16;
    Device* const previous = g_partition;
    const uint8_t pdrv = g_pdrv;
    // Root may have been a trial we intentionally replaced. Close its write
    // lease and recheck partition identity; the ordinary arms still require
    // the running payload to be present and verified.
    if (const int result = DisarmLocked()) return result;
    int code = 0;
    Device* part = FindPartition(&code);
    if (!part || part != previous)
        return Refuse(code ? code : BROOK_BOOT_STICK_REFUSED_NO_DEVICE, "boot volume changed during update");
    if (!LabelMatches(part)) return Refuse(BROOK_BOOT_STICK_REFUSED_LABEL, "volume label changed during update");
    if (FatFsBoundDevice(pdrv) != part || !MountBootStick(pdrv,MountReadOnly,pairedOwner))
        return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "readback mount failed");
    g_armed = BROOK_BOOT_STICK_RO;
    SetPairedStickOwner(pairedOwner);
    g_lastRefusal = 0;
    KPrintf("STICK: armed read-only post-update readback on %s\n", part->name);
    return 0;
}

// ---- Live-store slot writes -------------------------------------------------
Device* g_storeDisk = nullptr;
uint64_t g_storeFirst = 0, g_storeSectors = 0;
uint8_t* g_storeBuffer = nullptr; // 4 MiB kernel bounce, allocated once

struct Range { uint64_t first, sectors; };
bool Overlaps(Range a, Range b) { return a.first < b.first + b.sectors && b.first < a.first + a.sectors; }

// Partition ranges (LBA) of the disk holding the boot volume, by GPT entry.
unsigned DiskPartitions(Device* disk, Range* out, uint8_t (*guids)[16], unsigned capacity, bool* storeSlot = nullptr)
{
    unsigned n = 0;
    if (!disk || !disk->name) return 0;
    for (unsigned part = 1; part <= 9 && n < capacity; ++part) {
        char name[16]; unsigned k = 0;
        for (const char* c = disk->name; *c && k < 12; ++c) name[k++] = *c;
        name[k++] = 'p'; name[k++] = char('0' + part); name[k] = 0;
        Device* dev = DeviceFind(name);
        if (!dev || PartitionParentDevice(dev) != disk) continue;
        uint32_t entry = 0; uint64_t first = 0, sectors = 0;
        if (!PartitionGptIdentity(dev, guids[n], &entry, &first, &sectors)) continue;
        if (storeSlot) {
            char label[37]{};
            storeSlot[n] = PartitionGptName(dev, label) &&
                (!strcmp(label, "BROOK_STORE_A") || !strcmp(label, "BROOK_STORE_B"));
        }
        out[n++] = {first, sectors};
    }
    return n;
}

// The extent the running /etc/live-store record names (none: {0,0}).
Range RunningStore(Device* disk)
{
    Vnode* node = VfsOpen("/etc/live-store", VFS_O_STREAM);
    if (!node) return {0, 0};
    char text[200]{}; uint64_t offset = 0;
    const int n = VfsRead(node, text, sizeof(text) - 1, &offset);
    VfsClose(node);
    LiveStoreRecord record{};
    if (n <= 0 || !LiveStoreParse(text, uint32_t(n), record)) return {0, 0};
    if (record.extent) return {record.firstLba, record.sectors};
    Range ranges[9]; uint8_t guids[9][16];
    const unsigned count = DiskPartitions(disk, ranges, guids, 9);
    for (unsigned i = 0; i < count; ++i) if (BrookUpdateEqual(guids[i], record.guid, 16)) return ranges[i];
    return {0, 0};
}

int StoreCloseLocked()
{
    if (!g_storeDisk) return 0;
    int result = DeviceFlush(g_storeDisk) != 0 ? -5 : 0;
    DeviceWriteWindow window{};
    if (g_storeDisk->ops->ioctl(g_storeDisk, DEVICE_IOCTL_WRITE_WINDOW, &window) != 0) result = -5;
    KPrintf("STICK: store slot LBA %lu+%lu closed (%s)\n", static_cast<unsigned long>(g_storeFirst),
            static_cast<unsigned long>(g_storeSectors), result ? "with errors" : "clean");
    g_storeDisk = nullptr; g_storeFirst = g_storeSectors = 0;
    return result;
}

int StoreOpenLocked(const BrookStoreExtent& extent)
{
    if (UsbSystemRequested())return Refuse(BROOK_BOOT_STICK_REFUSED_EXTENT,"USB system boot forbids store slots");
    if (g_storeDisk) return Refuse(BROOK_BOOT_STICK_REFUSED_BUSY, "store slot already open");
    // Same identity and running-set proof as ARM (read-only), then release.
    if (const int armed = ArmLocked(BROOK_BOOT_STICK_RO)) return armed;
    Device* disk = PartitionParentDevice(g_partition);
    const Range boot{g_stick.firstLba, g_stick.sectors};
    DisarmLocked();
    if (!disk || !disk->ops || !disk->ops->write || !disk->ops->ioctl)
        return Refuse(BROOK_BOOT_STICK_REFUSED_NO_DEVICE, "boot disk not writable");
    const uint64_t diskSectors = DeviceBlockCount(disk) * (DeviceBlockSize(disk) / 512);
    const Range want{extent.first_lba, extent.sectors};
    if (!want.sectors || want.first < 2048 || want.first > diskSectors || want.sectors > diskSectors - 34 - want.first)
        return Refuse(BROOK_BOOT_STICK_REFUSED_EXTENT, "store slot outside the usable disk");
    if (Overlaps(want, boot)) return Refuse(BROOK_BOOT_STICK_REFUSED_EXTENT, "store slot overlaps the boot volume");
    const Range running = RunningStore(disk);
    if (running.sectors && Overlaps(want, running))
        return Refuse(BROOK_BOOT_STICK_REFUSED_EXTENT, "store slot overlaps the running store");
    // Only a GPT partition the operator created and named as a store slot
    // (BROOK_STORE_A / BROOK_STORE_B), exactly; never unallocated space.
    Range ranges[9]; uint8_t guids[9][16]; bool slot[9]{};
    const unsigned count = DiskPartitions(disk, ranges, guids, 9, slot);
    bool named = false;
    for (unsigned i = 0; i < count; ++i)
        if (slot[i] && ranges[i].first == want.first && ranges[i].sectors == want.sectors) named = true;
    if (!named) return Refuse(BROOK_BOOT_STICK_REFUSED_EXTENT, "store slot is not a BROOK_STORE_A/B partition");
    if (!g_storeBuffer) {
        auto base = VmmAllocPages(BROOK_STORE_WRITE_MAX / 4096, VMM_WRITABLE | VMM_NO_EXEC, MemTag::Device, KernelPid);
        if (!base) return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "no store buffer");
        g_storeBuffer = reinterpret_cast<uint8_t*>(base.raw());
    }
    DeviceWriteWindow window{want.first * 512, want.sectors * 512};
    if (disk->ops->ioctl(disk, DEVICE_IOCTL_WRITE_WINDOW, &window) != 0)
        return Refuse(BROOK_BOOT_STICK_REFUSED_MOUNT, "USB write window refused");
    g_storeDisk = disk; g_storeFirst = want.first; g_storeSectors = want.sectors;
    g_lastRefusal = 0;
    KPrintf("STICK: store slot LBA %lu+%lu open on %s\n", static_cast<unsigned long>(want.first),
            static_cast<unsigned long>(want.sectors), disk->name);
    return 0;
}

int StoreWriteLocked(const BrookStoreWrite& w, bool (*copyIn)(void*, uint64_t, uint64_t))
{
    if (!g_storeDisk) return -9;
    const uint64_t limit = g_storeSectors * 512;
    if (!w.length || w.length > BROOK_STORE_WRITE_MAX || w.offset > limit || w.length > limit - w.offset) return -22;
    if (!copyIn(g_storeBuffer, w.data, w.length)) return -14;
    const int written = DeviceWrite(g_storeDisk, g_storeFirst * 512 + w.offset, g_storeBuffer, w.length);
    return written == int(w.length) ? 0 : -5;
}

int StoreHashLocked(BrookStoreHash& h)
{
    if (!g_storeDisk) return -9;
    if (!h.bytes || h.bytes > g_storeSectors * 512) return -22;
    if (DeviceFlush(g_storeDisk) != 0) return -5;
    BrookSha256 hash; BrookShaInit(&hash);
    for (uint64_t at = 0; at < h.bytes; at += BROOK_STORE_WRITE_MAX) {
        const uint64_t len = h.bytes - at < BROOK_STORE_WRITE_MAX ? h.bytes - at : BROOK_STORE_WRITE_MAX;
        if (g_storeDisk->ops->read(g_storeDisk, g_storeFirst * 512 + at, g_storeBuffer, len) != int(len)) return -5;
        BrookShaAdd(&hash, g_storeBuffer, static_cast<BrookUpdateSize>(len));
    }
    BrookShaFinish(&hash, h.sha256);
    return 0;
}

const char* SetName(uint32_t set) { return set == BROOK_STICK_ROOT ? "root" : set == BROOK_STICK_PREV ? "PREV" :
    set == BROOK_STICK_PREV2 ? "PREV2" : set == 4 ? "catalog" : "legacy"; }
const char* TrialName(uint32_t trial)
{
    switch (trial) {
    case BROOK_STICK_TRIAL_STARTED: return "trial-started";
    case BROOK_STICK_TRIAL_UNCONFIRMED: return "trial-unconfirmed(fallback)";
    case BROOK_STICK_TRIAL_MARK_FAILED: return "trial-mark-failed";
    default: return "confirmed";
    }
}

} // namespace

void BootStickConfigure()
{
    g_stickPresent = BootTimingHandoffStick(&g_stick);
    BootTimingHandoffCatalog(&g_catalog);
    if (g_stickPresent && (g_stick.set & BROOK_STICK_MANAGED) &&
        BrookStickSlotValid(g_stick.set & ~BROOK_STICK_MANAGED)) {
        g_stick.set &= ~BROOK_STICK_MANAGED;
        g_managedStick = true;
    }
    if (Vnode* marker = VfsOpen("/etc/boot-stick-update")) { VfsClose(marker); g_enabled = true; }
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    DebugBridgeV3PinPairedHelpers();
#endif
    if (!g_enabled) return;
    if (!g_stickPresent || !g_stick.volumeValid) {
        KPuts("STICK: loader reported no boot volume; remote stick updates disabled\n");
        return;
    }
    char guid[33]; Hex(guid, g_stick.partitionGuid, 16);
    KPrintf("STICK: boot volume GPT entry %u LBA %lu+%lu guid %s set=%s %s\n", g_stick.partitionNumber,
            static_cast<unsigned long>(g_stick.firstLba), static_cast<unsigned long>(g_stick.sectors), guid,
            SetName(g_stick.set), TrialName(g_stick.trial));
    if (g_catalog.id)
        KPrintf("STICK: catalog slot=%lu trial=%lu\n", static_cast<unsigned long>(g_catalog.id),
                static_cast<unsigned long>(g_catalog.trial));
}

BootVolumeResult BootStickIdentifyManagedDisk(uint64_t requiredSectors)
{
    if (!g_stickPresent || !g_stick.volumeValid) return BootVolumeResult::Unavailable;
    BootVolumeIdentity identity{};
    __builtin_memcpy(identity.guid, g_stick.partitionGuid, sizeof(identity.guid));
    identity.entry = g_stick.partitionNumber;
    identity.firstLba = g_stick.firstLba;
    identity.sectors = g_stick.sectors;
    const uint64_t bootEnd = identity.firstLba > ~uint64_t{0} - identity.sectors ? ~uint64_t{0} :
                             identity.firstLba + identity.sectors;
    identity.requiredSectors = requiredSectors > bootEnd ? requiredSectors : bootEnd;
    g_scannedDisks = 0;
    for (uint32_t i = 0; i < kUsbDiskNames; ++i) {
        char name[8];
        BootStickUsbDiskName(i, name);
        if (Device* disk = DeviceFind(name)) g_scanned[g_scannedDisks++] = disk;
    }
    BootVolumeMatch match{};
    const auto result = BootVolumeScan(identity, g_scanned, g_scannedDisks, ApicTickCount, g_verdicts, match);
    if (result != BootVolumeResult::Match) return result;
    g_managedBootPartition = GptRegisterEntry(match.disk, identity.entry, match.entry);
    return g_managedBootPartition ? result : BootVolumeResult::Unavailable;
}

void BootStickExplainRefusal(BootVolumeResult result)
{
    const bool unanswered = result == BootVolumeResult::Unanswered;
    if (!unanswered && result != BootVolumeResult::Ambiguous && result != BootVolumeResult::TooSlow) return;
    for (uint32_t i = 0; i < g_scannedDisks; ++i) {
        const bool slow = g_verdicts[i] == BootDiskVerdict::TooSlow;
        const bool unread = slow || g_verdicts[i] == BootDiskVerdict::Unanswered;
        if (g_verdicts[i] == BootDiskVerdict::Unrelated || unread != unanswered) continue;
        const uint64_t gigabytes = DeviceBlockCount(g_scanned[i]) * DeviceBlockSize(g_scanned[i]) / 1000000000;
        KPrintf("usb-system: %s (%lu GB) %s\n", g_scanned[i]->name, static_cast<unsigned long>(gigabytes),
                slow ? "answers too slowly" : unread ? "does not answer" : "carries the identity of the boot disk");
    }
    // Short lines: the console window clips long ones.
    if (result == BootVolumeResult::TooSlow) {
        KPuts("usb-system: The boot disk answers too slowly to be checked.\n");
        KPuts("usb-system: Try another USB port or cable and restart.\n");
    } else if (!unanswered) {
        KPuts("usb-system: A copy of the boot disk is plugged in. Brook cannot tell which is real.\n");
        KPuts("usb-system: Unplug the copy and restart.\n");
    } else {
        KPuts("usb-system: A disk that Brook cannot check could be the real boot disk.\n");
        KPuts("usb-system: If it is another disk, unplug it and restart.\n");
    }
}

bool BootStickDiskWithheld(const Device* disk)
{
    for (uint32_t i = 0; i < g_scannedDisks; ++i)
        if (g_scanned[i] == disk) return g_verdicts[i] != BootDiskVerdict::Unrelated;
    return false;
}

Device* BootStickPartition(int* refusal)
{
    int ignored=0;
    if(!refusal)refusal=&ignored;
    if (!g_stickPresent || !g_stick.volumeValid) {
        *refusal=BROOK_BOOT_STICK_REFUSED_NO_DEVICE;
        return nullptr;
    }
    return FindPartition(refusal);
}

int BootStickDiskIndex()
{
    Device* dev = BootStickPartition();
    if (!dev || !dev->name || dev->name[0] != 'u' || dev->name[1] != 's' || dev->name[2] != 'b') return -1;
    int index=0;
    const char* p=dev->name+3;
    for(;*p>='0' && *p<='9';++p) {
        index=index*10+(*p-'0');
        if(index>=100)return -1;
    }
    return p!=dev->name+3 && *p=='p'?index:-1;
}

int BootStickGptEntries(BootStickGptEntry* rows, uint32_t capacity, char disk[6])
{
    Device* partition = BootStickPartition();
    Device* parent = partition ? PartitionParentDevice(partition) : nullptr;
    if (!parent || !parent->ops || !parent->ops->read) return -19;
    const uint64_t sectors = DeviceBlockCount(parent);
    if (DeviceBlockSize(parent) != 512 || sectors > ~uint64_t{0} / 512) return -22;
    uint8_t sector[512];
    StrictGptHeader header{};
    const auto read = [&](uint64_t lba, void* data, uint32_t length) {
        return parent->ops->read(parent, lba * 512, data, length) == int(length);
    };
    if (!read(1, sector, sizeof(sector))) return -5;
    if (StrictGptCheckHeader(sector, 512, sectors, false, header) != StrictGptResult::Ok) return -22;
    if (header.count > capacity || !g_stick.partitionNumber || g_stick.partitionNumber > header.count) return -22;
    const uint32_t bytes = header.count * header.entrySize;
    auto* entries = static_cast<uint8_t*>(kmalloc(bytes));
    if (!entries) return -12;
    int count = -22;
    if (!read(header.entriesLba, entries, bytes)) count = -5;
    else if (StrictCrc32(entries, bytes) == header.entriesCrc) {
        const uint8_t* loader = entries + (g_stick.partitionNumber - 1) * header.entrySize;
        BootStickGptEntry boot{};
        if (BootStickDecodeGptEntry(header, loader, g_stick.partitionNumber, true, boot) &&
            boot.first == g_stick.firstLba && boot.last - boot.first + 1 == g_stick.sectors &&
            BrookUpdateEqual(loader + 16, g_stick.partitionGuid, 16)) {
            count = 0;
            for (uint32_t i = 0; i < header.count; ++i) {
                if (BootStickDecodeGptEntry(header, entries + i * header.entrySize, i + 1,
                                            i + 1 == g_stick.partitionNumber, rows[count])) ++count;
            }
            unsigned i = 0;
            while (i < 5 && parent->name[i]) { disk[i] = parent->name[i]; ++i; }
            disk[i] = 0;
        }
    }
    kfree(entries);
    return count;
}

void BootStickStatusLine()
{
    if (!g_enabled) return;
    KPrintf("STICK set=%s %s volume=%s updates=%s armed=%u\n", SetName(g_stick.set), TrialName(g_stick.trial),
            g_stickPresent && g_stick.volumeValid ? "identified" : "unknown",
            g_stickPresent && g_stick.volumeValid ? "remote" : "disabled", g_armed);
}

// Read-only peek at a small root file on the loader's volume (loader breadcrumbs): arm
// read-only, read, disarm. Refuses while the volume is armed by someone else.
int BootStickReadRootFile(const char* name, char* buf, uint32_t cap, uint32_t* len)
{
    *len = 0;
    KMutexLock(&g_lock);
    int r = g_armed ? -16 : ArmLocked(BROOK_BOOT_STICK_RO);
    if (!r) {
        char path[96]; uint32_t n = 0;
        for (const char* m = MountPath; *m && n < 80; ++m) path[n++] = *m;
        path[n++] = '/';
        for (const char* m = name; *m && n < 95; ++m) path[n++] = *m;
        path[n] = 0;
        if (auto* f = VfsOpen(path, VFS_O_STREAM)) {
            uint64_t off = 0;
            const int64_t got = VfsRead(f, buf, cap, &off);
            if (got > 0) *len = uint32_t(got);
            VfsRelease(f);
        } else r = -2;
        DisarmLocked();
    }
    KMutexUnlock(&g_lock);
    return r;
}

int BootStickReadFeatureHistory(uint64_t slot, void* bytes, uint64_t& actual, uint64_t& count)
{
    using features::kHistoryBytes;
    actual = 0;
    count = 0;
    KMutexLock(&g_lock);
    int result = g_armed ? -16 : ArmLocked(BROOK_BOOT_STICK_RO);
    if (!result) {
        result = [&] {
            auto* file = VfsOpen(BROOK_BOOT_STICK_MOUNT "/FEATHIST.BIN", VFS_O_STREAM);
            if (!file) return -2;
            VnodeStat stat{};
            int read = VfsStat(file, &stat);
            if (!read && stat.isDir) read = -5;
            if (!read) {
                count = stat.size / kHistoryBytes;
                actual = slot == ~uint64_t{0} && count ? count - 1 : slot;
                if (actual >= count) read = -2;
                else {
                    uint64_t offset = actual * kHistoryBytes;
                    auto* out = static_cast<uint8_t*>(bytes);
                    uint64_t copied = 0;
                    while (copied < kHistoryBytes) {
                        const int got = VfsRead(file, out + copied, kHistoryBytes - copied, &offset);
                        if (got <= 0) { read = got ? got : -5; break; }
                        copied += unsigned(got);
                    }
                }
            }
            VfsRelease(file);
            return read;
        }();
        if (const int disarmed = DisarmLocked()) result = disarmed;
    }
    KMutexUnlock(&g_lock);
    return result;
}

// Read only under the boot-stick mutex and while the attested mount is RO.
static uint8_t* LoadBootCatalogFile(const char* path, uint64_t limit, uint64_t& length,
                                    uint32_t platform = BROOK_BOOT_CATALOG_RTX) {
    length = 0;
    auto* file = VfsOpen(path, VFS_O_STREAM);
    if (!file) return nullptr;
    VnodeStat stat{};
    uint8_t* data = nullptr;
    if (IsCatalogMember(file, platform) && !VfsStat(file, &stat) &&
        !stat.isDir && stat.size && stat.size <= limit)
        data = static_cast<uint8_t*>(kmalloc(stat.size));
    if (data) {
        while (length < stat.size) {
            if (VfsRead(file, data + length, stat.size - length, &length) <= 0) break;
        }
        if (length != stat.size) {
            kfree(data);
            data = nullptr;
            length = 0;
        }
    }
    VfsRelease(file);
    return data;
}

static uint8_t* ReadManualBootApprovals(uint64_t& length, uint32_t platform = BROOK_BOOT_CATALOG_RTX) {
    const char* path = platform == BROOK_BOOT_CATALOG_DELL ?
        "/media/system/" BROOK_BOOT_APPROVAL_FILE : BROOK_BOOT_STICK_MOUNT "/" BROOK_BOOT_APPROVAL_FILE;
    return LoadBootCatalogFile(path, BROOK_BOOT_APPROVAL_LIMIT, length, platform);
}

template<typename Visit>
static int WithBootCatalog(Visit visit, uint32_t platform = BROOK_BOOT_CATALOG_RTX) {
    constexpr uint64_t maximum = 16 * 1024 * 1024;
    const bool dell = platform == BROOK_BOOT_CATALOG_DELL;
    const char* firstPath = dell ? "/media/system/" BROOK_BOOT_CATALOG_FIRST_FILE :
        BROOK_BOOT_STICK_MOUNT "/" BROOK_BOOT_CATALOG_FIRST_FILE;
    const char* secondPath = dell ? "/media/system/" BROOK_BOOT_CATALOG_SECOND_FILE :
        BROOK_BOOT_STICK_MOUNT "/" BROOK_BOOT_CATALOG_SECOND_FILE;
    BrookBootCatalogView views[2]{};
    uint64_t length = 0;
    auto* first = LoadBootCatalogFile(firstPath, maximum, length, platform);
    if (first) BrookBootCatalogParse(first, length, platform, &views[0]);
    auto* second = LoadBootCatalogFile(secondPath, maximum, length, platform);
    if (second) BrookBootCatalogParse(second, length, platform, &views[1]);
    const int chosen = BrookBootCatalogChoose(&views[0], &views[1]);
    const int result = chosen >= 0 ? visit(views[chosen], unsigned(chosen)) : -5;
    kfree(second);
    kfree(first);
    return result;
}

static bool MatchesCatalogHandoff(const BrookBootCatalogEntry& entry) {
    return entry.id == g_catalog.id && entry.kernelBytes == g_catalog.kernelBytes &&
        entry.initrdBytes == g_catalog.initrdBytes && BrookUpdateEqual(entry.kernelSha, g_catalog.kernelSha256, 32) &&
        BrookUpdateEqual(entry.initrdSha, g_catalog.initrdSha256, 32);
}

static bool DellCatalogAvailable() {
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    return g_catalog.id && g_catalog.platform == BROOK_BOOT_CATALOG_DELL && GuardedDesktopCatalogMount();
#else
    return false;
#endif
}

bool BootStickCatalogCanSwitch() {
    return DellCatalogAvailable() || (g_enabled && g_catalog.id && g_catalog.platform == BROOK_BOOT_CATALOG_RTX);
}

bool BootStickCatalogDesktopAvailable() {
    return BootStickCatalogCanSwitch() || (g_enabled && g_stick.set == BROOK_STICK_ROOT && !g_managedStick);
}

static int ReadLegacyDesktopStatus(BootCatalogDesktopSnapshot& snapshot) {
    if (g_runningLocation != BROOK_STICK_ROOT) return -116;
    auto read = [](const char* path, void* bytes, unsigned size) {
        auto* f = VfsOpen(path, VFS_O_STREAM);
        if (!f) return -2;
        uint64_t offset = 0;
        const int count = VfsRead(f, bytes, size, &offset);
        VfsRelease(f);
        return count;
    };
    uint8_t record[BROOK_STICK_SET_BYTES + 1]{};
    if (read(BROOK_BOOT_STICK_MOUNT "/SET.BIN", record, sizeof(record)) != int(BROOK_STICK_SET_BYTES) ||
        !BrookStickSetValid(record)) return -5;
    char id[BROOK_STICK_PAYLOAD_ID_BYTES]{};
    const int count = read(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN", id, sizeof(id));
    if (count != -2 && (count != int(strlen(BrookStickSetPayloadId(record))) ||
                        memcmp(id, BrookStickSetPayloadId(record), count))) return -116;
    snapshot.revision = BrookStickSetRevision(record);
    snapshot.running = snapshot.active = BROOK_STICK_ROOT;
    if (count >= 0 && g_stick.trial == BROOK_STICK_TRIAL_STARTED)
        snapshot.trial = snapshot.revision;
    return 0;
}

static int ReadCatalogDesktopSnapshot(BootCatalogDesktopSnapshot& snapshot) {
    return WithBootCatalog([&](const BrookBootCatalogView& view, unsigned) {
        BrookBootCatalogEntry running{};
        if (!BrookBootCatalogFind(&view, g_catalog.id, &running) ||
            (view.platform == BROOK_BOOT_CATALOG_DELL && !MatchesCatalogHandoff(running))) return -116;
        snapshot.revision = view.generation;
        snapshot.running = g_catalog.id;
        snapshot.active = view.active;
        snapshot.trial = view.trial;
        snapshot.count = BrookBootCatalogRecentUnique(&view, snapshot.rows, BootCatalogDesktopRows);
        snapshot.runningVerified = running.verifiedOrder != 0;
        uint64_t approvalBytes = 0;
        auto* approvals = ReadManualBootApprovals(approvalBytes, view.platform);
        if (snapshot.runningVerified)
            snapshot.approvedDate = BrookBootApprovedDate(approvals, approvalBytes, &running, view.platform);
        for (unsigned i = 0; i < snapshot.count; ++i)
            snapshot.approvedRows[i] = BrookBootApprovedDate(approvals, approvalBytes, &snapshot.rows[i], view.platform);
        kfree(approvals);
        return 0;
    }, g_catalog.platform);
}

int BootStickReadCatalogDesktop(BootCatalogDesktopSnapshot& snapshot) {
    snapshot = {};
    if (!BootStickCatalogDesktopAvailable()) return -19;
    KMutexLock(&g_lock);
    int result;
    if (DellCatalogAvailable()) {
        result = ReadCatalogDesktopSnapshot(snapshot);
    } else {
        result = ArmLocked(BROOK_BOOT_STICK_RO);
        if (!result) {
            result = BootStickCatalogCanSwitch() ? ReadCatalogDesktopSnapshot(snapshot) : ReadLegacyDesktopStatus(snapshot);
            DisarmLocked();
        }
    }
    KMutexUnlock(&g_lock);
    return result;
}

// Caller holds g_lock and has already attested and disarmed the RO mount.
template<typename Operation>
static int WithPrivateBootWriteWindow(Operation operation, bool finalSync) {
    auto* parent = PartitionParentDevice(g_partition);
    if (!parent || g_stick.firstLba > ~uint64_t{0} / 512 || g_stick.sectors > ~uint64_t{0} / 512)
        return -19;
    const DeviceWriteWindow range{g_stick.firstLba * 512, g_stick.sectors * 512};
    if (!DeviceReservePrivateBootWrite(parent, range, finalSync)) return -16;

    const int opened = SetWindow(true);
    const int committed = opened ? opened : operation(g_pdrv, g_partition);
    const bool closed = SetWindow(false) == 0;
    DeviceReleasePrivateBootWrite(parent, closed);
    if (!closed) {
        KPuts("features: ESP driver write window could not close; writes fenced until reboot\n");
        return -5;
    }
    return committed;
}
// Caller holds g_lock. There is no user-writable mount during the window.
template<typename Operation>
static int WithPrivateFeatureEsp(Operation operation, bool finalSync = false) {
    if (g_armed || g_storeDisk) return -16;
    const bool catalog = g_stick.set == 4 && g_catalog.platform == BROOK_BOOT_CATALOG_RTX;
    const unsigned location = catalog ? 4 : BROOK_STICK_ROOT;
    if (g_stick.set != location) return -19;
    if (const int armed = ArmLocked(BROOK_BOOT_STICK_RO)) return armed;
    int observed = g_runningLocation == location ? 0 : -116;
    if (!observed && catalog)
        observed = WithBootCatalog([&](const BrookBootCatalogView& view, unsigned) {
            if (view.active != g_catalog.id || (finalSync && view.trial != g_catalog.trial)) return -116;
            return 0;
        });
    if (const int disarmed = DisarmLocked()) return disarmed;
    if (observed) return observed;

    return WithPrivateBootWriteWindow(operation, finalSync);
}

int BootStickConfirmRunningTrial() {
    BootCatalogDesktopSnapshot snapshot{};
    if (const int read = BootStickReadCatalogDesktop(snapshot)) return read == -19 ? -2 : read;
    if (!snapshot.revision || snapshot.running != snapshot.active || !snapshot.trial) return -2;
    const BootCatalogDesktopRequest request{BootCatalogDesktopAction::Accept, snapshot.revision, snapshot.running,
                                            snapshot.running, snapshot.trial};
    bool restart = false;
    return BootStickChangeCatalogDesktop(request, restart);
}

int BootStickChangeCatalogDesktop(const BootCatalogDesktopRequest& request, bool& restart) {
    if (request.action == BootCatalogDesktopAction::Accept && BootModuleFailed()) return -5;
    restart = false;
    if (!BootStickCatalogCanSwitch() && BootStickCatalogDesktopAvailable() &&
        request.action == BootCatalogDesktopAction::Accept &&
        request.running == BROOK_STICK_ROOT && request.target == BROOK_STICK_ROOT &&
        request.runningTrial == request.revision && g_stick.trial == BROOK_STICK_TRIAL_STARTED) {
        KMutexLock(&g_lock);
        const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
            return FatFsAcceptLegacyBootTrial(drive, partition, request.revision);
        });
        KMutexUnlock(&g_lock);
        return result;
    }
    const bool dell = DellCatalogAvailable();
    if ((!dell && (g_catalog.platform != BROOK_BOOT_CATALOG_RTX || g_stick.set != 4)) ||
        g_catalog.id != request.running ||
        (request.action == BootCatalogDesktopAction::Accept &&
         g_catalog.trial != request.runningTrial)) return -19;

#if defined(BROOK_SSD_GUARDED_DESKTOP)
    if (dell && request.action == BootCatalogDesktopAction::Accept && !GuardedDesktopCatalogConfirmReady())
        return -11;
#endif
    KMutexLock(&g_lock);
    int result = 0;
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    bool ownsReceiverLock = false;
    VfsPath receiverRoot{};
    if (dell) {
        // Use the same retained open path as the receiver's open(O_EXCL).
        // A pending upload or control operation holds this lock for its entire
        // validation and durable publication.
        result = VfsPathRoot(&receiverRoot);
        if (!result) {
            auto* lock = VfsOpenAt(receiverRoot, receiverRoot, BROOK_SYSTEM_UPDATE_LOCK,
                VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL, 0600, 0, &result, false);
            if (lock) {
                VfsClose(lock);
                ownsReceiverLock = true;
            } else if (result == -17) {
                result = -16;
            } else if (!result) {
                result = -5;
            }
        }
    }
#endif
    uint8_t* record = nullptr;
    uint64_t length = 0;
    unsigned publishSlot = 0;
    BootCatalogDesktopPlan plan{};
    BrookBootCatalogEntry approved{};
    if (!dell) result = g_storeDisk ? -16 : ArmLocked(BROOK_BOOT_STICK_RO);
    if (!result) {
        result = WithBootCatalog([&](const BrookBootCatalogView& view, unsigned selected) {
            if (dell) {
                BrookBootCatalogEntry running{};
                if (!BrookBootCatalogFind(&view, request.running, &running) ||
                    !MatchesCatalogHandoff(running)) return -116;
            }
            const int planned = PlanBootCatalogDesktop(view, request, RtcNow(), plan);
            if (planned || !plan.changed) return planned;
            BrookBootCatalogEntry target{};
            if (!BrookBootCatalogFind(&view, request.target, &target)) return -116;
            if ((dell || target.id != request.running) &&
                (!CatalogFileMatches(target.id, "KERNEL.ELF", target.kernelBytes, target.kernelSha, view.platform) ||
                 !CatalogFileMatches(target.id, "INITRD.IMG", target.initrdBytes, target.initrdSha, view.platform))) return -5;
            if (!dell && target.id == request.running &&
                (!BrookUpdateEqual(target.kernelSha, g_stick.kernelSha256, sizeof(target.kernelSha)) ||
                 !BrookUpdateEqual(target.initrdSha, g_stick.initrdSha256, sizeof(target.initrdSha)))) return -116;

            if (request.action == BootCatalogDesktopAction::Approve) {
                approved = target;
                return 0;
            }
            length = view.size;
            record = static_cast<uint8_t*>(kmalloc(length));
            if (!record) return -12;
            memcpy(record, view.bytes, length);
            BrookBootCatalogEncodeHeader(record, plan.revision, view.count, plan.active, plan.trial, view.platform);
            if (plan.acceptDate) {
                target.verifiedDate = plan.acceptDate;
                target.verifiedOrder = plan.revision;
                for (uint64_t i = 0; i < view.count; ++i) {
                    const auto* row = BrookBootCatalogRow(&view, i);
                    if (BrookUpdateGet64(row) != target.id) continue;
                    BrookBootCatalogEncodeEntry(record + (row - view.bytes), &target);
                    break;
                }
            }
            BrookBootCatalogSeal(record, length);
            publishSlot = 1 - selected;
            return 0;
        }, g_catalog.platform);
        if (!dell) {
            const int closed = DisarmLocked();
            if (!result) result = closed;
        }
    }
    if (!result && plan.changed) {
#if defined(BROOK_SSD_GUARDED_DESKTOP)
        if (dell) {
            result = request.action == BootCatalogDesktopAction::Accept && !GuardedDesktopCatalogConfirmReady()
                ? -11 : FatFsChangeGuardedBootCatalog(GuardedDesktopCatalogMount(), publishSlot, record,
                                                      length, request, plan, approved);
        } else
#endif
        result = WithPrivateBootWriteWindow([&](uint8_t drive, Device* partition) {
            if (request.action == BootCatalogDesktopAction::Approve)
                return FatFsApproveBootCatalogEntry(drive, partition, approved, plan.acceptDate, g_catalog.platform);
            return FatFsPublishBootCatalogDesktop(drive, partition, publishSlot, record, length,
                                                  request, plan);
        }, false);
        if (!result) restart = plan.restart;
    }
    kfree(record);
#if defined(BROOK_SSD_GUARDED_DESKTOP)
    if (dell) {
        if (ownsReceiverLock) {
            const int removed = VfsRemoveAt(receiverRoot, receiverRoot, BROOK_SYSTEM_UPDATE_LOCK, false);
            if (!result) result = removed;
        }
        VfsPathRelease(receiverRoot);
        KPrintf("GUARD_CATALOG_DESKTOP action=%u id=%lu status=%d\n",
                unsigned(request.action), request.target, result);
    }
#endif
    KMutexUnlock(&g_lock);
    return result;
}

bool BootStickBootedTrial() {
    return (BootTimingHandoffFlags() & BootTimingTrialKeep) &&
        g_enabled && g_stickPresent && g_stick.trial == BROOK_STICK_TRIAL_STARTED &&
        (g_stick.set == BROOK_STICK_ROOT ||
         (g_stick.set == 4 && g_catalog.platform == BROOK_BOOT_CATALOG_RTX && g_catalog.trial));
}

bool BootStickRunningConfirmed() {
    if (!g_stickPresent || !(BootTimingHandoffFlags() & BootTimingBootStick)) return false;
    if (g_stick.set == BROOK_STICK_ROOT) return g_stick.trial == BROOK_STICK_TRIAL_NONE;
    return g_stick.set == 4 && g_catalog.platform == BROOK_BOOT_CATALOG_RTX && g_catalog.id && !g_catalog.trial;
}

bool BootStickModuleFailureReadable() {
    return g_enabled && g_stickPresent && g_stick.volumeValid &&
        (g_stick.set == BROOK_STICK_PREV || (g_stick.set == 4 && !g_catalog.trial));
}

int BootStickRecordModuleFailure(const BootModuleFailureRecord& record) {
    if (!BootStickBootedTrial()) return -19;
    KMutexLock(&g_lock);
    const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
        return FatFsRecordBootModuleFailure(drive, partition, record);
    });
    KMutexUnlock(&g_lock);
    return result;
}

int BootStickRecordTpmShutdown(const TpmShutdownLog& record) {
    if (!DeviceFinalSyncOwner()) return -19;
    if (!KMutexTryLock(&g_lock)) return -16;
    const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
        return FatFsRecordTpmShutdown(drive, partition, record);
    }, true);
    KMutexUnlock(&g_lock);
    return result;
}

bool BootStickReadTpmShutdown(TpmShutdownLog& record) {
    record = {};
    if (!g_enabled || !g_stickPresent || !KMutexTryLock(&g_lock)) return false;
    if (g_armed || ArmLocked(BROOK_BOOT_STICK_RO)) {
        KMutexUnlock(&g_lock);
        return false;
    }
    TpmShutdownLog slots[2]{};
    const char* const paths[] = {
        BROOK_BOOT_STICK_MOUNT "/TPMSD0.BIN",
        BROOK_BOOT_STICK_MOUNT "/TPMSD1.BIN"
    };
    for (unsigned slot = 0; slot < 2; ++slot) {
        auto* file = VfsOpen(paths[slot], VFS_O_STREAM);
        if (!file) continue;
        uint8_t bytes[TpmShutdownLogBytes + 1]{};
        uint64_t offset = 0;
        const int count = VfsRead(file, bytes, sizeof(bytes), &offset);
        VfsRelease(file);
        if (count >= 0) slots[slot] = TpmShutdownLogDecode(bytes, unsigned(count));
    }
    const int newest = TpmShutdownLogNewest(slots);
    const bool ready = !DisarmLocked() && newest >= 0;
    if (ready) record = slots[newest];
    KMutexUnlock(&g_lock);
    return ready;
}

bool BootStickReadTrialPrevious(char (&out)[48]) {
    if (!BootStickBootedTrial()) return false;
    KMutexLock(&g_lock);
    const bool armed = !ArmLocked(BROOK_BOOT_STICK_RO);
    const bool available = armed && [&] {
        if (g_stick.set == 4) return WithBootCatalog([&](const BrookBootCatalogView& view, unsigned) {
            BrookBootCatalogEntry fallback{};
            if (view.active != g_catalog.id || view.trial != g_catalog.trial) return -116;
            uint64_t length = 0;
            auto* approvals = ReadManualBootApprovals(length);
            BrookUpdateSize remaining = length / BROOK_BOOT_APPROVAL_BYTES;
            const bool selected = BrookBootApprovedFallback(&view, approvals, &remaining, &fallback) ||
                                  BrookBootCatalogFallback(&view, 0, 0, &fallback);
            kfree(approvals);
            if (!selected) return -116;
            memcpy(out, fallback.name, sizeof(out));
            return 0;
        }) == 0;
        const auto read = [](const char* path, void* data, unsigned bytes) {
            auto* file = VfsOpen(path, VFS_O_STREAM);
            if (!file) return -2;
            uint64_t offset = 0;
            const int count = VfsRead(file, data, bytes, &offset);
            VfsRelease(file);
            return count;
        };
        uint8_t current[BROOK_STICK_SET_BYTES + 1]{}, previous[BROOK_STICK_SET_BYTES + 1]{};
        if (g_runningLocation != BROOK_STICK_ROOT ||
            read(BROOK_BOOT_STICK_MOUNT "/SET.BIN", current, sizeof(current)) != int(BROOK_STICK_SET_BYTES) ||
            read(BROOK_BOOT_STICK_MOUNT "/PREV/SET.BIN", previous, sizeof(previous)) != int(BROOK_STICK_SET_BYTES) ||
            !BrookStickSetValid(current) || !BrookStickSetValid(previous)) return false;
        char payload[BROOK_STICK_PAYLOAD_ID_BYTES]{};
        const int count = read(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN", payload, sizeof(payload));
        if (count < 1 || count != int(strlen(BrookStickSetPayloadId(current))) ||
            memcmp(payload, BrookStickSetPayloadId(current), count)) return false;
        memcpy(out, BrookStickSetPayloadId(previous), BROOK_STICK_PAYLOAD_ID_BYTES);
        return true;
    }();
    if (armed) DisarmLocked();
    KMutexUnlock(&g_lock);
    return available;
}

int BootStickSetTrialKeep(bool rearm) {
    if (!BootStickBootedTrial() || !DeviceFinalSyncOwner()) return -19;
    KMutexLock(&g_lock);
    const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
        if (g_stick.set == 4)
            return FatFsSetBootCatalogTrialKeep(drive, partition, g_catalog.id, g_catalog.trial, rearm);
        return FatFsSetBootStickTrialKeep(drive, partition, rearm);
    }, true);
    KMutexUnlock(&g_lock);
    return result;
}

int BootStickTrialKeepState() {
    if (!BootStickBootedTrial()) return 0;
    KMutexLock(&g_lock);
    if (g_armed || g_storeDisk) {
        KMutexUnlock(&g_lock);
        return -16;
    }
    int state = ArmLocked(BROOK_BOOT_STICK_RO);
    if (!state) {
        // The same conditions BootStickSetTrialKeep's final-sync write checks.
        if (g_stick.set == 4) {
            state = g_runningLocation != 4 ? 0 : WithBootCatalog([&](const BrookBootCatalogView& view, unsigned) {
                return view.active == g_catalog.id && view.trial == g_catalog.trial ? 1 : 0;
            });
        } else if (g_runningLocation != BROOK_STICK_ROOT) {
            state = 0;
        } else {
            const auto read = [](const char* path, void* data, unsigned bytes) {
                auto* file = VfsOpen(path, VFS_O_STREAM);
                if (!file) return -2;
                uint64_t offset = 0;
                const int count = VfsRead(file, data, bytes, &offset);
                VfsRelease(file);
                return count;
            };
            uint8_t current[BROOK_STICK_SET_BYTES + 1]{};
            char payload[BROOK_STICK_PAYLOAD_ID_BYTES]{};
            if (read(BROOK_BOOT_STICK_MOUNT "/SET.BIN", current, sizeof(current)) != int(BROOK_STICK_SET_BYTES) ||
                !BrookStickSetValid(current)) {
                state = -5;
            } else {
                const int count = read(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN", payload, sizeof(payload));
                const bool running = count > 0 && count == int(strlen(BrookStickSetPayloadId(current))) &&
                    !memcmp(payload, BrookStickSetPayloadId(current), count);
                state = running && read(BROOK_BOOT_STICK_MOUNT "/TRIAL.BIN", payload, sizeof(payload)) == -2 ? 1 : 0;
            }
        }
        if (const int disarmed = DisarmLocked(); disarmed && state > 0) state = disarmed;
    }
    KMutexUnlock(&g_lock);
    return state;
}

#if defined(BROOK_NV_DISPLAY) && !defined(BROOK_HOST_TEST)
static struct {
    BrookGlassFeatureReceipt receipt{};
    features::GlassKeepIdentity identity{};
    features::PreparedFeatureKeep staged{};
    features::Origin origin{};
    uint8_t record[features::kRecordMax]{};
    uint8_t esp[16]{};
    unsigned length=0;
} g_glassKeep;

static void ObserveGlassRestoreLocked()
{
    auto& receipt=g_glassKeep.receipt;
    if(receipt.phase!=BROOK_GLASS_KEEP_REVERTING)return;
    BrookGpuGlassPolicy status{};
    if(CompositorNvGlassPolicy(NvGlassPolicyAction::Read,0,0,false,status))return;
    if(status.revision==receipt.renderer_revision+1 && status.phase==BROOK_GPU_GLASS_POLICY_RESTORED){
        receipt.phase=BROOK_GLASS_KEEP_RESTORED;
        BootFeatureGlassAppliedUnverified(receipt.index,false);
    }
    else if(status.phase!=BROOK_GPU_GLASS_POLICY_REVERTING ||
            status.revision!=receipt.renderer_revision+1)
        receipt.phase=BROOK_GLASS_KEEP_UNPUBLISHED;
}

static bool GlassKeepBusyLocked()
{
    ObserveGlassRestoreLocked();
    const auto phase=g_glassKeep.receipt.phase;
    return phase==BROOK_GLASS_KEEP_PENDING || phase==BROOK_GLASS_KEEP_UNKNOWN;
}

static void FinishGlassKeepLocked(features::GuardedKeep outcome)
{
    using namespace features;
    auto& receipt=g_glassKeep.receipt;
    if(outcome==GuardedKeep::Kept){
        Config proposal{};
        const Record record{g_glassKeep.record,g_glassKeep.length};
        const bool valid=g_glassKeep.origin==Origin::SignedRemote
            ? BootFeatureVerifyRemote(record,g_glassKeep.esp,proposal)
            : ParseLocalRecord(record,g_glassKeep.esp,proposal)==Error::None;
        if(!valid || !Same(Identify(proposal),g_glassKeep.staged.next.trial.good)){
            receipt.phase=BROOK_GLASS_KEEP_UNKNOWN;
            return;
        }
        BootFeaturesPublishJournal(g_glassKeep.staged.next,&proposal,receipt.index);
        CompositorFinishGlassKeep(receipt.renderer_revision,true);
        receipt.phase=BROOK_GLASS_KEEP_KEPT;
        BootFeatureGlassAppliedUnverified(receipt.index,false);
    }else if(outcome==GuardedKeep::Unknown){
        receipt.phase=BROOK_GLASS_KEEP_UNKNOWN; // Save the exact candidate and renderer reservation.
    }else{
        const bool restoring=CompositorFinishGlassKeep(receipt.renderer_revision,false);
        receipt.phase=outcome==GuardedKeep::Conflict?BROOK_GLASS_KEEP_CONFLICT:
            restoring?BROOK_GLASS_KEEP_REVERTING:BROOK_GLASS_KEEP_UNPUBLISHED;
        if(!restoring && outcome==GuardedKeep::Unpublished){
            BrookGpuGlassPolicy status{};
            if(!CompositorNvGlassPolicy(NvGlassPolicyAction::Read,0,0,false,status) &&
               status.revision==receipt.renderer_revision+1){
                if(status.phase==BROOK_GPU_GLASS_POLICY_REVERTING)receipt.phase=BROOK_GLASS_KEEP_REVERTING;
                if(status.phase==BROOK_GPU_GLASS_POLICY_RESTORED)receipt.phase=BROOK_GLASS_KEEP_RESTORED;
            }
        }
        if(receipt.phase==BROOK_GLASS_KEEP_RESTORED)BootFeatureGlassAppliedUnverified(receipt.index,false);
    }
}

static void RunGlassKeep(void*)
{
    using namespace features;
    const uint64_t deadline=ApicTickCount()+3500;
    uint64_t token=0;
    KMutexLock(&g_lock);
    token=g_glassKeep.receipt.renderer_revision;
    KMutexUnlock(&g_lock);
    bool observed=false;
    while(ApicTickCount()<deadline){
        BrookGpuGlassPolicy policy{};
        if(!CompositorNvGlassPolicy(NvGlassPolicyAction::Read,0,0,false,policy)){
            if(policy.revision!=token || policy.phase==BROOK_GPU_GLASS_POLICY_FAILED)break;
            if(policy.phase==BROOK_GPU_GLASS_POLICY_OBSERVED){observed=true;break;}
        }
        SchedulerSleepMs(20);
    }
    KMutexLock(&g_lock);
    GuardedKeep outcome=GuardedKeep::Unpublished;
    if(observed){
        if(SameGuardedJournal(BootFeaturesStatus().journal,g_glassKeep.staged.previous)){
            const int access=WithPrivateFeatureEsp([&](uint8_t drive,Device* partition){
                outcome=FatFsPublishGlassKeep(drive,partition,g_glassKeep.staged,
                    [](void* context){return CompositorSealGlassKeep(*static_cast<const uint64_t*>(context))==0;},&token);
                return 0;
            });
            if(access && outcome==GuardedKeep::Kept)outcome=GuardedKeep::Unknown;
        }else outcome=GuardedKeep::Conflict;
    }
    FinishGlassKeepLocked(outcome);
    KMutexUnlock(&g_lock);
}

static int PrepareGlassKeepLocked(const features::Config& proposal,const BootFeatureStatus& status,
                                  unsigned index,uint64_t& id)
{
    using namespace features;
    if(index>=kFlagCount || !BootFeatureGlassControl(index) || !status.localChanges ||
       status.selected.unrecognized || !proposal.saved[index].data)return -95;
    if(GlassKeepBusyLocked() || g_glassKeep.receipt.phase==BROOK_GLASS_KEEP_REVERTING)return -16;
    if(status.journal.trial.phase==TrialPhase::Pending || status.journal.trial.phase==TrialPhase::Booting)return -116;
    if(!proposal.raw || !proposal.bytes || proposal.bytes>sizeof(g_glassKeep.record))return -22;
    if(!g_glassKeep.identity.CanAdmit())return -75; // EOVERFLOW

    const bool wanted=Matches(proposal.saved[index],"on");
    const uint32_t bit=Lookup({"nv-glass-blur",sizeof("nv-glass-blur")-1})==index?
        BROOK_GPU_GLASS_POLICY_BLUR:BROOK_GPU_GLASS_POLICY_LATCH;
    BrookGpuGlassPolicy policy{};
    if(const int read=CompositorNvGlassPolicy(NvGlassPolicyAction::Read,0,0,false,policy))return read;
    if(!(policy.configured&bit))return -95;

    PreparedFeatureKeep prepared{};
    const int staged=WithPrivateFeatureEsp([&](uint8_t drive,Device* partition){
        return FatFsPrepareGlassKeep(drive,partition,proposal,status.journal,prepared);
    });
    if(staged)return staged;
    auto* worker=KernelThreadCreate("glass_keep",RunGlassKeep,nullptr);
    if(!worker)return -12;
    const int requested=CompositorNvGlassPolicy(NvGlassPolicyAction::Reserve,0,bit,wanted,policy);
    if(requested){
        ProcessDiscardUnpublished(worker);
        return requested;
    }
    id=g_glassKeep.identity.Admit();
    g_glassKeep.receipt={proposal.generation,policy.revision,prepared.previous.revision,
                        prepared.next.revision,index,BROOK_GLASS_KEEP_PENDING,wanted,0};
    BootFeatureGlassAppliedUnverified(index,true);
    g_glassKeep.staged=prepared;
    g_glassKeep.origin=proposal.origin;
    g_glassKeep.length=unsigned(proposal.bytes);
    memcpy(g_glassKeep.record,proposal.raw,proposal.bytes);
    memcpy(g_glassKeep.esp,g_stick.partitionGuid,sizeof(g_glassKeep.esp));
    SchedulerAddProcess(worker);
    return 0; // confirms staging and admission to the worker, not a durable keep
}

int BootStickGlassKeepStatus(uint64_t expected, BrookGlassFeatureTransaction& transaction)
{
    KMutexLock(&g_lock);
    const int result=expected?g_glassKeep.identity.Check(expected):0;
    if(!result){
        ObserveGlassRestoreLocked();
        transaction={g_glassKeep.identity.latest,g_glassKeep.receipt};
        if(transaction.receipt.phase==BROOK_GLASS_KEEP_KEPT)
            transaction.receipt.applied_known=CompositorGlassKeepApplied(transaction.receipt.renderer_revision);
    }
    KMutexUnlock(&g_lock);
    return result;
}

int BootStickReconcileGlassKeep(uint64_t expected, bool desktop)
{
    using namespace features;
    KMutexLock(&g_lock);
    // Keep identity validation and the checked storage operation in one lock
    // scope, so a delayed caller cannot reconcile a replacement transaction.
    int result=g_glassKeep.identity.CheckReconcile(expected,
        g_glassKeep.receipt.phase==BROOK_GLASS_KEEP_UNKNOWN,!desktop || !SessionLocked());
    if(!result){
        GuardedKeep outcome=GuardedKeep::Unknown;
        result=WithPrivateFeatureEsp([&](uint8_t drive,Device* partition){
            outcome=FatFsReconcileGlassKeep(drive,partition,g_glassKeep.staged);
            return 0;
        });
        if(!result)FinishGlassKeepLocked(outcome);
        if(!result && g_glassKeep.receipt.phase==BROOK_GLASS_KEEP_UNKNOWN)result=-115;
    }
    KMutexUnlock(&g_lock);
    return result;
}
#else
static bool GlassKeepBusyLocked(){return false;}
static int PrepareGlassKeepLocked(const features::Config&,const BootFeatureStatus&,unsigned,uint64_t&){return -95;}
int BootStickGlassKeepStatus(uint64_t, BrookGlassFeatureTransaction&){return -95;}
int BootStickReconcileGlassKeep(uint64_t, bool){return -95;}
#endif

int BootStickCommitFeatureKeep(const features::Journal& expected, const features::TrialState& kept,
                               features::Origin origin) {
    KMutexLock(&g_lock);
    if(GlassKeepBusyLocked()){KMutexUnlock(&g_lock);return -16;}
    const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
        return FatFsCommitFeatureKeep(drive, partition, expected, kept, origin);
    });
    if (!result) BootFeaturesPublishJournal({expected.revision + 1, kept});
    KMutexUnlock(&g_lock);
    return result;
}

static int PublishFeatureProposal(const features::Config& proposal, uint64_t expectedRevision,
                                  const NvRuntimeFeatureEdit* edits, unsigned editCount) {
    if(GlassKeepBusyLocked())return -16;
    features::Journal published{};
    auto commit = [&] {
        return WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
            return FatFsStageVerifiedFeature(drive, partition, proposal, &published, &expectedRevision, editCount != 0);
        });
    };
    const int result = editCount
        ? NvGspRuntimeFeaturesApply(edits, editCount, [](void* context) {
            return (*static_cast<decltype(commit)*>(context))();
        }, &commit)
        : commit();
    if (!result) BootFeaturesPublishJournal(published, &proposal);
    return result;
}

int BootStickStageLocalFeature(uint64_t expectedRevision, unsigned index, const char* value, uint32_t length,
                               const char* expectedRuntime,uint64_t* glassId) {
    using namespace features;
    if(glassId && (index>=kFlagCount || !BootFeatureGlassControl(index) || !value))return -22;
    if (index >= kFlagCount || (value ? !ValidateValue(kFlags[index], {value, length}) : length != 0)) return -22;
    const bool runtime = kFlags[index].phase == Phase::Runtime;
    if (runtime && (!expectedRuntime || length >= NvRuntimeFeatureValueSize || (value && value[length]))) return -22;
    KMutexLock(&g_lock);
    const int result = [&] {
        const auto status = BootFeaturesStatus();
        if (!status.localChanges || !g_enabled || !g_stickPresent) return -19;
        if (status.journal.revision != expectedRevision ||
            status.journal.trial.phase == TrialPhase::Pending ||
            status.journal.trial.phase == TrialPhase::Booting) return -116;
        BrookFeatureRow row{};
        BootFeatureDescribe(status, index, row);
        if (row.revision != expectedRevision) return -116;
        if (!(row.flags & BROOK_FEATURE_EDITABLE)) return -95;
        uint64_t generation = status.journal.trial.proposal.generation;
        if (status.journal.trial.good.generation > generation) generation = status.journal.trial.good.generation;
        if (status.selected.generation > generation) generation = status.selected.generation;
        if (generation == ~uint64_t{0}) return -116;

        char payload[kPayloadMax];
        uint32_t used = 0;
        for (unsigned i = 0; i < kFlagCount; ++i) {
            const Text option = i == index ? Text{value, length} : BootFeatureSaved(status, i);
            if (!option.data) continue;
            const char* name = kFlags[i].name;
            const auto keyBytes = Length(name);
            if (keyBytes + option.size + 2 > sizeof(payload) - used) return -7;
            memcpy(payload + used, name, keyBytes);
            used += keyBytes;
            payload[used++] = '=';
            memcpy(payload + used, option.data, option.size);
            used += option.size;
            payload[used++] = '\n';
        }

        uint8_t record[kRecordMax];
        const auto bytes = EncodeLocalRecord(record, sizeof(record), g_stick.partitionGuid,
                                             generation + 1, RtcNow(), {"local-desktop", 13}, {payload, used});
        Config proposal{};
        if (!bytes || ParseLocalRecord({record, bytes}, g_stick.partitionGuid, proposal) != Error::None)
            return -22;
        if(glassId)return PrepareGlassKeepLocked(proposal,status,index,*glassId);
        const NvRuntimeFeatureEdit edit{index, value, length, expectedRuntime};
        const int staged = PublishFeatureProposal(proposal, expectedRevision, &edit, runtime ? 1 : 0);
        if (!staged) {
            KPrintf("features: %s local generation=%lu setting=%s\n", runtime ? "kept" : "staged",
                    static_cast<unsigned long>(proposal.generation), kFlags[index].name);
        }
        return staged;
    }();
    KMutexUnlock(&g_lock);
    return result;
}

static int StageRemoteFeature(uint64_t arg, bool (*copyIn)(void*, uint64_t, uint64_t),
                              uint64_t* glassId=nullptr) {
    static_assert(features::kRecordMax == BROOK_FEATURE_STAGE_MAX);
    BrookFeatureStage request{};
    if (!copyIn(&request, arg, sizeof(request))) return -14;
    if (!request.length || request.length > BROOK_FEATURE_STAGE_MAX || request.reserved) return -22;
    auto* record = static_cast<uint8_t*>(kmalloc(request.length));
    if (!record) return -12;
    const int result = [&] {
        if (!copyIn(record, request.data, request.length)) return -14;
        features::Config proposal{};
        if (!g_stickPresent || !BootFeatureVerifyRemote({record, request.length}, g_stick.partitionGuid, proposal))
            return -13;
        using namespace features;
        const auto status = BootFeaturesStatus();
        if (status.safe) return -19;
        // A replacement from this registry would silently discard settings
        // this kernel does not understand, including from signed CLI edits.
        if (status.selected.unrecognized) return -95;
        Config saved = status.selected;
        for (unsigned i = 0; i < kFlagCount; ++i) saved.saved[i] = BootFeatureSaved(status, i);
        const auto changed = CompareFeatures(saved, proposal);
        if(glassId){
            if(changed.runtime || changed.boot.Count()!=1)return -22;
            return PrepareGlassKeepLocked(proposal,status,unsigned(changed.boot.First()),*glassId);
        }
        NvRuntimeFeatureEdit edits[kFlagCount]{};
        unsigned count = 0;
        if (status.localChanges && !changed.boot) {
            for (unsigned i = 0; i < kFlagCount; ++i) {
                if (!changed.runtime.Test(i)) continue;
                const auto value = proposal.saved[i];
                edits[count++] = {i, value.data, unsigned(value.size), nullptr};
            }
        }
        return PublishFeatureProposal(proposal, status.journal.revision, edits, count);
    }();
    kfree(record);
    return result;
}

// Reseal option C (13 Dec): before an authorized promotion, seal a TPM-only
// slot for the staged loader. Advisory: any failure leaves the promotion to
// proceed (the next boot then asks for the recovery key once and reseals).
template<typename EspRunner>
static int PresealStagedLoaderLocked(const uint8_t candidate[32], EspRunner withEsp) {
#if defined(BROOK_TPM_SEAL)
    constexpr uint32_t capacity = 4u << 20;
    const uint64_t pages = capacity / 4096;
    auto* current = reinterpret_cast<uint8_t*>(VmmAllocPages(pages).raw());
    auto* staged = reinterpret_cast<uint8_t*>(VmmAllocPages(pages).raw());
    int result = -12;
    if (current && staged) {
        uint32_t currentBytes = 0, stagedBytes = 0;
        result = withEsp([&](uint8_t drive, Device* partition) {
            return FatFsReadRtxLoaders(drive, partition, candidate, current, currentBytes, staged, stagedBytes,
                                       capacity);
        });
        if (!result) result = CryptVolPresealLoader(current, currentBytes, staged, stagedBytes);
        else KPrintf("STICK: loader pre-seal could not read the loaders (%d)\n", result);
    }
    if (current) VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(current)), pages);
    if (staged) VmmFreePages(VirtualAddress(reinterpret_cast<uint64_t>(staged)), pages);
    return result;
#else
    (void)candidate;
    (void)withEsp;
    return 0;
#endif
}

#if defined(BROOK_BRKVOL_QEMU_SCRIPT)
// Disposable QEMU proof kernels: the script runs at boot with no bridge (so
// ArmLocked's running-set check cannot pass) and no process (so no private
// write reservation). Read the loaders through the private FAT mount of the
// loader-reported boot partition with no write window open (writes would be
// refused by the device gate); the host performs the promotion itself.
int BootStickQemuPreseal(const uint8_t candidate[32]) {
    KMutexLock(&g_lock);
    const auto withEsp = [](auto operation) {
        if (g_armed || !g_stickPresent || !g_stick.volumeValid) return -16;
        int code = 0;
        Device* part = FindPartition(&code);
        if (!part) return -19;
        const uint8_t pdrv = BoundDrive(part);
        if (pdrv == 0xff) return -24;
        return operation(pdrv, part);
    };
    const int result = PresealStagedLoaderLocked(candidate, withEsp);
    KMutexUnlock(&g_lock);
    return result;
}
#endif

// Called under the transaction lock. Signature and boot binding are checked
// before asking the disk gate for write access.
static int PromoteRtxLoader(uint64_t arg, bool (*copyIn)(void*, uint64_t, uint64_t),
                            bool (*copyOut)(uint64_t, const void*, uint64_t)) {
    BrookRtxLoaderPromotion request{};
    if (!copyIn(&request, arg, sizeof(request))) return -14;
    if (!g_stickPresent || memcmp(request.partition_guid, g_stick.partitionGuid, sizeof(request.partition_guid)))
        return -116;
    char boot[33]{};
    memcpy(boot, request.boot, sizeof(request.boot));
    if (!DebugEpochMatches(boot)) return -116;
    constexpr char domain[] = BROOK_RTX_LOADER_PROMOTE_DOMAIN;
    constexpr auto signedBytes = sizeof(request) - sizeof(request.signature);
    static_assert(signedBytes == 144);
    uint8_t signedMessage[sizeof(domain) + signedBytes];
    memcpy(signedMessage, domain, sizeof(domain));
    memcpy(signedMessage + sizeof(domain), &request, signedBytes);
    if (!BootVerifyRtxUpdateSignature(signedMessage, sizeof(signedMessage), request.signature))
        return -13;
    uint8_t zero = 0;
    for (uint8_t byte : request.previous_sha256) zero |= byte;
    if (zero) return -22;   // input names only the candidate
    PresealStagedLoaderLocked(request.candidate_sha256,
                              [](auto operation) { return WithPrivateFeatureEsp(operation); });
    uint8_t previous[32]{};
    const int result = WithPrivateFeatureEsp([&](uint8_t drive, Device* partition) {
        return FatFsPromoteRtxLoader(drive, partition, request.candidate_sha256, previous);
    });
    // Report the old default (and so the backup name) whenever it was read.
    if (!copyOut(arg + __builtin_offsetof(BrookRtxLoaderPromotion, previous_sha256), previous, sizeof(previous)))
        return result ? result : -14;
    return result;
}

#if defined(BROOK_RTX_PAIRING_RUNTIME)
int BootStickReadPairedStatus(BrookPairedStickStatus& status)
{
    auto* caller=ProcessCurrent();
    if(!caller)return -13;
    KMutexLock(&g_lock);
    const int result=ArmLocked(BROOK_BOOT_STICK_RO,caller);
    if(result) {
        KMutexUnlock(&g_lock);
        return result;
    }
    status={};
    status.set=g_stick.set;
    status.trial=g_stick.trial;
    const auto payload=[](const char* path,char* dest) {
        auto* file=VfsOpen(path,VFS_O_STREAM);
        if(!file)return;
        uint8_t set[BROOK_STICK_SET_BYTES+1];
        uint64_t offset=0;
        if(VfsRead(file,set,sizeof(set),&offset)==int(BROOK_STICK_SET_BYTES) && BrookStickSetValid(set))
            memcpy(dest,BrookStickSetPayloadId(set),BROOK_STICK_PAYLOAD_ID_BYTES);
        VfsClose(file);
    };
    payload(BROOK_BOOT_STICK_MOUNT "/SET.BIN",status.root);
    payload(BROOK_BOOT_STICK_MOUNT "/PREV/SET.BIN",status.previous);
    const auto marker=[](const char* path) {
        auto* file=VfsOpen(path,VFS_O_STREAM);
        if(!file)return false;
        VfsClose(file);
        return true;
    };
    if(marker(BROOK_BOOT_STICK_MOUNT "/TRIAL.BIN"))status.markers|=BROOK_PAIRED_STICK_TRIAL_PENDING;
    if(marker(BROOK_BOOT_STICK_MOUNT "/TRIAL.RUN"))status.markers|=BROOK_PAIRED_STICK_TRIAL_RUNNING;
    const int disarmed=DisarmLocked();
    KMutexUnlock(&g_lock);
    return disarmed;
}

void BootStickDrainPairedReceiver(uint64_t incarnation)
{
    KMutexLock(&g_lock);
    if(g_pairedStickOwner && g_pairedStickOwner->incarnation==incarnation)
        (void)DisarmLocked(true);
    KMutexUnlock(&g_lock);
}
#endif

int BootStickIoctl(uint32_t cmd, uint64_t arg, bool (*copyOut)(uint64_t, const void*, uint64_t),
                   bool (*copyIn)(void*, uint64_t, uint64_t))
{
    Process* pairedOwner=nullptr;
    bool confirmRoot=false;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    auto* caller=ProcessCurrent();
    if(DebugBridgeV3PairedHelperImage() && caller && ScopedHelperRemoteOrigin(false,caller->debugRemoteShell,caller->debugJobId) &&
       cmd!=BROOK_IOCTL_BOOT_STICK_STATUS && cmd!=BROOK_IOCTL_BOOT_STICK_CATALOG) {
        auto action=DebugJobStaticHelperAction(*caller);
        if(action==ScopedHelperAction::Denied && DebugJobPairedStickDispatched(*caller))
            action=ScopedHelperAction::Update;
        confirmRoot=action==ScopedHelperAction::Confirm;
        if(!ScopedHelperStickIoctl(action,cmd,arg))return -13;
        pairedOwner=caller;
    }
#endif
    KMutexLock(&g_lock);
    if(pairedOwner && g_armed && g_pairedStickOwner!=pairedOwner &&
       (cmd==BROOK_IOCTL_BOOT_STICK_DISARM || (cmd==BROOK_IOCTL_BOOT_STICK_ARM && arg==BROOK_BOOT_STICK_READBACK))) {
        KMutexUnlock(&g_lock);
        return -13;
    }
    int result = -25;
    if (cmd == BROOK_IOCTL_BOOT_STICK_ARM) {
        result = arg == BROOK_BOOT_STICK_RW && BootStickBootedTrial() && BootModuleFailed() ? -5 :
            arg == BROOK_BOOT_STICK_READBACK ? ReadbackLocked(pairedOwner) :
            (arg == BROOK_BOOT_STICK_RO || arg == BROOK_BOOT_STICK_RW) ? ArmLocked(uint32_t(arg),pairedOwner,confirmRoot) : -22;
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_DISARM) {
        result = DisarmLocked();
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_STORE_OPEN) {
        BrookStoreExtent extent{};
        result = !copyIn(&extent, arg, sizeof(extent)) ? -14 : StoreOpenLocked(extent);
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_STORE_WRITE) {
        BrookStoreWrite w{};
        result = !copyIn(&w, arg, sizeof(w)) ? -14 : StoreWriteLocked(w, copyIn);
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_STORE_HASH) {
        BrookStoreHash h{};
        if (!copyIn(&h, arg, sizeof(h))) result = -14;
        else { result = StoreHashLocked(h); if (!result && !copyOut(arg, &h, sizeof(h))) result = -14; }
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_STORE_CLOSE) {
        result = StoreCloseLocked();
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_FEATURE_STAGE) {
        result = StageRemoteFeature(arg, copyIn);
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_GLASS_KEEP || cmd == BROOK_IOCTL_BOOT_STICK_GLASS_KEEP_ID) {
        uint64_t id=0;
        result = StageRemoteFeature(arg,copyIn,&id);
        if (!result && cmd == BROOK_IOCTL_BOOT_STICK_GLASS_KEEP_ID) result = int(id);
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_LOADER_PROMOTE) {
        result = PromoteRtxLoader(arg, copyIn, copyOut);
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_CATALOG) {
        const BrookBootStickCatalog catalog{g_catalog.id, g_catalog.trial};
        if (!g_enabled || g_catalog.platform != BROOK_BOOT_CATALOG_RTX || g_stick.set != 4) result = -19;
        else result = copyOut(arg, &catalog, sizeof(catalog)) ? 0 : -14;
    } else if (cmd == BROOK_IOCTL_BOOT_STICK_STATUS) {
        BrookBootStickStatus status{};
        status.version = BROOK_BOOT_STICK_READBACK_VERSION; status.armed = g_armed; status.set = g_stick.set; status.trial = g_stick.trial;
        status.last_refusal = g_lastRefusal;
        status.running_location = g_runningLocation;
        __builtin_memcpy(status.partition_guid, g_stick.partitionGuid, 16);
        __builtin_memcpy(status.kernel_sha256, g_stick.kernelSha256, 32);
        __builtin_memcpy(status.initrd_sha256, g_stick.initrdSha256, 32);
        result = g_enabled ? (copyOut(arg, &status, sizeof(status)) ? 0 : -14) : -19;
    }
    KMutexUnlock(&g_lock);
    return result;
}

} // namespace brook
