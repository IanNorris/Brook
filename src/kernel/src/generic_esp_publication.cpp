#include "generic_esp_publication.h"
#include "generic_esp_fat.h"
#include "boot_timing_runtime.h"
#include "fatfs_glue.h"
#include "fatfs_vfs.h"

namespace brook::install_boot::esp_update {
namespace {
template<class Operation>
Publication RunOnEsp(uint8_t drive, Device* esp, uint64_t epoch, Operation operation) {
    BootInstallStorage storage{};
    Digest disk{};
    if (!BootTimingHandoffInstallStorage(&storage) || !GenericTrialEspDigest(storage, disk.bytes))
        return {PublishStatus::Refused};
    struct Call {
        uint8_t drive;
        Operation& operation;
        const Digest& disk;
        Publication result{PublishStatus::ReadFailed};
    } call{drive, operation, disk};
    const int finished = FatFsGenericEspTransaction(drive, esp, epoch,
        [](const char* volume, void* context) {
            auto& work = *static_cast<Call*>(context);
            FatBackend fat(volume, [](void* value) {
                return FatFsFlushDrive(static_cast<Call*>(value)->drive) == 0;
            }, &work);
            work.result = work.operation(fat, work.disk);
            // Only publication needs the enclosing transaction's final sync.
            return work.result.status == PublishStatus::Published ? 0 : -1;
        }, &call);
    if (finished && call.result.status == PublishStatus::Published)
        call.result.status = PublishStatus::ConfigUncertain;
    return call.result;
}
} // namespace

Publication StageGenericEsp(uint8_t drive, Device* esp, uint64_t epoch, const Candidate& candidate,
                            const RunningSite& running, const VerifiedSite& confirmed, Scratch& scratch) {
    return RunOnEsp(drive, esp, epoch, [&](FatBackend& fat, const Digest& disk) {
        return PublishStage(fat, candidate, running, confirmed, disk, scratch);
    });
}
Publication ConfirmGenericEsp(uint8_t drive, Device* esp, uint64_t epoch, const VerifiedSite& site,
                              const RunningSite& running, const BootGuardSlot& expected, Scratch& scratch) {
    return RunOnEsp(drive, esp, epoch, [&](FatBackend& fat, const Digest& disk) {
        return PublishConfirm(fat, site, running, expected, disk, scratch);
    });
}

} // namespace brook::install_boot::esp_update
