#include "device_storage_policy.h"
#include "ahci_readonly.h"
#include "boot_timing_runtime.h"
#include "boot_protocol/boot_protocol.h"
#include "generic_storage_boot.h"
#include "block_write_leases.h"
#include "process.h"
#include "vfs.h"
#include "large_ext2_geometry.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {
using namespace brook;
using namespace brook::install_boot;

unsigned reads = 0, writes = 0, ioctls = 0;
unsigned markerWrites = 0, markerFlushes = 0;
bool markerFault = false, flushFault = false;
bool liveTest = false, badReadback = false;
uint8_t superblock[1024]{};
uint8_t descriptors[32]{};
constexpr uint64_t DiskDataStart = 228 * 512;
void Put32(uint8_t* at, uint32_t value) {
    for (unsigned byte = 0; byte < 4; ++byte) at[byte] = (value >> (byte * 8)) & 0xff;
}
void InitExt2() {
    Put32(superblock, 32);
    Put32(superblock + 4, 16);
    Put32(superblock + 24, 2); Put32(superblock + 28, 2);
    Put32(superblock + 32, 32768); Put32(superblock + 36, 32768); Put32(superblock + 40, 32);
    Put32(superblock + 56, 0x0001ef53); Put32(superblock + 76, 1);
    Put32(superblock + 84, 11); Put32(superblock + 88, 128);
    Put32(superblock + 96, 2); Put32(superblock + 100, 3);
    superblock[104] = 17;
    Put32(descriptors, 2); Put32(descriptors + 4, 3); Put32(descriptors + 8, 4);
}
uint64_t last = 0;
Device* changedDriver = nullptr;
// Runs once inside the next driver read, while that generic I/O is in flight.
void (*duringRead)() = nullptr;
Device* hotplugDevice = nullptr;
bool hotplugRegistered = false;
uint64_t hotplugEpoch = 0;
void RegisterHotplugDuringRead();

int Read(Device* dev, uint64_t offset, void* output, uint64_t bytes)
{
    ++reads;
    if (auto hook = duringRead) {
        duringRead = nullptr;
        hook();
    }
    changedDriver = dev;
    last = offset;
    if (liveTest && offset == DiskDataStart + 1024 && bytes == sizeof(superblock)) {
        std::memcpy(output, superblock, bytes);
        if (badReadback) static_cast<uint8_t*>(output)[104] ^= 1;
    } else if (liveTest && offset == DiskDataStart + 4096 && bytes == sizeof(descriptors))
        std::memcpy(output, descriptors, bytes);
    else std::memset(output, 0x27, bytes);
    return static_cast<int>(bytes);
}
int Write(Device* dev, uint64_t offset, const void*, uint64_t bytes)
{
    ++writes;
    changedDriver = dev;
    last = offset;
    return static_cast<int>(bytes);
}
int Control(Device*, uint32_t command, void* data)
{
    ++ioctls;
    if (command == DEVICE_IOCTL_USB_TAGGED_READ && data) {
        last = static_cast<UsbTaggedRead*>(data)->offset;
        return static_cast<int>(static_cast<UsbTaggedRead*>(data)->bytes);
    }
    return 0;
}
int MustNotDispatch(Device*, uint64_t, void*, uint64_t)
{
    assert(false && "legacy partition callback recursed");
    return -1;
}
const BlockDeviceOps PhysicalOps{Read, Write, Control, nullptr,
    [](Device*) -> uint64_t { return 1024; }, [](Device*) -> uint32_t { return 512; }};
const BlockDeviceOps AliasOps{MustNotDispatch, nullptr, nullptr, nullptr, nullptr, nullptr};
const DeviceOps* AsOps(const BlockDeviceOps& ops) { return reinterpret_cast<const DeviceOps*>(&ops); }
Device parent{AsOps(PhysicalOps), "test-medium", DeviceType::Block, nullptr};
Device esp{AsOps(AliasOps), "test-esp", DeviceType::Block, nullptr};
Device data{AsOps(AliasOps), "test-data", DeviceType::Block, nullptr};
Device denied{AsOps(AliasOps), "test-denied", DeviceType::Block, nullptr};
Device mismatch{AsOps(AliasOps), "test-forged-partition", DeviceType::Block, nullptr};
Device volatileBlock{AsOps(PhysicalOps), "test-memory-backed", DeviceType::Block, nullptr};

PartUuid Id(uint8_t x) { return {{x}}; }
constexpr uint64_t Generation = 7, Sector = 512;
constexpr uint64_t EspStart = 128 * Sector, EspBytes = 100 * Sector;
BootInstallStorage espAnchor{};
BootInstallVolumes espVolumes{};
BootInstallAccess espAccess{};
BootInstallPolicy espPolicy{};
Device* espParent = nullptr;
uint32_t espFlags = 0, espPhysical = 512;
unsigned espWrites = 0, espFlushes = 0;
uint64_t activeEspWriter = 0, activeEspEpoch = 0;

}

namespace brook {
bool RamdiskUsesMemoryBacking(const Device* device) { return device == &volatileBlock; }
bool ModuleRetainAddresses(const uintptr_t*, uint32_t) { return true; }
extern "C" void SerialPuts(const char*) {}
extern "C" void SerialPrintf(const char*, ...) {}
static Process checker{};
static thread_local uintptr_t caller = reinterpret_cast<uintptr_t>(&checker);
Process* ProcessCurrent() { return reinterpret_cast<Process*>(caller); }
uint32_t BootTimingHandoffFlags() { return espFlags; }
bool BootTimingHandoffInstallStorage(BootInstallStorage* out) { *out = espAnchor; return espAnchor.version; }
bool BootTimingHandoffInstallVolumes(BootInstallVolumes* out) { *out = espVolumes; return espVolumes.version; }
bool BootTimingHandoffInstallAccess(BootInstallAccess* out) { *out = espAccess; return espAccess.version; }
bool BootTimingHandoffInstallPolicy(BootInstallPolicy* out) { *out = espPolicy; return espPolicy.version; }
Device* AhciGenericBootParent(const BootInstallStorage&) { return espParent; }
AhciReadOnlyStatus AhciReadOnlyGetStatus(AhciPortRegisters*) {
    AhciReadOnlyStatus info{};
    info.ready = true;
    info.logicalSectorBytes = 512;
    info.physicalSectorBytes = espPhysical;
    info.sectors = 1024;
    return info;
}
int AhciGenericDataWrite(const GenericAhciWriteScope& scope, uint64_t offset, const void* bytes, uint64_t n) {
    if (scope.Bytes().start == EspStart) {
        assert(scope.Parent() == &parent && scope.Bytes().length == EspBytes);
        assert(offset >= EspStart && offset + n <= EspStart + EspBytes && n == Sector);
        assert(!DeviceCloseWrites());
        assert(!DeviceEndGenericEspWriter(&esp, activeEspWriter));
        assert(!DeviceBeginGenericEspWriter(&esp, activeEspEpoch));
        assert(DeviceFlushGenericEsp(&esp, activeEspWriter) == -30);
        ++espWrites;
        return int(n);
    }
    ++markerWrites;
    if (liveTest) {
        assert(scope.Parent() == &parent && scope.Bytes().start == DiskDataStart && scope.Bytes().length == 65536);
        if (offset == DiskDataStart + 1082 && n == 2) {
            std::memcpy(superblock + 58, bytes, 2);
            if (superblock[58] == 1 && markerFault) badReadback = true;
        } else {
            assert(offset == DiskDataStart + 8192 && n == 1);
        }
        assert(!DeviceCloseWrites());
        return static_cast<int>(n);
    }
    assert(scope.Parent() == &parent && scope.Bytes().start == 228 * Sector && scope.Bytes().length == 100 * Sector);
    assert(offset == scope.Bytes().start + 1082 && n == 2);
    assert(static_cast<const char*>(bytes)[0] == 0 && static_cast<const char*>(bytes)[1] == 0);
    assert(!DeviceCloseWrites());
    return markerFault ? 1 : 2;
}
int AhciGenericDataFlush(const GenericAhciWriteScope& scope) {
    if (scope.Bytes().start == EspStart) {
        assert(scope.Parent() == &parent && scope.Bytes().length == EspBytes);
        assert(!DeviceCloseWrites());
        ++espFlushes;
        return flushFault ? -5 : 0;
    }
    ++markerFlushes;
    if (liveTest) {
        assert(scope.Parent() == &parent && scope.Bytes().start == DiskDataStart && scope.Bytes().length == 65536);
        assert(!DeviceCloseWrites());
        return flushFault ? -5 : 0;
    }
    assert(scope.Parent() == &parent && scope.Bytes().start == 228 * Sector && scope.Bytes().length == 100 * Sector);
    assert(!DeviceCloseWrites());
    return flushFault ? -5 : 0;
}
}

namespace {
void RegisterHotplugDuringRead()
{
    using namespace brook;
    const auto before = DeviceGenericInventoryEpoch();
    hotplugRegistered = DeviceRegister(hotplugDevice);
    hotplugEpoch = DeviceGenericInventoryEpoch();
    // The device is published, but the inventory change waits for this read.
    assert(hotplugEpoch == before && DeviceFind(hotplugDevice->name) == hotplugDevice);
    assert(!DeviceUnregister(hotplugDevice));
    char byte = 0;
    assert(hotplugDevice->ops->read(hotplugDevice, 0, &byte, 1) == -13);
}
}

namespace brook {
// The VFS test separately drives the locked detach that owns this ticket.
GenericProfileRetire RetireCheckedProfileLocked(Device* device, uint8_t, uint64_t publication) {
    return DeviceFinishCheckedGenericProfileRetirement({device, publication})
        ? GenericProfileRetire::Retired : GenericProfileRetire::AdmissionLost;
}
}

static void TestEspWriter(uint64_t epoch, const BootInstallVolumes& boot)
{
    using namespace brook;
    espAnchor.version = BootInstallStorageVersion;
    espAnchor.size = sizeof(espAnchor);
    espAnchor.flags = BootInstallStorageSata;
    espAnchor.espStartLba = boot.espStartLba;
    espAnchor.espSectors = boot.espSectors;
    espAnchor.espBlockSize = boot.espBlockSize;
    espAnchor.espPartitionNumber = boot.espPartitionNumber;
    std::memcpy(espAnchor.espPartUuid, boot.espPartUuid, sizeof(espAnchor.espPartUuid));
    espVolumes = boot;
    espAccess.version = BootInstallAccessVersion;
    espAccess.size = sizeof(espAccess);
    espPolicy.version = BootInstallPolicyVersion;
    espPolicy.size = sizeof(espPolicy);
    espPolicy.scheduler = BootInstallScheduler::Eevdf;
    espParent = &parent;
    espFlags = BootTimingValid | BootTimingInstallVolumes | BootTimingInstallPolicy |
               BootTimingInstallAccess | BootTimingInstallStorage; // frozen normal handoff
    assert(DeviceGenericEspAlias(epoch) == &esp);
    assert(!DeviceGenericEspAlias(epoch - 1));
    assert(!DeviceBeginGenericEspWriter(&data, epoch));
    assert(!DeviceBeginGenericEspWriter(&esp, epoch - 1));
    espFlags |= BootTimingRecovery;
    assert(!DeviceBeginGenericEspWriter(&esp, epoch));
    espFlags &= ~BootTimingRecovery;
    const auto version = espPolicy.version;
    espPolicy.version = 0;
    assert(!DeviceBeginGenericEspWriter(&esp, epoch));
    espPolicy.version = version;
    ++espAnchor.espStartLba;
    ++espVolumes.espStartLba;
    assert(!DeviceBeginGenericEspWriter(&esp, epoch));
    --espAnchor.espStartLba;
    --espVolumes.espStartLba;
    espParent = &data;
    assert(!DeviceBeginGenericEspWriter(&esp, epoch));
    espParent = &parent;
    espPhysical = 4096;
    assert(!DeviceBeginGenericEspWriter(&esp, epoch)); // extent ends mid-physical sector
    espPhysical = Sector;
    assert(DeviceCloseWrites());
    assert(!DeviceBeginGenericEspWriter(&esp, epoch)); // includes final-sync owner
    assert(DeviceReopenWrites());

    char buffer[Sector]{};
    activeEspEpoch = epoch;
    const auto writer = DeviceBeginGenericEspWriter(&esp, epoch);
    activeEspWriter = writer;
    assert(writer && !DeviceBeginGenericEspWriter(&esp, epoch));
    assert(!DeviceUnregister(&esp) && !DeviceCloseWrites());
    assert(DeviceWrite(&esp, 0, buffer, sizeof(buffer)) == -30);
    assert(DeviceWrite(&data, 0, buffer, sizeof(buffer)) == -30);
    assert(data.ops->read(&data, 0, buffer, sizeof(buffer)) == sizeof(buffer));
    assert(DeviceWriteGenericEsp(&esp, writer, 1, buffer, sizeof(buffer)) == -22);
    assert(DeviceWriteGenericEsp(&esp, writer, 0, buffer, sizeof(buffer) - 1) == -22);
    assert(DeviceWriteGenericEsp(&esp, writer, EspBytes, buffer, sizeof(buffer)) == -30);
    assert(DeviceWriteGenericEsp(&data, writer, 0, buffer, sizeof(buffer)) == -30);
    Process other{};
    other.incarnation = checker.incarnation + 1;
    std::thread contender([&] {
        caller = reinterpret_cast<uintptr_t>(&other);
        assert(!DeviceOwnsGenericEspWriter(&esp, writer));
        assert(!DeviceBeginGenericEspWriter(&esp, epoch));
        assert(!DeviceEndGenericEspWriter(&esp, writer));
        assert(DeviceWriteGenericEsp(&esp, writer, 0, buffer, sizeof(buffer)) == -30);
        assert(DeviceFlushGenericEsp(&esp, writer) == -30);
    });
    contender.join();
    assert(DeviceOwnsGenericEspWriter(&esp, writer));
    ++checker.incarnation;
    assert(DeviceFlushGenericEsp(&esp, writer) == -30);
    assert(!DeviceEndGenericEspWriter(&esp, writer));
    --checker.incarnation;
    assert(DeviceWriteGenericEsp(&esp, writer, EspBytes - Sector, buffer, Sector) == Sector);
    flushFault = true;
    assert(DeviceFlushGenericEsp(&esp, writer) == -5);
    flushFault = false;
    assert(DeviceFlushGenericEsp(&esp, writer) == 0);
    assert(DeviceEndGenericEspWriter(&esp, writer));
    assert(!DeviceEndGenericEspWriter(&esp, writer));
    const auto next = DeviceBeginGenericEspWriter(&esp, epoch);
    assert(next && next != writer);
    assert(DeviceFlushGenericEsp(&esp, writer) == -30);
    assert(DeviceEndGenericEspWriter(&esp, next));
    Device usb{AsOps(PhysicalOps), "hotplug-usb", DeviceType::Block, nullptr};
    Device usbEsp{AsOps(AliasOps), "hotplug-usb-esp", DeviceType::Block, nullptr};
    assert(DeviceRegister(&usb));
    // A foreign disk with an identical ESP layout cannot replace the boot ESP.
    assert(DeviceRegisterGptAlias(&usbEsp, {&usb, 1, Id(1), {EspStart, EspBytes}}));
    const auto plugged = DeviceGenericInventoryEpoch();
    assert(plugged != epoch);
    assert(!DeviceGenericEspAlias(epoch) && !DeviceBeginGenericEspWriter(&esp, epoch));
    assert(DeviceGenericEspAlias(plugged) == &esp);
    assert(!DeviceBeginGenericEspWriter(&usbEsp, plugged));
    activeEspEpoch = plugged;
    activeEspWriter = DeviceBeginGenericEspWriter(&esp, plugged);
    assert(activeEspWriter && DeviceOwnsGenericEspWriter(&esp, activeEspWriter));
    assert(!DeviceUnregister(&usbEsp) && !DeviceUnregister(&usb));
    assert(DeviceWriteGenericEsp(&usbEsp, activeEspWriter, 0, buffer, Sector) == -30);
    assert(DeviceWriteGenericEsp(&esp, activeEspWriter, 0, buffer, Sector) == Sector);
    assert(DeviceFlushGenericEsp(&esp, activeEspWriter) == 0);
    assert(DeviceEndGenericEspWriter(&esp, activeEspWriter));

    assert(DeviceUnregister(&usbEsp) && DeviceUnregister(&usb));
    const auto unplugged = DeviceGenericInventoryEpoch();
    assert(unplugged != plugged);
    assert(!DeviceGenericEspAlias(plugged) && !DeviceBeginGenericEspWriter(&esp, plugged));
    assert(DeviceGenericEspAlias(unplugged) == &esp);
    const auto afterUnplug = DeviceBeginGenericEspWriter(&esp, unplugged);
    assert(afterUnplug && DeviceEndGenericEspWriter(&esp, afterUnplug));

    // Dell run 3: a USB disk attached while pinned /nix I/O was in flight was
    // refused. Registration now succeeds and the epoch changes once I/O drains.
    Device busyUsb{AsOps(PhysicalOps), "hotplug-during-io", DeviceType::Block, nullptr};
    hotplugDevice = &busyUsb;
    hotplugRegistered = false;
    duringRead = RegisterHotplugDuringRead;
    assert(data.ops->read(&data, 0, buffer, Sector) == Sector);
    assert(!duringRead && hotplugRegistered && hotplugEpoch == unplugged);
    const auto drained = DeviceGenericInventoryEpoch();
    assert(drained != unplugged && !DeviceGenericEspAlias(unplugged));
    assert(DeviceGenericEspAlias(drained) == &esp && data.ops->read(&data, 0, buffer, Sector) == Sector);

    // An ESP transaction holds its epoch: a disk attached mid-transaction is
    // registered, the transaction completes, then the epoch moves on.
    Device writerUsb{AsOps(PhysicalOps), "hotplug-during-esp-writer", DeviceType::Block, nullptr};
    activeEspEpoch = drained;
    activeEspWriter = DeviceBeginGenericEspWriter(&esp, drained);
    assert(activeEspWriter && DeviceRegister(&writerUsb));
    assert(DeviceGenericInventoryEpoch() == drained && !DeviceUnregister(&writerUsb));
    assert(DeviceWriteGenericEsp(&esp, activeEspWriter, 0, buffer, Sector) == Sector);
    assert(DeviceFlushGenericEsp(&esp, activeEspWriter) == 0);
    assert(DeviceEndGenericEspWriter(&esp, activeEspWriter));
    const auto afterWriter = DeviceGenericInventoryEpoch();
    assert(afterWriter != drained && !DeviceBeginGenericEspWriter(&esp, drained));
    assert(DeviceGenericEspAlias(afterWriter) == &esp);
    assert(DeviceUnregister(&writerUsb) && DeviceUnregister(&busyUsb));
    const auto settled = DeviceGenericInventoryEpoch();
    const auto afterHotplug = DeviceBeginGenericEspWriter(&esp, settled);
    assert(afterHotplug && DeviceEndGenericEspWriter(&esp, afterHotplug));

    const BlockWriteLease competing{reinterpret_cast<uintptr_t>(&parent),
                                    reinterpret_cast<uintptr_t>(&esp), EspStart, Sector};
    assert(DeviceInstallBootWriteLeases(&competing, 1));
    assert(!DeviceBeginGenericEspWriter(&esp, settled));
    assert(DeviceCloseWrites() && DeviceReopenWrites());
    assert(espWrites == 3 && espFlushes == 4 && !writes && !markerWrites && !markerFlushes);
    std::puts("generic ESP writer gate: ok");
}

// Removable USB disks leave the generic dispatcher only after the boot pin,
// only by USB name and only when no checked alias refers to them.
Device stick{AsOps(PhysicalOps), "usb1", DeviceType::Block, nullptr};
Device stick2{AsOps(PhysicalOps), "usb2", DeviceType::Block, nullptr};
Device stickAlias{AsOps(AliasOps), "usb2p1", DeviceType::Block, nullptr};
Device stickPart{AsOps(AliasOps), "usb1p1", DeviceType::Block, nullptr};
Device internal{AsOps(PhysicalOps), "ahci1", DeviceType::Block, nullptr};
static void TestRemovable() {
    using namespace brook;
    char byte = 0x5a;
    // The pinned boot parent is never released, whatever its name.
    const char* name = parent.name;
    parent.name = "usb0";
    assert(!DeviceGenericReleaseRemovable(&parent) && parent.ops != AsOps(PhysicalOps));
    parent.name = name;
    assert(!DeviceGenericReleaseRemovable(&data) && !DeviceGenericReleaseRemovable(&esp));
    assert(DeviceRegister(&internal) && !DeviceGenericReleaseRemovable(&internal));
    assert(internal.ops->read(&internal, 0, &byte, 1) == -13);
    // A hotplugged stick starts behind the dispatcher.
    assert(DeviceRegister(&stick) && stick.ops != AsOps(PhysicalOps));
    assert(stick.ops->read(&stick, 0, &byte, 1) == -13 && !DeviceGenericRemovable(&stick));
    assert(DeviceGenericReleaseRemovable(&stick) && DeviceGenericReleaseRemovable(&stick));
    assert(stick.ops == AsOps(PhysicalOps) && DeviceGenericRemovable(&stick));
    // Ordinary admission: driver I/O, block seals, flush.
    const auto before = writes;
    assert(DeviceWrite(&stick, 4096, &byte, 1) == 1 && writes == before + 1);
    const DeviceWriteWindow head{0, 2048};
    assert(DeviceSealRanges(&stick, &head, 1));
    assert(DeviceWrite(&stick, 1024, &byte, 1) == -30 && writes == before + 1);
    assert(DeviceWrite(&stick, 2048, &byte, 1) == 1);
    assert(DeviceFlush(&stick) == 0);
    bool readOnly = false;
    assert(DeviceAdmitStorageMount(&stick, readOnly) && !readOnly);
    // Its partitions keep their own ops (not the dispatcher).
    assert(DeviceRegisterGptAlias(&stickPart, {&stick, 1, Id(9), {2048, 4096}}));
    assert(stickPart.ops == AsOps(AliasOps));
    // A disk that already carries a generic alias is never released.
    assert(DeviceRegister(&stick2));
    assert(DeviceRegisterGptAlias(&stickAlias, {&stick2, 1, Id(8), {2048, 4096}}));
    assert(!DeviceGenericReleaseRemovable(&stick2) && stick2.ops != AsOps(PhysicalOps));
    // The pinned boot volumes are unaffected.
    assert(DeviceGenericBootCheckView(&data));
    assert(data.ops->write(&data, 0, &byte, 1) == -30);
    // Unregistering forgets the release.
    assert(DeviceUnregister(&stickPart) && DeviceUnregister(&stick) && !DeviceGenericRemovable(&stick));
}

static void TestPinnedMount(const char* arm) {
    using namespace brook;
    using namespace brook::install_boot;
    liveTest = !strncmp(arm, "live", 4);
    if (liveTest) InitExt2();
    const uint64_t dataSectors = liveTest ? 128 : 100;
    assert(DeviceEnableGenericStorage());
    assert(DeviceRegister(&parent));
    const auto identity = DeviceGenericParentIdentity(&parent);
    const auto epoch = DeviceGenericInventoryEpoch();
    assert(DeviceRegisterGptAlias(&esp, {&parent, 1, Id(1), {128 * Sector, 100 * Sector}}));
    assert(DeviceRegisterGptAlias(&data, {&parent, 2, Id(2), {228 * Sector, dataSectors * Sector}}));
    const GptDiskCandidate disk{identity, 1024, 34, 990, Sector, VolumeTransport::Internal};
    const GptPartitionCandidate parts[]{
        {identity, 1, 128, 100, Id(1), EfiSystemType, VolumeFilesystem::Fat, "EFI"},
        {identity, 2, 228, dataSectors, Id(2), Id(10), VolumeFilesystem::Ext2, "DATA"},
    };
    BootInstallVolumes boot{};
    boot.version = BootInstallVolumesVersion;
    boot.size = sizeof(boot);
    boot.flags = BootInstallVolumesEspAnchor;
    boot.espStartLba = 128;
    boot.espSectors = 100;
    boot.espBlockSize = Sector;
    boot.espPartitionNumber = 1;
    boot.espPartUuid[0] = 1;
    boot.dataPartUuid[0] = 2;
    boot.dataMatch = BootInstallDataMatch::PartUuid;
    VolumeResolution normal;
    assert(normal.Resolve(boot, {}, Generation, identity, &disk, 1, parts, 2) == ResolveError::None);
    normal.RestrictToReadOnly();
    assert(DevicePublishGenericStorage(normal, epoch));
    const uint8_t filesystemUuid[16]{17};
    const uint8_t emptyUuid[16]{};
    const auto dataBytes = dataSectors * Sector;
    const BlockWriteLease competing{reinterpret_cast<uintptr_t>(&parent), reinterpret_cast<uintptr_t>(&esp),
                                    228 * Sector, dataBytes};
    bool readOnly = false;
    assert(!DeviceAdmitStorageMount(&data, readOnly));
    assert(!DeviceGenericBootCheckView(&data));
    assert(!DevicePinGenericBootReadOnly(&esp, epoch));
    assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
    assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
    assert(!DeviceAdmitCheckedGenericBootMount(&data, true));
    assert(DevicePinGenericBootReadOnly(&data, epoch));
    if (!strcmp(arm, "removable")) {
        TestRemovable();
        return;
    }
    if (!strcmp(arm, "esp")) {
        TestEspWriter(epoch, boot);
        return;
    }
    assert(DeviceGenericBootCheckView(&data) && !DeviceGenericBootCheckView(&esp));
    assert(!DeviceAdmitStorageMount(&data, readOnly));
    assert(!DeviceReserveCheckedGenericData(&esp, epoch, dataBytes, filesystemUuid, 0));
    assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes - 1, filesystemUuid, 0));
    assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, emptyUuid, 0));
    if (liveTest) {
        constexpr uint64_t publication = 8;
        char backing{}, wrong{};
        uint8_t scratch[32]{};
        assert(DeviceAdmitCheckedGenericBootMount(&data, true));
        assert(DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, publication));
        assert(DeviceActivateCheckedGenericBacking(&data, &backing, scratch, sizeof(scratch)) == -30);
        assert(RetireCheckedProfileLocked(&data, 1, publication) == GenericProfileRetire::Retired);
        flushFault = !strcmp(arm, "live-dirty-flush");
        assert(DeviceActivateCheckedGenericBacking(&data, &backing, scratch, sizeof(scratch)) == (flushFault ? -5 : 0));
        assert(superblock[58] == 0 && markerWrites == 1 && markerFlushes == 1);
        if (flushFault) {
            assert(!DeviceCheckedGenericBackingWritable(&data, &backing));
            assert(DeviceFinishCheckedGenericBacking(&backing) == -30);
            return;
        }
        assert(DeviceCheckedGenericBackingWritable(&data, &backing));
        Device foreign{AsOps(PhysicalOps), "unrelated-usb", DeviceType::Block, nullptr};
        assert(DeviceRegister(&foreign));
        assert(DeviceGenericInventoryEpoch() != epoch);
        assert(!DeviceUnregister(&data) && !DeviceUnregister(&parent));
        assert(!DeviceAdmitStorageMount(&data, readOnly));
        assert(DeviceWrite(&data, 8192, &backing, 1) == -30);
        assert(DeviceWriteCheckedGenericBacking(&data, &wrong, 8192, &backing, 1) == -30);
        assert(DeviceWriteCheckedGenericBacking(&foreign, &backing, 8192, &backing, 1) == -30);
        assert(DeviceWriteCheckedGenericBacking(&data, &backing, dataBytes - 1, &backing, 2) == -30);
        assert(DeviceWriteCheckedGenericBacking(&data, &backing, 1081, &backing, 2) == -30);
        assert(DeviceWriteCheckedGenericBacking(&data, &backing, 1082, &backing, 1) == -30);
        assert(DeviceWriteCheckedGenericBacking(&data, &backing, 8192, &backing, 1) == 1);
        assert(DeviceUnregister(&foreign));
        assert(DeviceFinishCheckedGenericBacking(&backing) == -30);
        Process final{};
        const auto previous = caller;
        caller = reinterpret_cast<uintptr_t>(&final);
        assert(DeviceCloseWrites());
        caller = previous;
        assert(!DeviceCheckedGenericBackingWritable(&data, &backing));
        assert(DeviceFinishCheckedGenericBacking(&backing) == -30);
        caller = reinterpret_cast<uintptr_t>(&final);
        assert(DeviceCheckedGenericBackingWritable(&data, &backing));
        assert(DeviceFlushCheckedGenericBacking(&data, &backing) == 0);
        markerFault = !strcmp(arm, "live-clean-readback");
        assert(DeviceFinishCheckedGenericBacking(&backing) == (markerFault ? -5 : 0));
        assert(superblock[58] == 1 && markerWrites == 3 && markerFlushes == 3);
        assert(!DeviceCheckedGenericBackingWritable(&data, &backing));
        assert(DeviceFinishCheckedGenericBacking(&backing) == (markerFault ? -30 : 0));
        assert(markerWrites == 3 && markerFlushes == 3 && !writes);
        return;
    }
    if (!strcmp(arm, "marker") || !strcmp(arm, "marker-short") ||
        !strcmp(arm, "marker-flush-fail") || !strcmp(arm, "marker-stale")) {
        markerFault = !strcmp(arm, "marker-short");
        flushFault = !strcmp(arm, "marker-flush-fail");
        const bool stale = !strcmp(arm, "marker-stale");
        assert(DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        assert(!DeviceGenericBootCheckView(&data));
        assert(DeviceWriteCheckedGenericDataDirty(&esp, filesystemUuid) == -30);
        assert(DeviceWriteCheckedGenericDataDirty(&data, emptyUuid) == -30);
        assert(DeviceFlushCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        ++caller;
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        --caller;
        ++checker.incarnation;
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        --checker.incarnation;
        assert(DeviceCloseWrites());
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        assert(DeviceReopenWrites());
        if (stale) {
            Device newcomer{AsOps(PhysicalOps), "new-after-claim", DeviceType::Block, nullptr};
            assert(DeviceRegister(&newcomer));
            assert(DeviceUnregister(&newcomer));
        }
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == (stale ? -30 : markerFault ? -5 : 2));
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        const bool flushable = !stale && !markerFault;
        assert(DeviceFlushCheckedGenericDataDirty(&data, filesystemUuid) == (!flushable ? -30 : flushFault ? -5 : 0));
        assert(DeviceFlushCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        assert(markerWrites == unsigned(!stale) && markerFlushes == unsigned(flushable) && !writes);
    } else if (!strcmp(arm, "reserve")) {
        assert(DeviceCloseWrites());
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        assert(DeviceReopenWrites());
        const auto previousCaller = caller;
        caller = 0;
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        caller = previousCaller;
        assert(DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        assert(!DeviceInstallBootWriteLeases(&competing, 1));
        const char byte = 0;
        assert(DeviceWriteLeased(&parent, &data, 228 * Sector, &byte, 1) == -30);
        assert(DeviceWrite(&parent, 228 * Sector, &byte, 1) == -30);
        assert(DeviceWrite(&data, 0, &byte, 1) == -30 && !writes);
    } else if (!strcmp(arm, "reserve-conflict")) {
        assert(DeviceInstallBootWriteLeases(&competing, 1));
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
    } else if (!strcmp(arm, "reserve-stale")) {
        Device newcomer{AsOps(PhysicalOps), "new-before-claim", DeviceType::Block, nullptr};
        assert(DeviceRegister(&newcomer));
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, 0));
        assert(!DeviceReserveCheckedGenericData(&data, DeviceGenericInventoryEpoch(), dataBytes, filesystemUuid, 0));
        assert(DeviceUnregister(&newcomer));
    } else if (!strcmp(arm, "reserve-mounted")) {
        constexpr uint64_t publication = 7;
        assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, publication));
        assert(DeviceAdmitCheckedGenericBootMount(&data, true));
        assert(DeviceReserveCheckedGenericData(&data, epoch, dataBytes, filesystemUuid, publication));
        assert(!DeviceMayRetireCheckedGenericProfile(&data, publication + 1));
        ++checker.incarnation;
        assert(!DeviceMayRetireCheckedGenericProfile(&data, publication));
        --checker.incarnation;
        assert(DeviceMayRetireCheckedGenericProfile(&data, publication));
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        assert(DeviceAdmitCheckedGenericBootMount(&data, false));
        assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);
        assert(!markerWrites && !markerFlushes && !writes);
    }
    assert(DeviceAdmitCheckedGenericBootMount(&data, true));
    assert(!DeviceReserveCheckedGenericData(&data, DeviceGenericInventoryEpoch(), dataBytes, filesystemUuid, 0));
    assert(!DeviceGenericBootCheckView(&data));
    assert(DeviceAdmitStorageMount(&data, readOnly) && readOnly);
    assert(!DeviceUnregister(&data) && !DeviceUnregister(&parent));

    Device newDrive{AsOps(PhysicalOps), "unrelated", DeviceType::Block, nullptr};
    assert(DeviceRegister(&newDrive));
    Device clone{AsOps(AliasOps), "unrelated-p2", DeviceType::Block, nullptr};
    assert(DeviceRegisterGptAlias(&clone, {&newDrive, 2, Id(2), {228 * Sector, 100 * Sector}}));
    assert(!DeviceReserveCheckedGenericData(&clone, DeviceGenericInventoryEpoch(), dataBytes, filesystemUuid, 0));
    char byte = 0;
    assert(newDrive.ops->read(&newDrive, 228 * Sector, &byte, 1) == -13);
    assert(clone.ops->read(&clone, 0, &byte, 1) == -13);
    assert(!DeviceAdmitStorageMount(&clone, readOnly));
    assert(DeviceUnregister(&clone));
    assert(data.ops->read(&data, 0, &byte, 1) == 1);
    assert(data.ops->write(&data, 0, &byte, 1) == -30 && writes == 0);
    assert(DeviceUnregister(&newDrive));
    assert(DeviceAdmitStorageMount(&data, readOnly));
    assert(normal.Resolve(boot, {}, Generation + 1, identity, &disk, 1, parts, 2) == ResolveError::None);
    normal.RestrictToReadOnly();
    assert(!DevicePublishGenericStorage(normal, DeviceGenericInventoryEpoch()));
    assert(DeviceAdmitCheckedGenericBootMount(&data, false));
    assert(!DeviceAdmitStorageMount(&data, readOnly));
}

int main(int argc, char** argv)
{
    brook::checker.isKernelThread = true;
    brook::checker.incarnation = 41;
    if (argc == 2 && (!strncmp(argv[1], "live", 4) || !strcmp(argv[1], "pin") || !strcmp(argv[1], "esp") || !strcmp(argv[1], "removable") || !strncmp(argv[1], "marker", 6) || !strcmp(argv[1], "reserve") ||
                      !strcmp(argv[1], "reserve-conflict") || !strcmp(argv[1], "reserve-stale") ||
                      !strcmp(argv[1], "reserve-mounted"))) {
        TestPinnedMount(argv[1]);
        std::puts("generic checked mount pin: ok");
        return 0;
    }
    assert(argc == 1);
    using namespace brook;
    using namespace brook::install_boot;

    // Legacy keeps published driver ops and permits normal reads.
    assert(DeviceRegister(&parent));
    assert(parent.ops == AsOps(PhysicalOps));
    assert(!DeviceEnableGenericStorage());
    char byte = 0;
    assert(parent.ops->read(&parent, 0, &byte, 1) == 1 && byte == 0x27);
    assert(DeviceUnregister(&parent));

    assert(DeviceRegister(&volatileBlock));
    assert(DeviceEnableGenericStorage());
    assert(volatileBlock.ops == AsOps(PhysicalOps));
    bool readOnly = false;
    assert(DeviceAdmitStorageMount(&volatileBlock, readOnly) && !readOnly);
    assert(DeviceRegister(&parent) && parent.ops != AsOps(PhysicalOps));
    const auto identity = DeviceGenericParentIdentity(&parent);
    const auto inventory = DeviceGenericInventoryEpoch();
    assert(identity && inventory && DeviceBlockCount(&parent) == 1024);

    assert(DeviceRegisterGptAlias(&esp, {&parent, 1, Id(1), {128 * Sector, 100 * Sector}}));
    assert(DeviceRegisterGptAlias(&data, {&parent, 2, Id(2), {228 * Sector, 100 * Sector}}));
    assert(DeviceRegisterGptAlias(&denied, {&parent, 3, Id(3), {328 * Sector, 100 * Sector}}));
    assert(DeviceRegisterGptAlias(&mismatch, {&parent, 2, Id(2), {229 * Sector, 100 * Sector}}));
    assert(!DeviceIsRegisteredGptAlias(&data) && !DeviceGenericParentIdentity(&data));

    const auto originalReads = reads;
    assert(parent.ops->read(&parent, 228 * Sector, &byte, 1) == -13);
    assert(data.ops->read(&data, 0, &byte, 1) == -13);
    assert(data.ops->write(&data, 0, &byte, 1) == -30);
    assert(!DeviceAdmitStorageMount(&data, readOnly) && !DeviceBlockCount(&data));
    assert(data.ops->ioctl(&data, DEVICE_IOCTL_READ_ONLY, nullptr) == 1);
    assert(data.ops->ioctl(&data, DEVICE_IOCTL_FLUSH, nullptr) == -13);
    assert(parent.ops->ioctl(&parent, DEVICE_IOCTL_USB_UNMAP, nullptr) == -95);
    assert(parent.ops->ioctl(&parent, DEVICE_IOCTL_WRITE_WINDOW, nullptr) == -95);
    assert(reads == originalReads && !writes && !ioctls);
    assert(DeviceGenericDiscoveryRead(&parent, inventory, 512, &byte, 1) == 1);
    assert(DeviceGenericDiscoveryRead(&data, inventory, 0, &byte, 1) == -13);
    assert(DeviceGenericDiscoveryRead(&parent, inventory - 1, 512, &byte, 1) == -13);

    const GptDiskCandidate disk{identity, 1024, 34, 990, Sector, VolumeTransport::Internal};
    const InstallEspAnchor boot{identity, Id(1), 128, 100, Sector, 1};
    const GptPartitionCandidate parts[]{
        {identity, 1, 128, 100, Id(1), EfiSystemType, VolumeFilesystem::Fat, "EFI"},
        {identity, 2, 228, 100, Id(2), Id(10), VolumeFilesystem::Ext2, "DATA"},
        {identity, 3, 328, 100, Id(3), Id(11), VolumeFilesystem::Other, "Foreign"},
    };
    Config config{};
    config.volumes.esp = Id(1);
    config.volumes.dataMatch = DataMatch::PartUuid;
    config.volumes.dataUuid = Id(2);
    config.access.none = {1, {Id(3)}};
    RecoveryVolumeAdmission recovery;
    assert(recovery.Prepare(Generation, boot, &config, nullptr, &disk, 1, parts, 3) == ResolveError::None);
    assert(!DevicePublishGenericRecoveryStorage(recovery, inventory - 1));
    assert(DevicePublishGenericRecoveryStorage(recovery, inventory));
    const uint8_t filesystemUuid[16]{17};
    assert(!DeviceReserveCheckedGenericData(&data, inventory, 100 * Sector, filesystemUuid, 0));
    assert(DeviceWriteCheckedGenericDataDirty(&data, filesystemUuid) == -30);

    assert(DeviceIsRegisteredGptAlias(&data));
    assert(!DeviceIsRegisteredGptAlias(&denied) && !DeviceIsRegisteredGptAlias(&mismatch));
    assert(DeviceAdmitStorageMount(&data, readOnly) && readOnly);
    assert(!DeviceAdmitStorageMount(&denied, readOnly));
    assert(!DeviceAdmitStorageMount(&mismatch, readOnly));
    assert(!DeviceAdmitStorageMount(&parent, readOnly));
    assert(DeviceBlockCount(&data) == 100 && !DeviceBlockCount(&denied));
    assert(data.ops->read(&data, 17, &byte, 1) == 1 && last == 228 * Sector + 17 && changedDriver == &parent);
    assert(parent.ops->read(&parent, 228 * Sector + 17, &byte, 1) == 1);
    assert(mismatch.ops->read(&mismatch, 0, &byte, 1) == -13);
    assert(parent.ops->read(&parent, 328 * Sector, &byte, 1) == -13);
    assert(parent.ops->read(&parent, 228 * Sector - 1, &byte, 2) == -13);
    assert(DeviceGenericDiscoveryRead(&parent, inventory, 512, &byte, 1) == -13);
    UsbTaggedRead request{19, &byte, 1, UsbReadSource::Bench};
    assert(data.ops->ioctl(&data, DEVICE_IOCTL_USB_TAGGED_READ, &request) == 1 &&
           last == 228 * Sector + 19 && request.offset == 19);
    assert(denied.ops->ioctl(&denied, DEVICE_IOCTL_USB_TAGGED_READ, &request) == -13);
    assert(data.ops->ioctl(&data, DEVICE_IOCTL_USB_SYSTEM_TRANSPORT, nullptr) == -95);
    assert(denied.ops->ioctl(&denied, DEVICE_IOCTL_FLUSH, nullptr) == -13);
    assert(DeviceFlush(&data) == 0);

    BlockWriteLease oldLease{reinterpret_cast<uintptr_t>(&parent), reinterpret_cast<uintptr_t>(&volatileBlock),
                             228 * Sector, 100 * Sector};
    assert(DeviceInstallBootWriteLeases(&oldLease, 1));
    DeviceWriteWindow range{228 * Sector, Sector};
    UsbUnmapBatch batch{&range, 1};
    assert(DeviceWriteLeased(&parent, &volatileBlock, range.start, &byte, 1) == -30);
    assert(DeviceWriteLeased(&parent, nullptr, range.start, &byte, 1) == -30);
    assert(DeviceUsbUnmapLeased(&parent, &volatileBlock, batch) == -30);
    assert(DeviceWrite(&data, 0, &byte, 1) == -30 && writes == 0);

    RecoveryWriteRequest editor{caller, 91, RecoveryWritePurpose::ConfigRepair};
    ActiveRecoveryWriteLease editorLease{editor, {{Generation, identity, 1}, Id(1), {128 * Sector, 100 * Sector}}};
    assert(esp.ops->write(&esp, 0, &byte, 1) == -30);
    assert(DeviceRecoveryWriteLeased(&esp, nullptr, 0, &byte, 1, editor, editorLease) == 1);
    assert(writes == 1 && changedDriver == &parent && last == 128 * Sector);
    assert(DeviceRecoveryWriteLeased(&parent, nullptr, 128 * Sector, &byte, 1, editor, editorLease) == -30);
    ++caller;
    assert(DeviceRecoveryWriteLeased(&esp, nullptr, 0, &byte, 1, editor, editorLease) == -30);
    --caller;
    assert(writes == 1);

    // Un-pinned Recovery: a disk attached during an admitted read registers;
    // the Recovery admission is revoked only after that read completes.
    Device lateUsb{AsOps(PhysicalOps), "hotplug-during-recovery-read", DeviceType::Block, nullptr};
    hotplugDevice = &lateUsb;
    hotplugRegistered = false;
    duringRead = RegisterHotplugDuringRead;
    assert(data.ops->read(&data, 0, &byte, 1) == 1);
    assert(!duringRead && hotplugRegistered && hotplugEpoch == inventory);
    assert(DeviceGenericInventoryEpoch() != inventory);
    assert(data.ops->read(&data, 0, &byte, 1) == -13 && !DeviceAdmitStorageMount(&data, readOnly));
    assert(!DevicePublishGenericRecoveryStorage(recovery, inventory));
    assert(DeviceUnregister(&lateUsb));

    Device newcomer{AsOps(PhysicalOps), "new-test-medium", DeviceType::Block, nullptr};
    assert(DeviceRegister(&newcomer));
    assert(DeviceGenericInventoryEpoch() != inventory);
    assert(data.ops->read(&data, 0, &byte, 1) == -13 && !DeviceAdmitStorageMount(&data, readOnly));
    assert(!DevicePublishGenericRecoveryStorage(recovery, inventory));
    assert(DeviceUnregister(&newcomer));
    assert(newcomer.ops->read(&newcomer, 0, &byte, 1) == -13);
    assert(DeviceRegister(&newcomer) == false); // a retired gate must not redispatch
    std::puts("generic device storage admission: ok");
}
