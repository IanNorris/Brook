#pragma once

#include "device.h"
#include "../../shared/update/install_recovery_storage.h"

namespace brook {

struct DeviceGptAlias {
    Device* parent;
    uint32_t entry;
    install_boot::PartUuid uuid;
    install_boot::VolumeExtent bytes;
};

// Boot must opt in before registering physical block devices or mounting
// filesystems. A failure is fatal for that generic storage path.
bool DeviceEnableGenericStorage();
bool DeviceGenericStorageEnabled();
// Removable USB disks (volumes.cpp automount). After the boot disk is pinned,
// a whole USB disk that no checked volume, alias or the boot pin refers to
// may leave the generic dispatcher: its driver ops are restored and it, and
// partitions registered on it later, use the ordinary admission path (block
// seals, extent leases, shutdown barrier). Never the pinned boot parent.
bool DeviceGenericReleaseRemovable(Device* disk);
// True for a released disk or a partition of one. Lock-free.
bool DeviceGenericRemovable(const Device* device);
bool DeviceRegisterGptAlias(Device*, const DeviceGptAlias&);
bool DeviceIsRegisteredGptAlias(Device*);

// A parent identity is a nonzero registration cookie, never a name or a
// Device pointer. Snapshot discovery must capture the inventory epoch before
// its reads. Physical attach/detach revokes current admission.
uintptr_t DeviceGenericParentIdentity(Device*);
bool DeviceIsOnlyGenericParent(Device*, uint64_t inventoryEpoch);
uint64_t DeviceGenericInventoryEpoch();
bool DevicePublishGenericStorage(const install_boot::VolumeResolution&, uint64_t inventoryEpoch);
// Pins the exact read-only normal data partition and its parent until reboot.
bool DevicePinGenericBootReadOnly(Device* data, uint64_t inventoryEpoch);
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_HOST_TEST)
// Only the checker worker may call this after the closed checker and fresh
// header check. Reserves ownership without publishing a writer or a mount.
bool DeviceReserveCheckedGenericData(Device* data, uint64_t inventoryEpoch,
                                     uint64_t bytes, const uint8_t (&filesystemUuid)[16],
                                     uint64_t readOnlyPublication);
bool DeviceMayRetireCheckedGenericProfile(Device* data, uint64_t readOnlyPublication);
enum class GenericProfileRetire;
class GenericDataProfileRetirement {
    friend GenericProfileRetire RetireCheckedProfileLocked(Device*, uint8_t, uint64_t);
    GenericDataProfileRetirement(Device* data, uint64_t publication) : data_(data), publication_(publication) {}
public:
    Device* Data() const { return data_; }
    uint64_t Publication() const { return publication_; }
private:
    Device* data_;
    uint64_t publication_;
};
bool DeviceFinishCheckedGenericProfileRetirement(const GenericDataProfileRetirement&);
// Pre-publication marker transaction, bound to the reserving checker worker.
int DeviceWriteCheckedGenericDataDirty(Device* data, const uint8_t (&filesystemUuid)[16]);
int DeviceFlushCheckedGenericDataDirty(Device* data, const uint8_t (&filesystemUuid)[16]);

// An ext2 instance is the sole ordinary writer for this private session.
// The exact pointer remains pinned by VFS until shutdown completes.
int DeviceActivateCheckedGenericBacking(Device*, const void* backing, uint8_t* scratch, uint32_t scratchBytes);
bool DeviceCheckedGenericBackingWritable(Device*, const void* backing);
int DeviceWriteCheckedGenericBacking(Device*, const void* backing, uint64_t, const void*, uint64_t);
int DeviceFlushCheckedGenericBacking(Device*, const void* backing);
int DeviceFinishCheckedGenericBacking(const void* backing);

#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
// Unpublished, synchronous, and only for the boot ESP. The caller supplies
// its observed inventory epoch; no caller may specify arbitrary sectors.
Device* DeviceGenericEspAlias(uint64_t inventoryEpoch);
uint64_t DeviceBeginGenericEspWriter(Device* esp, uint64_t inventoryEpoch);
bool DeviceOwnsGenericEspWriter(Device* esp, uint64_t writer);
int DeviceWriteGenericEsp(Device* esp, uint64_t writer, uint64_t offset, const void*, uint64_t length);
int DeviceFlushGenericEsp(Device* esp, uint64_t writer);
bool DeviceEndGenericEspWriter(Device* esp, uint64_t writer);
#endif

// Only the device gate may mint this checked parent/extent capability.
class GenericAhciWriteScope {
#if defined(BROOK_GENERIC_INSTALL) || defined(BROOK_GENERIC_ESP_TEST)
    friend int DeviceWriteGenericEsp(Device*, uint64_t, uint64_t, const void*, uint64_t);
    friend int DeviceFlushGenericEsp(Device*, uint64_t);
#endif
    friend int DeviceWriteCheckedGenericDataDirty(Device*, const uint8_t (&)[16]);
    friend int DeviceFlushCheckedGenericDataDirty(Device*, const uint8_t (&)[16]);
    friend int DeviceWriteCheckedGenericBacking(Device*, const void*, uint64_t, const void*, uint64_t);
    friend int DeviceFlushCheckedGenericBacking(Device*, const void*);
    friend int DeviceWriteCheckedGenericClean(Device*, const void*, const void*);
    friend int DeviceFlushCheckedGenericClean(Device*, const void*);
    GenericAhciWriteScope(Device* parent, install_boot::VolumeExtent bytes) : parent_(parent), bytes_(bytes) {}
public:
    Device* Parent() const { return parent_; }
    install_boot::VolumeExtent Bytes() const { return bytes_; }
private:
    Device* parent_;
    install_boot::VolumeExtent bytes_;
};
int AhciGenericDataWrite(const GenericAhciWriteScope&, uint64_t offset, const void*, uint64_t bytes);
int AhciGenericDataFlush(const GenericAhciWriteScope&);
#endif
bool DeviceGenericBootCheckView(Device* data);
bool DeviceAdmitCheckedGenericBootMount(Device* data, bool admitted);
bool DevicePublishGenericRecoveryStorage(const install_boot::RecoveryVolumeAdmission&, uint64_t inventoryEpoch);

// Kernel-only checked GPT and filesystem-identity discovery. No ordinary
// I/O or userspace maintenance path gets this bypass. Each operation is
// bounded to the pinned physical parent's capacity.
int DeviceGenericDiscoveryRead(Device* parent, uint64_t inventoryEpoch,
                               uint64_t offset, void* output, uint32_t bytes);

// Leaves legacy policy unchanged. In generic mode only a known partition or
// trusted volatile block may mount. readOnly is strengthened, never cleared.
bool DeviceAdmitStorageMount(Device*, bool& readOnly);

// Trusted recovery worker only. The lease table must keep this live record
// pinned until submission returns. Normal leased I/O cannot use this path.
int DeviceRecoveryWriteLeased(Device* partition, Device* extentOwner, uint64_t offset,
                              const void* data, uint64_t bytes,
                              install_boot::RecoveryWriteRequest,
                              const install_boot::ActiveRecoveryWriteLease&);

} // namespace brook
