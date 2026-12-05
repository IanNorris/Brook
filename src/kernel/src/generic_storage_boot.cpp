#include "generic_storage_boot.h"
#include "ahci_readonly.h"
#include "boot_timing_runtime.h"
#include "device_storage_policy.h"
#include "gpt.h"
#include "klog.h"

namespace brook {
#if defined(BROOK_GENERIC_INSTALL)

void GenericBootStorageInitialize(const BootInstallStorage& storage, bool recovery) {
    using namespace install_boot;
    auto* parent = AhciGenericBootParent(storage);
    const auto epoch = DeviceGenericInventoryEpoch();
    if (!parent || !DeviceIsOnlyGenericParent(parent, epoch)) {
        KLog("generic-storage: firmware SATA parent unavailable or multiple physical devices");
        return;
    }

    // Bounded boot-only scratch and policy tables. This producer runs once
    // before mounting any permanent filesystem, on the BSP.
    static GenericSataInventory inventory;
    static VolumeResolution normal;
    static RecoveryVolumeAdmission repair;
    const auto read = [parent, epoch](uint64_t offset, void* out, uint32_t bytes) {
        return DeviceGenericDiscoveryRead(parent, epoch, offset, out, bytes) == int(bytes);
    };
    if (!inventory.Scan(DeviceGenericParentIdentity(parent), DeviceBlockCount(parent),
                        DeviceBlockSize(parent), read)) {
        KLog("generic-storage: checked GPT and filesystem inventory failed");
        return;
    }
    BootInstallVolumes volumes{};
    BootInstallAccess access{};
    const bool haveConfig = !recovery && BootTimingHandoffInstallVolumes(&volumes) &&
                            BootTimingHandoffInstallAccess(&access);
    const auto prepared = PrepareGenericInitialStorage(inventory, storage, recovery, epoch,
        haveConfig ? &volumes : nullptr, haveConfig ? &access : nullptr, normal, repair);
    if (prepared != ResolveError::None) {
        KLog("generic-storage: volume resolution refused (%u)", unsigned(prepared));
        return;
    }
    // Only exact checked GPT entries can gain an alias. Publishing takes
    // another epoch check after alias registration. Neither stage writes.
    const size_t admitted = recovery ? repair.PartitionCount() : normal.PartitionCount();
    for (size_t i = 0; i < admitted; ++i) {
        const auto& volume = *(recovery ? repair.Partition(i) : normal.Partition(i));
        if (volume.mode == VolumeMode::None)
            continue;
        if (!GptRegisterCheckedPartition(parent, volume.uuid.bytes, volume.alias.entry,
                                         volume.bytes.start / 512, volume.bytes.length / 512)) {
            KLog("generic-storage: checked alias could not be registered");
            return;
        }
    }
    const bool published = recovery ? DevicePublishGenericRecoveryStorage(repair, epoch) :
                                      DevicePublishGenericStorage(normal, epoch);
    KLog("generic-storage: %s", published ? "read-only snapshot published" : "snapshot publication refused");
}
#endif
} // namespace brook
