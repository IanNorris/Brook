#include "volumes.h"
#include "volume_probe.h"

#include "boot_features.h"
#include "boot_paths.h"
#include "boot_status.h"
#include "boot_stick.h"
#include "device.h"
#include "ext2_vfs.h"
#include "ext4_vfs.h"
#include "fatfs_glue.h"
#include "fs/ntfs_vfs.h"
#include "gpt.h"
#include "kprintf.h"
#include "live_store.h"
#include "memory/heap.h"
#include "mount_namespace.h"
#include "scheduler.h"
#include "serial.h"
#include "sync/kmutex.h"
#include "usb_system.h"
#include "vfs.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "cryptvol.h"
#endif

namespace brook {
__attribute__((weak)) bool DeviceGenericStorageEnabled();

namespace {
constexpr char kFlag[] = "volume-automount";
constexpr char kAllowlist[] = "/etc/brook-volumes-rw";
constexpr char kDisabledMarker[] = "/etc/volume-automount-off";
constexpr uint32_t kMaxRecords = 48, kMaxDisks = 48, kMaxParts = 16;
constexpr uint64_t kReadOnlyAttributes = MountReadOnly | MountNoSuid | MountNoDev;
constexpr uint64_t kWritableAttributes = MountNoSuid | MountNoDev;

enum class State : uint8_t { Mounted, Skipped, Failed, Removed };
const char* StateName(State s) {
    switch (s) {
    case State::Mounted: return "mounted";
    case State::Skipped: return "skipped";
    case State::Failed: return "failed";
    case State::Removed: return "removed";
    }
    return "?";
}
const char* OriginName(VolumeOrigin o) {
    switch (o) {
    case VolumeOrigin::Scan: return "boot-scan";
    case VolumeOrigin::Hotplug: return "hotplug";
    case VolumeOrigin::BootProbe: return "boot-probe";
    case VolumeOrigin::UsbSystem: return "usb-system";
    }
    return "?";
}

struct Record {
    bool used;
    Device* device;
    Device* disk;
    char deviceName[16], diskName[16];
    VolumeFs fs;
    char label[48], uuid[40];
    char path[72];
    bool readWrite;
    State state;
    VolumeOrigin origin;
    const char* reason;   // static text
    uint64_t bytes;
};
struct DiskRecord { Device* disk; bool gone; bool scanned; };

KMutex g_lock;
bool g_lockReady;
bool g_enabled = true;
const char* g_enabledSource = "default";
bool g_workerStarted;
Record g_records[kMaxRecords];
DiskRecord g_disks[kMaxDisks];
uint32_t g_ownedFatSlots; // FAT drive slots this manager bound at least once
uint64_t g_mounts, g_removals;

struct Guard {
    Guard() { if (!g_lockReady) { KMutexInit(&g_lock); g_lockReady = true; } KMutexLock(&g_lock); }
    ~Guard() { KMutexUnlock(&g_lock); }
};

void Copy(char* out, uint32_t capacity, const char* in) {
    uint32_t i = 0;
    for (; in && in[i] && i + 1 < capacity; ++i) out[i] = in[i];
    out[i] = 0;
}
bool Equal(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
bool Prefix(const char* text, const char* prefix) {
    while (*prefix) if (*text++ != *prefix++) return false;
    return true;
}

Device* DiskOf(Device* device) {
    for (unsigned depth = 0; device && depth < 8; ++depth) {
        Device* parent = PartitionParentDevice(device);
        if (!parent) return device;
        device = parent;
    }
    return nullptr;
}

Record* NewRecord(Device* device, Device* disk, VolumeOrigin origin) {
    Record* slot = nullptr;
    for (auto& r : g_records) if (!r.used) { slot = &r; break; }
    // Full: reuse the oldest record that no longer describes a live mount.
    if (!slot) for (auto& r : g_records) if (r.state != State::Mounted) { slot = &r; break; }
    if (!slot) return nullptr;
    *slot = {};
    slot->used = true;
    slot->device = device;
    slot->disk = disk;
    Copy(slot->deviceName, sizeof(slot->deviceName), device && device->name ? device->name : "?");
    Copy(slot->diskName, sizeof(slot->diskName), disk && disk->name ? disk->name : "?");
    slot->origin = origin;
    slot->state = State::Skipped;
    slot->reason = "-";
    if (device) slot->bytes = DeviceBlockCount(device) * DeviceBlockSize(device);
    return slot;
}
Record* FindRecord(Device* device) {
    for (auto& r : g_records) if (r.used && r.device == device && r.state != State::Removed) return &r;
    return nullptr;
}
DiskRecord* FindDisk(Device* disk) {
    for (auto& d : g_disks) if (d.disk == disk) return &d;
    return nullptr;
}
DiskRecord* AddDisk(Device* disk) {
    if (auto* d = FindDisk(disk)) return d;
    for (auto& d : g_disks) if (!d.disk) { d = {disk, false, false}; return &d; }
    return nullptr;
}

// Another subsystem's published mount lives on this disk (FAT /boot,
// BROOK.MNT ext2, /nix, ...). Our own NTFS instances are recorded.
bool DiskHasForeignMount(Device* disk) {
    const uint32_t count = VfsMountMaxSlots();
    for (uint32_t i = 0; i < count; ++i) {
        const auto snap = VfsMountSnapshotAt(i);
        if (!snap.used) continue;
        Device* backing = nullptr;
        if (Equal(snap.fsType, "fatfs")) backing = FatFsBoundDevice(snap.drive);
        else if (Equal(snap.fsType, "ext2")) backing = Ext2BoundDevice(snap.drive);
        else if (Equal(snap.fsType, "ext4")) backing = Ext4GetDevice(snap.drive);
        else continue; // ntfs instances (ours), tmpfs, procfs, compressed images
        if (!backing) continue;
        bool ours = false;
        for (auto& r : g_records)
            if (r.used && r.state == State::Mounted && r.device == backing &&
                Equal(r.path, snap.mountPoint)) ours = true;
        if (!ours && DiskOf(backing) == disk) return true;
    }
    return false;
}

bool BootDisk(Device* disk) {
    Device* boot = BootStickPartition();
    if (boot && DiskOf(boot) == disk) return true;
    const int index = BootStickDiskIndex();
    if (index >= 0) {
        char name[8];
        BootStickUsbDiskName(unsigned(index), name);
        if (disk->name && Equal(disk->name, name)) return true;
    }
    return false;
}

// NTFS drive numbers for automounts (ntfs_vfs keeps 256; low ones are legacy).
constexpr uint32_t kFirstNtfsDrive = 128, kLastNtfsDrive = 255;
uint32_t g_nextNtfsDrive = kFirstNtfsDrive;
constexpr const char* kPendingNtfs = "pending (boot probe)";

bool ReadExact(Device* device, uint64_t at, void* data, uint32_t bytes) {
    return device->ops->read(device, at, data, bytes) == int(bytes);
}

VolumeIdentity Probe(Device* device) {
    VolumeIdentity id{};
    const uint64_t size = DeviceBlockCount(device) * DeviceBlockSize(device);
    if (size < 4096) return id;
    auto* head = static_cast<uint8_t*>(kmalloc(4096));
    if (!head) return id;
    if (ReadExact(device, 0, head, 4096)) {
        id = VolumeProbe(head, 4096);
        if (VolumeFsIsFat(id.fs) && id.fatRootBytes && id.fatRootSector * 512 + id.fatRootBytes <= size &&
            ReadExact(device, id.fatRootSector * 512, head, id.fatRootBytes)) {
            char root[48];
            if (VolumeFatRootLabel(head, id.fatRootBytes, root, sizeof(root)) && !Equal(root, "NO NAME"))
                Copy(id.label, sizeof(id.label), root);
            id.brookBoot = VolumeFatRootIsBrookBoot(head, id.fatRootBytes);
        }
    }
    kfree(head);
    return id;
}

bool AllowlistedReadWrite(const char* uuid) {
    auto* file = VfsOpen(kAllowlist, 0);
    if (!file) return false;
    VnodeStat stat{};
    bool allowed = false;
    if (!VfsStat(file, &stat) && !stat.isDir && stat.size && stat.size <= 4096) {
        auto* text = static_cast<char*>(kmalloc(stat.size));
        uint64_t offset = 0;
        if (text && VfsRead(file, text, stat.size, &offset) == int(stat.size))
            allowed = VolumeAllowlisted(text, uint32_t(stat.size), uuid);
        kfree(text);
    }
    VfsClose(file);
    return allowed;
}

// The disk driver itself admits writes: never on USB-system machines, where
// every USB mass-storage device is read-only outside the system windows.
bool DriverWritable(Device* disk) {
    if (UsbSystemRequested() && disk->name && Prefix(disk->name, "usb")) return false;
    const int ro = disk->ops->ioctl ? disk->ops->ioctl(disk, DEVICE_IOCTL_READ_ONLY, nullptr) : -95;
    return ro != 1;
}

bool PathTaken(const char* path) {
    for (auto& r : g_records) if (r.used && r.state == State::Mounted && Equal(r.path, path)) return true;
    const uint32_t count = VfsMountMaxSlots();
    for (uint32_t i = 0; i < count; ++i) {
        const auto snap = VfsMountSnapshotAt(i);
        if (snap.used && Equal(snap.mountPoint, path)) return true;
    }
    return false;
}

void ChoosePath(Record& r) {
    char name[48];
    VolumeMediaName(r.label, r.deviceName, name, sizeof(name));
    char path[sizeof(r.path)];
    auto build = [&](const char* leaf) { Copy(path, sizeof(path), "/media/"); Copy(path + 7, sizeof(path) - 7, leaf); };
    VolumeUniqueName(name, sizeof(name), [&](const char* candidate) { build(candidate); return PathTaken(path); });
    build(name);
    Copy(r.path, sizeof(r.path), path);
}

bool MountNtfsRecord(Record& r) {
    // Parse once for the label (CreateMount seals the device read-only first).
    void* instance = nullptr;
    const int error = NtfsCreateInstance(r.device, &instance);
    if (error) {
        r.state = r.fs == VolumeFs::BitLocker ? State::Skipped : State::Failed;
        r.reason = r.fs == VolumeFs::BitLocker || error == -95 ? "encrypted or unsupported NTFS (sealed read-only)"
                                                                : "NTFS volume did not parse (sealed read-only)";
        return false;
    }
    char label[48];
    if (NtfsInstanceLabel(instance, label, sizeof(label)))
        volume_probe::CopyLabel(r.label, sizeof(r.label), reinterpret_cast<const uint8_t*>(label), sizeof(label));
    NtfsDestroyInstance(instance);
    // NTFS drive numbers are never reused: a VFS backing that outlives a lazy
    // detach is keyed by (ops, drive) and must not match a later device.
    if (g_nextNtfsDrive > kLastNtfsDrive) { r.state = State::Failed; r.reason = "NTFS drive numbers exhausted"; return false; }
    const uint8_t drive = uint8_t(g_nextNtfsDrive++);
    if (!NtfsBindDrive(drive, r.device)) { r.state = State::Failed; r.reason = "NTFS drive slot busy"; return false; }
    ChoosePath(r);
    if (!VfsMountConfigured(r.path, "ntfs", drive, kReadOnlyAttributes)) {
        r.state = State::Failed;
        r.reason = "NTFS mount failed (device stays sealed read-only)";
        return false;
    }
    return true;
}

bool MountFatRecord(Record& r) {
    FatFsReleaseIdleBinding(r.device);
    int slot = -1;
    for (uint8_t i = 1; i < FF_VOLUMES && slot < 0; ++i) {
        const bool free = !FatFsBoundDevice(i) || (g_ownedFatSlots & (1u << i));
        if (!free) continue;
        const bool bound = r.readWrite ? FatFsBindDrive(i, r.device) : FatFsBindBootReadOnlyDrive(i, r.device);
        if (bound) slot = i; // fails while a previous (lazily detached) mount still holds it
    }
    if (slot < 0) { r.state = State::Failed; r.reason = "no free FAT drive slot"; return false; }
    g_ownedFatSlots |= 1u << slot;
    if (r.readWrite && FatFsDriveReadOnly(uint8_t(slot))) r.readWrite = false;
    ChoosePath(r);
    if (!VfsMountConfigured(r.path, "fatfs", uint8_t(slot), r.readWrite ? kWritableAttributes : kReadOnlyAttributes)) {
        r.state = State::Failed;
        r.reason = "FAT mount failed";
        return false;
    }
    return true;
}

bool MountExt2Record(Record& r) {
    int slot = -1;
    for (uint8_t i = 1; i < 16 && slot < 0; ++i) if (Ext2BoundDevice(i) == r.device) slot = i;
    for (uint8_t i = 1; i < 16 && slot < 0; ++i) if (Ext2DriveAvailable(i) && Ext2BindDevice(i, r.device)) slot = i;
    if (slot < 0) { r.state = State::Failed; r.reason = "no free ext2 drive slot"; return false; }
    ChoosePath(r);
    if (!VfsMountConfigured(r.path, "ext2", uint8_t(slot), r.readWrite ? kWritableAttributes : kReadOnlyAttributes)) {
        r.state = State::Failed;
        r.reason = "ext2 mount failed";
        return false;
    }
    return true;
}

bool MountRecord(Record& r) {
    bool ok = false;
    if (r.fs == VolumeFs::Ntfs || r.fs == VolumeFs::BitLocker) ok = MountNtfsRecord(r);
    else if (VolumeFsIsFat(r.fs)) ok = MountFatRecord(r);
    else if (r.fs == VolumeFs::Ext2 || r.fs == VolumeFs::Ext3) ok = MountExt2Record(r);
    if (ok) {
        r.state = State::Mounted;
        r.reason = r.readWrite ? "read-write (allowlisted)" : r.fs == VolumeFs::Ntfs ? "NTFS is read-only" : "read-only default";
        ++g_mounts;
        KPrintf("volumes: %s (%s \"%s\" %s) mounted %s at %s [%s]\n", r.deviceName, VolumeFsName(r.fs), r.label,
                r.uuid[0] ? r.uuid : "-", r.readWrite ? "read-write" : "read-only", r.path, OriginName(r.origin));
    } else {
        KPrintf("volumes: %s (%s) not mounted: %s\n", r.deviceName, VolumeFsName(r.fs), r.reason);
    }
    return ok;
}

// The candidate volumes of a disk: its registered partitions, or the whole
// disk when it carries a filesystem directly (superfloppy sticks).
uint32_t Candidates(Device* disk, Device** out, uint32_t capacity) {
    uint32_t count = 0;
    char name[20];
    uint32_t base = 0;
    while (disk->name[base] && base < 10) { name[base] = disk->name[base]; ++base; }
    auto collect = [&]() {
        count = 0;
        for (uint32_t n = 1; n <= GPT_MAX_PARTITIONS && count < capacity; ++n) {
            uint32_t at = base;
            name[at++] = 'p';
            if (n >= 10) name[at++] = char('0' + n / 10);
            name[at++] = char('0' + n % 10);
            name[at] = 0;
            Device* part = DeviceFind(name);
            if (part && PartitionParentDevice(part) == disk) out[count++] = part;
        }
    };
    collect();
    if (count) return count;
    if (GptProbeDevice(disk, true)) { collect(); if (count) return count; }
    // A filesystem at sector 0 wins over an MBR-looking table in its boot code.
    const VolumeIdentity whole = Probe(disk);
    if (whole.fs != VolumeFs::Unknown) { out[0] = disk; return 1; }
    if (MbrProbeDevice(disk)) collect();
    return count;
}

void ProcessDisk(Device* disk, VolumeOrigin origin) {
    DiskRecord* known = AddDisk(disk);
    if (!known || known->scanned) return;
    known->scanned = true;
    auto skipDisk = [&](const char* reason) {
        if (Record* r = NewRecord(disk, disk, origin)) { r->state = State::Skipped; r->reason = reason; }
        KPrintf("volumes: %s skipped: %s\n", disk->name, reason);
    };
    if (BootDisk(disk)) { skipDisk("boot disk (managed by the boot/USB-system code)"); return; }
    if (DiskHasForeignMount(disk)) { skipDisk("holds a system mount (BROOK.MNT, /boot, /nix)"); return; }
    if (!DeviceBlockCount(disk) || DeviceBlockSize(disk) < 512) { skipDisk("no media"); return; }

    // Heap scratch: per-partition identities are too large for a kernel stack.
    struct Scratch {
        Device* parts[kMaxParts];
        VolumeIdentity ids[kMaxParts];
        bool writable[kMaxParts];
        VolumeExtent extents[kMaxParts];
    };
    auto* scratch = static_cast<Scratch*>(kmalloc(sizeof(Scratch)));
    if (!scratch) { known->scanned = false; return; }
    struct Free { Scratch* p; ~Free() { kfree(p); } } release{scratch};
    auto& parts = scratch->parts;
    auto& ids = scratch->ids;
    auto& writable = scratch->writable;
    auto& extents = scratch->extents;
    for (auto& w : writable) w = false;
    const uint32_t count = Candidates(disk, parts, kMaxParts);
    KPrintf("volumes: %s: %u volume(s) [%s]\n", disk->name, count, OriginName(origin));
    for (uint32_t i = 0; i < count; ++i) {
        ids[i] = Probe(parts[i]);
#if defined(BROOK_VOLUME_ENCRYPTION)
        if (ids[i].fs == VolumeFs::Brkvol) { skipDisk("holds an encrypted BRKVOL1 volume (cryptvol)"); return; }
#endif
        if (ids[i].fs == VolumeFs::Brkvol || ids[i].fs == VolumeFs::Luks) { skipDisk("holds an encrypted volume"); return; }
        if (parts[i] != disk && LiveStoreIsStorePartition(parts[i])) { skipDisk("holds the live store"); return; }
        // Even when the loader handed over no stick record (BootDisk): never
        // seal or mount a disk carrying a Brook boot set (updates write there).
        if (ids[i].brookBoot) { skipDisk("Brook boot medium (BROOK.CFG/KERNEL in a FAT root)"); return; }
    }
    if (!count) {
        skipDisk("no partitions or recognized filesystem");
        // Seal anyway: nothing on this disk is ours to write.
        const DeviceWriteWindow all{0, DeviceBlockCount(disk) * DeviceBlockSize(disk)};
        (void)DeviceSealRanges(disk, &all, 1);
        return;
    }
    // Read-write candidates: allowlisted FAT/ext2/ext3 on a writable driver.
    const bool driverWritable = DriverWritable(disk);
    uint32_t extentCount = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto fs = ids[i].fs;
        if (ids[i].unsupported || !(VolumeFsIsFat(fs) || fs == VolumeFs::Ext2 || fs == VolumeFs::Ext3)) continue;
        if (!AllowlistedReadWrite(ids[i].uuid)) continue;
        if (!driverWritable) {
            KPrintf("volumes: %s %s is allowlisted read-write but the disk driver is read-only\n", parts[i]->name, ids[i].uuid);
            continue;
        }
        uint64_t start = 0, length = DeviceBlockCount(disk) * DeviceBlockSize(disk);
        if (parts[i] != disk && !PartitionExtent(parts[i], &start, &length)) continue;
        writable[i] = true;
        extents[extentCount++] = {start, length};
    }
    // Sort the writable extents (partition tables need not be ordered).
    for (uint32_t i = 1; i < extentCount; ++i)
        for (uint32_t j = i; j && extents[j].start < extents[j - 1].start; --j) {
            const auto t = extents[j]; extents[j] = extents[j - 1]; extents[j - 1] = t;
        }
    const uint64_t diskBytes = DeviceBlockCount(disk) * DeviceBlockSize(disk);
    auto plan = VolumePlanDiskSeal(diskBytes, extents, extentCount);
    bool sealed = false;
    if (plan.valid && plan.count) {
        DeviceWriteWindow ranges[VolumeSealPlan::MaxRanges];
        for (unsigned i = 0; i < plan.count; ++i) ranges[i] = {plan.ranges[i].start, plan.ranges[i].length};
        sealed = DeviceSealRanges(disk, ranges, plan.count);
    } else if (plan.valid) sealed = true; // one whole-disk read-write filesystem
    if (!sealed) {
        // Fall back to everything read-only behind a whole-disk seal.
        for (auto& w : writable) w = false;
        const DeviceWriteWindow all{0, diskBytes};
        sealed = DeviceSealRanges(disk, &all, 1);
    }
    if (!sealed) { skipDisk("block-layer seal unavailable (seal table full); not mounted"); return; }

    for (uint32_t i = 0; i < count; ++i) {
        if (FindRecord(parts[i])) continue; // e.g. NTFS mounted by the boot probe
        Record* r = NewRecord(parts[i], disk, origin);
        if (!r) { KPrintf("volumes: record table full; %s ignored\n", parts[i]->name); continue; }
        r->fs = ids[i].fs;
        Copy(r->label, sizeof(r->label), ids[i].label);
        Copy(r->uuid, sizeof(r->uuid), ids[i].uuid);
        if (ids[i].fs == VolumeFs::Unknown) { r->reason = "no recognized filesystem"; continue; }
        if (ids[i].unsupported && ids[i].fs != VolumeFs::BitLocker) { r->reason = ids[i].unsupported; continue; }
        r->readWrite = writable[i];
        // Each read-only volume is also sealed itself (and through every alias).
        if (!r->readWrite && !DeviceSealReadOnly(parts[i])) {
            r->state = State::Failed;
            r->reason = "volume seal failed (seal table full)";
            continue;
        }
        MountRecord(*r);
    }
}

// Whole disks by name: <prefix><digits> (partitions are <disk>p<N>).
bool DiskName(const char* name, const char* prefix) {
    if (!name || !Prefix(name, prefix)) return false;
    const char* digits = name;
    while (*prefix) { ++digits; ++prefix; }
    if (!*digits) return false;
    for (; *digits; ++digits) if (*digits < '0' || *digits > '9') return false;
    return true;
}

struct ScanContext { Device* disks[kMaxDisks]; uint32_t count; Device* internal[8]; uint32_t internalCount; };
// Runs under the device registry spinlock: names only, no device calls
// (PartitionParentDevice/DeviceIsRegistered would take the same lock).
bool CollectDisk(Device* dev, void* raw) {
    auto& ctx = *static_cast<ScanContext*>(raw);
    if (!dev || !dev->name) return true;
    if (DiskName(dev->name, "usb") || DiskName(dev->name, "virtio")) {
        if (ctx.count < kMaxDisks) ctx.disks[ctx.count++] = dev;
    } else if ((DiskName(dev->name, "ahci") || DiskName(dev->name, "nvme")) && ctx.internalCount < 8) {
        ctx.internal[ctx.internalCount++] = dev;
    }
    return true;
}

void ScanAll(VolumeOrigin origin) {
    ScanContext ctx{};
    DeviceIterate(DeviceType::Block, CollectDisk, &ctx);
    for (uint32_t i = 0; i < ctx.internalCount; ++i) {
        if (PartitionParentDevice(ctx.internal[i])) continue;
        DiskRecord* d = AddDisk(ctx.internal[i]);
        if (!d || d->scanned) continue;
        d->scanned = true;
        if (Record* r = NewRecord(ctx.internal[i], ctx.internal[i], origin)) r->reason = "internal disk (never automounted)";
    }
    for (uint32_t i = 0; i < ctx.count; ++i) {
        if (PartitionParentDevice(ctx.disks[i])) continue;
        DiskRecord* d = FindDisk(ctx.disks[i]);
        if (d && (d->scanned || d->gone)) continue;
        ProcessDisk(ctx.disks[i], origin);
    }
}

bool DiskGone(Device* disk) {
    if (!disk->name || !Prefix(disk->name, "usb") || !disk->ops->ioctl) return false;
    return disk->ops->ioctl(disk, DEVICE_IOCTL_WRITE_FENCED, nullptr) > 0;
}

void CheckRemovals() {
    for (auto& d : g_disks) {
        if (!d.disk || d.gone || !DiskGone(d.disk)) continue;
        d.gone = true;
        KPrintf("volumes: %s removed\n", d.disk->name);
        for (auto& r : g_records) {
            if (!r.used || r.disk != d.disk || r.origin == VolumeOrigin::UsbSystem) continue;
            if (r.state == State::Mounted) {
                // Lazy: open files keep the detached mount until closed; their
                // I/O fails because the device is gone.
                const int error = VfsDetachPath(r.path);
                KPrintf("volumes: %s detached %s (lazy unmount%s, %d)\n", r.deviceName, r.path,
                        error ? " FAILED" : "", error);
                ++g_removals;
            }
            r.state = State::Removed;
            r.reason = "device removed";
        }
    }
}

void HotplugWorker(void*) {
    for (;;) {
        SchedulerSleepMs(1000);
        Guard guard;
        CheckRemovals();
        if (g_enabled) ScanAll(VolumeOrigin::Hotplug);
    }
}

void ReadPolicy() {
    const auto request = BootFeatureOverride(kFlag);
    if (request.data) {
        BootFeatureApplied(kFlag);
        g_enabled = !features::Matches(request, "off");
        g_enabledSource = "feature flag";
    }
    if (auto* marker = VfsOpen(kDisabledMarker, 0)) {
        VfsClose(marker);
        g_enabled = false;
        g_enabledSource = kDisabledMarker;
    }
}
} // namespace

bool VolumesMountNtfs(Device* device, VolumeOrigin origin) {
    if (!device) return false;
    Guard guard;
    if (FindRecord(device)) return false;
    Record* r = NewRecord(device, DiskOf(device), origin);
    if (!r) return false;
    const auto id = Probe(device);
    r->fs = id.fs == VolumeFs::BitLocker ? VolumeFs::BitLocker : VolumeFs::Ntfs;
    Copy(r->uuid, sizeof(r->uuid), id.uuid);
    if (origin == VolumeOrigin::BootProbe) {
        // Virtio probing runs before the root filesystem exists. Seal now and
        // mount in VolumesBootScan (NTFS is mounted whatever the flag says).
        if (!DeviceSealReadOnly(device)) { r->state = State::Failed; r->reason = "volume seal failed (seal table full)"; return false; }
        r->reason = kPendingNtfs;
        KPrintf("volumes: %s NTFS sealed read-only; mount deferred to the boot scan\n", r->deviceName);
        return true;
    }
    return MountRecord(*r);
}

void VolumesBootScan() {
    // The image flavour (boot_paths.h) rather than a new BROOK_GENERIC_INSTALL
    // gate (scripts/check_machine_gates.py ratchet).
#if defined(BROOK_SSD_GUARD_CHECK)
    constexpr bool kNoAutomount = true;
#else
    constexpr bool kNoAutomount = ImageBootFlavour == BootFlavour::GenericInstall;
#endif
    if (kNoAutomount) {
        g_enabled = false;
        g_enabledSource = "generic install / guard build";
        return;
    }
    Guard guard;
    ReadPolicy();
    if (DeviceGenericStorageEnabled && DeviceGenericStorageEnabled()) {
        g_enabled = false;
        g_enabledSource = "generic storage policy";
    }
    KPrintf("volumes: automount %s (%s)\n", g_enabled ? "on" : "off", g_enabledSource);
    for (auto& r : g_records)
        if (r.used && r.state == State::Skipped && r.reason == kPendingNtfs) MountRecord(r);
    if (!g_enabled) return;
    ScanAll(VolumeOrigin::Scan);
    if (!g_workerStarted) {
        g_workerStarted = KernelWorkerStart("volumes", HotplugWorker, nullptr);
        if (!g_workerStarted) KPrintf("volumes: hotplug worker unavailable\n");
    }
}

bool VolumesMountPath(Device* device, char* out, uint32_t capacity) {
    if (!out || !capacity) return false;
    Guard guard;
    for (auto& r : g_records)
        if (r.used && r.device == device && r.state == State::Mounted) { Copy(out, capacity, r.path); return true; }
    out[0] = 0;
    return false;
}

uint32_t VolumesFormat(char* out, uint32_t capacity) {
    if (!out || !capacity) return 0;
    uint32_t used = 0;
    auto put = [&](const char* text) { while (text && *text && used + 1 < capacity) out[used++] = *text++; };
    auto num = [&](uint64_t v) { char d[21]; int n = 0; do { d[n++] = char('0' + v % 10); v /= 10; } while (v); while (n) { char c[2] = {d[--n], 0}; put(c); } };
    Guard guard;
    put("automount "); put(g_enabled ? "on" : "off"); put(" ("); put(g_enabledSource); put(")");
    put(" hotplug "); put(g_workerStarted ? "on" : "off");
    put(" mounts "); num(g_mounts); put(" removals "); num(g_removals);
    put(" rw-allowlist "); put(kAllowlist); put("\n");
    put("device\tdisk\tfs\tlabel\tuuid\tsize_mib\tmode\tstate\tpath\torigin\treason\n");
    for (auto& r : g_records) {
        if (!r.used) continue;
        put(r.deviceName); put("\t"); put(r.diskName); put("\t"); put(VolumeFsName(r.fs)); put("\t\"");
        put(r.label); put("\"\t"); put(r.uuid[0] ? r.uuid : "-"); put("\t"); num(r.bytes >> 20); put("\t");
        put(r.state == State::Mounted ? (r.readWrite ? "rw" : "ro") : "-"); put("\t"); put(StateName(r.state));
        put("\t"); put(r.path[0] ? r.path : "-"); put("\t"); put(OriginName(r.origin)); put("\t");
        put(r.reason ? r.reason : "-"); put("\n");
    }
    out[used] = 0;
    return used;
}

} // namespace brook
