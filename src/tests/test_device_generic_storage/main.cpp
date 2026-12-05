#include "device_storage_policy.h"
#include "block_write_leases.h"
#include "process.h"

#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
using namespace brook;
using namespace brook::install_boot;

unsigned reads = 0, writes = 0, ioctls = 0;
unsigned markerWrites = 0, markerFlushes = 0;
bool markerFault = false, flushFault = false;
uint64_t last = 0;
Device* changedDriver = nullptr;

int Read(Device* dev, uint64_t offset, void* output, uint64_t bytes)
{
    ++reads;
    changedDriver = dev;
    last = offset;
    std::memset(output, 0x27, bytes);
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
}

namespace brook {
bool RamdiskUsesMemoryBacking(const Device* device) { return device == &volatileBlock; }
bool ModuleRetainAddresses(const uintptr_t*, uint32_t) { return true; }
extern "C" void SerialPuts(const char*) {}
extern "C" void SerialPrintf(const char*, ...) {}
static Process checker{};
static uintptr_t caller = reinterpret_cast<uintptr_t>(&checker);
Process* ProcessCurrent() { return reinterpret_cast<Process*>(caller); }
int AhciGenericDataWrite(const GenericAhciWriteScope& scope, uint64_t offset, const void* bytes, uint64_t n) {
    ++markerWrites;
    assert(scope.Parent() == &parent && scope.Bytes().start == 228 * Sector && scope.Bytes().length == 100 * Sector);
    assert(offset == scope.Bytes().start + 1082 && n == 2);
    assert(static_cast<const char*>(bytes)[0] == 0 && static_cast<const char*>(bytes)[1] == 0);
    assert(!DeviceCloseWrites());
    return markerFault ? 1 : 2;
}
int AhciGenericDataFlush(const GenericAhciWriteScope& scope) {
    ++markerFlushes;
    assert(scope.Parent() == &parent && scope.Bytes().start == 228 * Sector && scope.Bytes().length == 100 * Sector);
    assert(!DeviceCloseWrites());
    return flushFault ? -5 : 0;
}
}

static void TestPinnedMount(const char* arm) {
    using namespace brook;
    using namespace brook::install_boot;
    assert(DeviceEnableGenericStorage());
    assert(DeviceRegister(&parent));
    const auto identity = DeviceGenericParentIdentity(&parent);
    const auto epoch = DeviceGenericInventoryEpoch();
    assert(DeviceRegisterGptAlias(&esp, {&parent, 1, Id(1), {128 * Sector, 100 * Sector}}));
    assert(DeviceRegisterGptAlias(&data, {&parent, 2, Id(2), {228 * Sector, 100 * Sector}}));
    const GptDiskCandidate disk{identity, 1024, 34, 990, Sector, VolumeTransport::Internal};
    const GptPartitionCandidate parts[]{
        {identity, 1, 128, 100, Id(1), EfiSystemType, VolumeFilesystem::Fat, "EFI"},
        {identity, 2, 228, 100, Id(2), Id(10), VolumeFilesystem::Ext2, "DATA"},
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
    constexpr auto dataBytes = 100 * Sector;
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
    assert(DeviceGenericBootCheckView(&data) && !DeviceGenericBootCheckView(&esp));
    assert(!DeviceAdmitStorageMount(&data, readOnly));
    assert(!DeviceReserveCheckedGenericData(&esp, epoch, dataBytes, filesystemUuid, 0));
    assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes - 1, filesystemUuid, 0));
    assert(!DeviceReserveCheckedGenericData(&data, epoch, dataBytes, emptyUuid, 0));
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
    if (argc == 2 && (!strcmp(argv[1], "pin") || !strncmp(argv[1], "marker", 6) || !strcmp(argv[1], "reserve") ||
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
