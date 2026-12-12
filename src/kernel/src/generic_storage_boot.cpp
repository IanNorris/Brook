#include "generic_storage_boot.h"
#include "ahci_readonly.h"
#include "boot_timing_runtime.h"
#include "device_storage_policy.h"
#include "gpt.h"
#include "klog.h"
#include "generic_data_check.h"

namespace brook {
#if defined(BROOK_GENERIC_INSTALL)
namespace {
// Bounded boot-only scratch. Static initialization must not use the hosted
// C++ guard or constructor runtime in the freestanding kernel.
GenericSataInventory inventory{};
install_boot::VolumeResolution normal{};
install_boot::RecoveryVolumeAdmission repair{};
}

void GenericBootStorageInitialize(const BootInstallStorage& storage, bool recovery) {
    using namespace install_boot;
    auto* parent = AhciGenericBootParent(storage);
    const auto epoch = DeviceGenericInventoryEpoch();
    if (!parent || !DeviceIsOnlyGenericParent(parent, epoch)) {
        KLog("generic-storage: firmware SATA parent unavailable or multiple physical devices");
        return;
    }

    // This producer runs once on the BSP before permanent mounts.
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
    Device* data = nullptr;
    for (size_t i = 0; i < admitted; ++i) {
        const auto& volume = *(recovery ? repair.Partition(i) : normal.Partition(i));
        if (volume.mode == VolumeMode::None)
            continue;
        auto* alias = GptRegisterCheckedPartition(parent, volume.uuid.bytes, volume.alias.entry,
                                                   volume.bytes.start / 512, volume.bytes.length / 512);
        if (!alias) {
            KLog("generic-storage: checked alias could not be registered");
            return;
        }
        if (!recovery && &volume == normal.Data())
            data = alias;
    }
    const bool published = recovery ? DevicePublishGenericRecoveryStorage(repair, epoch) :
                                      DevicePublishGenericStorage(normal, epoch);
    KLog("generic-storage: %s", published ? "read-only snapshot published" : "snapshot publication refused");
    if (published && !recovery)
        GenericDataCheckPrepare(data, epoch, normal.Data()->bytes.length);
}
#endif
} // namespace brook
