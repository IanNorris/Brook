#include "volumes.h"
#include "volume_probe.h"

#include "boot_features.h"
#include "boot_status.h"
#include "boot_stick.h"
#include "device.h"
#include "device_storage_policy.h"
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
#include "spinlock.h"
#include "sync/kmutex.h"
#include "usb_system.h"
#include "vfs.h"
#if defined(BROOK_VOLUME_ENCRYPTION)
#include "cryptvol.h"
#endif

namespace brook {
namespace {
constexpr char kFlag[] = "volume-automount";
constexpr char kAllowlist[] = "/etc/brook-volumes-rw";
constexpr char kOptOut[] = "/etc/brook-volumes-ro";
constexpr char kDisabledMarker[] = "/etc/volume-automount-off";
constexpr uint32_t kMaxRecords = 48, kMaxDisks = 48, kMaxParts = 16;
constexpr uint64_t kReadOnlyAttributes = MountReadOnly | MountNoSuid | MountNoDev;
constexpr uint64_t kWritableAttributes = MountNoSuid | MountNoDev;

enum class State : uint8_t { Mounted, Skipped, Failed, Removed, Unmounted };
const char* StateName(State s) {
    switch (s) {
    case State::Mounted: return "mounted";
    case State::Unmounted: return "unmounted";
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
    // USB-system machines: the xHCI volume write window opened for this
    // partition's extent on its disk (length 0 when none is open).
    DeviceWriteWindow window;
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

// /proc/brook_volumes is generated inside open(), which holds VFS locks that a
// mount in progress (holding g_lock) may be waiting for. The reader therefore
// never waits for g_lock: when it is busy it gets the last complete table.
struct TryGuard {
    bool held;
    TryGuard() { if (!g_lockReady) { KMutexInit(&g_lock); g_lockReady = true; } held = KMutexTryLock(&g_lock); }
    ~TryGuard() { if (held) KMutexUnlock(&g_lock); }
};
constexpr uint32_t kSnapshotBytes = 16384;
SpinLock g_snapshotLock;
char g_snapshot[kSnapshotBytes];
uint32_t g_snapshotUsed;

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
            id.multiboot = VolumeFatRootIsMultiboot(head, id.fatRootBytes);
        }
    }
    if (VolumeLabelIsMultiboot(id.label)) id.multiboot = true;
    kfree(head);
    return id;
}

// A small UUID list file (/etc/brook-volumes-rw, /etc/brook-volumes-ro).
struct ListFile {
    char* text = nullptr;
    uint32_t bytes = 0;
    explicit ListFile(const char* path) {
        auto* file = VfsOpen(path, 0);
        if (!file) return;
        VnodeStat stat{};
        if (!VfsStat(file, &stat) && !stat.isDir && stat.size && stat.size <= 4096) {
            text = static_cast<char*>(kmalloc(stat.size));
            uint64_t offset = 0;
            if (text && VfsRead(file, text, stat.size, &offset) == int(stat.size)) bytes = uint32_t(stat.size);
        }
        VfsClose(file);
    }
    ~ListFile() { kfree(text); }
    ListFile(const ListFile&) = delete;
    ListFile& operator=(const ListFile&) = delete;
};

// USB-system machines (the RTX): the xHCI driver refuses every write to USB
// storage outside its own windows, so a read-write stick volume needs a
// per-device volume window over exactly its extent.
bool NeedsVolumeWindow(Device* disk) {
    return UsbSystemRequested() && disk->name && Prefix(disk->name, "usb");
}
// Elsewhere the disk driver itself must admit writes.
bool DriverWritable(Device* disk) {
    const int ro = disk->ops->ioctl ? disk->ops->ioctl(disk, DEVICE_IOCTL_READ_ONLY, nullptr) : -95;
    return ro != 1;
}
bool OpenWindow(Record& r) {
    if (!r.disk || !r.disk->ops->ioctl) return false;
    const int error = r.disk->ops->ioctl(r.disk, DEVICE_IOCTL_USB_VOLUME_WINDOW_OPEN, &r.window);
    if (error) {
        KPrintf("volumes: %s write window refused by %s (%d)\n", r.deviceName, r.diskName, error);
        r.window = {};
        return false;
    }
    return true;
}
void CloseWindow(Record& r) {
    if (!r.window.length) return;
    if (r.disk && r.disk->ops->ioctl) {
        const int error = r.disk->ops->ioctl(r.disk, DEVICE_IOCTL_USB_VOLUME_WINDOW_CLOSE, &r.window);
        if (error) KPrintf("volumes: %s write window close failed (%d)\n", r.deviceName, error);
    }
    r.window = {};
}

// Microsoft GPT partition types anywhere on the disk (reads LBA 1 and the
// entry array; at most 128 entries).
bool DiskHasMicrosoftGpt(Device* disk) {
    if (DeviceBlockSize(disk) != 512 || DeviceBlockCount(disk) < 68) return false;
    auto* header = static_cast<uint8_t*>(kmalloc(512));
    if (!header) return true; // fail closed: treat as Windows
    bool windows = false;
    if (ReadExact(disk, 512, header, 512) && volume_probe::Same(header, "EFI PART", 8)) {
        const uint64_t entriesLba = uint64_t(volume_probe::Le32(header + 72)) |
                                    (uint64_t(volume_probe::Le32(header + 76)) << 32);
        uint32_t count = volume_probe::Le32(header + 80);
        const uint32_t size = volume_probe::Le32(header + 84);
        if (count > 128) count = 128;
        const uint64_t bytes = uint64_t(count) * size;
        if (size >= 128 && size <= 4096 && bytes && bytes <= 128 * 1024 &&
            entriesLba < DeviceBlockCount(disk) && (bytes + 511) / 512 <= DeviceBlockCount(disk) - entriesLba) {
            const uint32_t rounded = uint32_t((bytes + 511) & ~uint64_t(511));
            auto* entries = static_cast<uint8_t*>(kmalloc(rounded));
            if (!entries) windows = true;
            else {
                windows = !ReadExact(disk, entriesLba * 512, entries, rounded) ||
                          VolumeGptHasMicrosoftType(header, entries, uint32_t(bytes));
                kfree(entries);
            }
        }
    }
    kfree(header);
    return windows;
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
    // Reading a removable volume never writes it (no access-time updates).
    Ext2SetDriveNoAtime(uint8_t(slot), true);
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
        if (!r.reason || r.reason[0] == '-') r.reason = r.readWrite ? "read-write" : "read-only";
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
    if (BootStickDiskWithheld(disk)) { skipDisk("claims to be the boot disk, or did not answer at boot"); return; }
    if (DiskHasForeignMount(disk)) { skipDisk("holds a system mount (BROOK.MNT, /boot, /nix)"); return; }
    // Generic installs (the Dell): every physical disk starts behind the
    // generic storage dispatcher, which admits only the checked boot
    // volumes. Only a USB disk unrelated to the pinned boot disk can leave it.
    if (DeviceGenericStorageEnabled() && !DeviceGenericReleaseRemovable(disk)) {
        skipDisk("generic storage: not a removable USB disk");
        return;
    }
    if (!DeviceBlockCount(disk) || DeviceBlockSize(disk) < 512) { skipDisk("no media"); return; }

    // Heap scratch: per-partition identities are too large for a kernel stack.
    struct Scratch {
        Device* parts[kMaxParts];
        VolumeIdentity ids[kMaxParts];
        bool writable[kMaxParts];
        const char* reasons[kMaxParts];
        VolumeExtent extents[kMaxParts];
        VolumeExtent partExtents[kMaxParts];
    };
    auto* scratch = static_cast<Scratch*>(kmalloc(sizeof(Scratch)));
    if (!scratch) { known->scanned = false; return; }
    struct Free { Scratch* p; ~Free() { kfree(p); } } release{scratch};
    auto& parts = scratch->parts;
    auto& ids = scratch->ids;
    auto& writable = scratch->writable;
    auto& extents = scratch->extents;
    auto& reasons = scratch->reasons;
    auto& partExtents = scratch->partExtents;
    for (auto& w : writable) w = false;
    for (auto& reason : reasons) reason = nullptr;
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
    // Disk-wide facts: anything of Windows keeps the whole disk read-only;
    // a multi-boot marker on any volume makes the stick read-only by default.
    bool windowsDisk = DiskHasMicrosoftGpt(disk), multibootDisk = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (ids[i].fs == VolumeFs::Ntfs || ids[i].fs == VolumeFs::BitLocker) windowsDisk = true;
        if (ids[i].multiboot) multibootDisk = true;
    }
    const ListFile allowlist(kAllowlist), optOut(kOptOut);
    const bool windowed = NeedsVolumeWindow(disk);
    const bool driverWritable = windowed || DriverWritable(disk);
    const uint64_t diskBytes = DeviceBlockCount(disk) * DeviceBlockSize(disk);
    uint32_t extentCount = 0;
    for (uint32_t i = 0; i < count; ++i) {
        VolumeWriteInput input{};
        input.fs = ids[i].fs;
        input.unsupported = ids[i].unsupported;
        input.writeBlocked = ids[i].writeBlocked;
        input.allowlisted = VolumeAllowlisted(allowlist.text, allowlist.bytes, ids[i].uuid);
        input.optedOut = VolumeOptedOut(optOut.text, optOut.bytes, ids[i].uuid);
        input.windowsDisk = windowsDisk;
        input.multibootDisk = multibootDisk;
        const auto decision = VolumeDecideWrite(input);
        reasons[i] = decision.reason;
        partExtents[i] = {0, diskBytes};
        if (parts[i] != disk && !PartitionExtent(parts[i], &partExtents[i].start, &partExtents[i].length)) {
            reasons[i] = "partition extent unavailable: read-only";
            continue;
        }
        if (!decision.readWrite) continue;
        if (!driverWritable) {
            reasons[i] = "the disk driver is read-only";
            continue;
        }
        writable[i] = true;
        extents[extentCount++] = partExtents[i];
    }
    // Sort the writable extents (partition tables need not be ordered).
    for (uint32_t i = 1; i < extentCount; ++i)
        for (uint32_t j = i; j && extents[j].start < extents[j - 1].start; --j) {
            const auto t = extents[j]; extents[j] = extents[j - 1]; extents[j - 1] = t;
        }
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
        r->reason = reasons[i];
        // USB-system stick: the driver admits writes only inside the window.
        if (r->readWrite && windowed) {
            r->window = {partExtents[i].start, partExtents[i].length};
            if (!OpenWindow(*r)) { r->readWrite = false; r->reason = "xHCI volume window refused: read-only"; }
        }
        // Each read-only volume is also sealed itself (and through every alias).
        if (!r->readWrite && !DeviceSealReadOnly(parts[i])) {
            r->state = State::Failed;
            r->reason = "volume seal failed (seal table full)";
            continue;
        }
        MountRecord(*r);
        // Failed, or downgraded by the filesystem driver: no window, and the
        // extent left open by the disk seal plan is sealed after all.
        if (writable[i] && (r->state != State::Mounted || !r->readWrite)) {
            CloseWindow(*r);
            r->readWrite = false;
            (void)DeviceSealReadOnly(parts[i]);
        }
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
            CloseWindow(r);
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
    // Generic installs (ImageBootFlavour == GenericInstall, the Dell) run the
    // automounter too: ProcessDisk releases only removable USB disks from the
    // generic storage dispatcher; the internal system disk is never touched.
#if defined(BROOK_SSD_GUARD_CHECK)
    g_enabled = false;
    g_enabledSource = "guard build";
    return;
#endif
    Guard guard;
    ReadPolicy();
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

int VolumesUnmount(const char* path, bool privileged) {
    if (!path || !Prefix(path, "/media/")) return 1;
    Guard guard;
    Record* found = nullptr;
    for (auto& r : g_records)
        if (r.used && r.state == State::Mounted && Equal(r.path, path)) { found = &r; break; }
    // Only volumes this manager mounted from a scan or a hotplug; the RTX boot
    // disk's NTFS (usb-system origin) and boot probes stay root business.
    if (!found || (found->origin != VolumeOrigin::Scan && found->origin != VolumeOrigin::Hotplug))
        return privileged ? 1 : -1;
    Record& r = *found;
    // Not lazy: busy filesystems stay mounted (EBUSY), so no write can still
    // be pending when the window closes. The unmount flushes the filesystem.
    if (!VfsUnmount(r.path)) {
        KPrintf("volumes: %s unmount of %s refused (busy or flush failed)\n", r.deviceName, r.path);
        return -16;
    }
    if (r.window.length) {
        (void)DeviceFlush(r.disk);
        CloseWindow(r);
    }
    // Nothing writes this volume again until it is plugged in again.
    if (r.readWrite) (void)DeviceSealReadOnly(r.device);
    r.state = State::Unmounted;
    r.reason = privileged ? "unmounted" : "unmounted by the desktop user";
    KPrintf("volumes: %s unmounted %s (%s)\n", r.deviceName, r.path, privileged ? "root" : "desktop user");
    return 0;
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
    TryGuard guard;
    if (!guard.held) {
        SpinLockAcquire(&g_snapshotLock);
        used = g_snapshotUsed < capacity - 1 ? g_snapshotUsed : capacity - 1;
        __builtin_memcpy(out, g_snapshot, used);
        SpinLockRelease(&g_snapshotLock);
        out[used] = 0;
        return used;
    }
    put("automount "); put(g_enabled ? "on" : "off"); put(" ("); put(g_enabledSource); put(")");
    put(" hotplug "); put(g_workerStarted ? "on" : "off");
    put(" mounts "); num(g_mounts); put(" removals "); num(g_removals);
    put(" rw-allowlist "); put(kAllowlist); put(" ro-optout "); put(kOptOut); put("\n");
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
    SpinLockAcquire(&g_snapshotLock);
    g_snapshotUsed = used < kSnapshotBytes ? used : kSnapshotBytes;
    __builtin_memcpy(g_snapshot, out, g_snapshotUsed);
    SpinLockRelease(&g_snapshotLock);
    return used;
}

} // namespace brook
