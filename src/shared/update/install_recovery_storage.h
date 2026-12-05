#pragma once

#include "install_volume_resolver.h"

namespace brook::install_boot {

enum class RecoveryWritePurpose : uint8_t { None, ConfigRepair, DataRepair, EvidenceExport };
enum class RecoveryDataSelection : uint8_t { Configured, IndependentlyAttended };

struct RecoveryPartitionPin {
    VolumeAlias alias{};
    PartUuid uuid{};
    VolumeExtent bytes{};
};

// The caller must have independently verified the ext2 repair target. An
// attended pin represents explicit, independently checked selection, not
// a fallback from invalid config.
struct CheckedRecoveryData {
    RecoveryPartitionPin pin{};
    RecoveryDataSelection selection = RecoveryDataSelection::Configured;
};

struct RecoveryWriteRequest {
    uintptr_t owner = 0;
    uint64_t lease = 0;
    RecoveryWritePurpose purpose = RecoveryWritePurpose::None;
};

// Only the trusted lease table may provide an active record. The caller
// must pin this live owner/token with the device and generation through
// submission. Published config or an ordinary IOCTL cannot mint a lease.
struct ActiveRecoveryWriteLease {
    RecoveryWriteRequest holder{};
    RecoveryPartitionPin target{};
};

enum class RecoveryWriteResult : uint8_t {
    Eligible, BadSpan, ReadOnly, WrongOperation, LeaseMismatch, RoleDenied
};

class RecoveryVolumeAdmission {
public:
    // Pass a Config only after successful parsing on the anchored ESP.
    // Invalid or missing config is represented by nullptr. Valid inventory
    // still supports ordinary reads when role resolution is unavailable.
    ResolveError Prepare(uint64_t generation, const InstallEspAnchor& bootEsp,
                         const Config* checkedConfig, const CheckedRecoveryData* checkedData,
                         const GptDiskCandidate* disks, size_t diskCount,
                         const GptPartitionCandidate* parts, size_t partCount)
    {
        espStatus_ = ResolveError::BadEspAnchor;
        policy_ = checkedConfig ? checkedConfig->access : AccessPolicy{};
        if (!VolumeResolution::ValidPolicy(policy_)) {
            snapshot_.Reset();
            return ResolveError::BadConfig;
        }
        const auto loaded = snapshot_.LoadInventory(generation, disks, diskCount, parts, partCount);
        if (loaded != ResolveError::None)
            return loaded;

        size_t esp = partCount, configuredData = partCount;
        espStatus_ = snapshot_.SelectEsp(bootEsp, parts, partCount, diskCount, esp);
        if (checkedConfig && espStatus_ == ResolveError::None && checkedConfig->volumes.esp == bootEsp.uuid) {
            const auto& volumes = checkedConfig->volumes;
            if (VolumeResolution::SelectData(volumes.dataMatch, volumes.dataUuid, volumes.dataLabel,
                                             parts, partCount, esp, configuredData) != ResolveError::None)
                configuredData = partCount;
        }
        for (size_t i = 0; i < partCount; ++i) {
            const auto& part = parts[i];
            const bool removable = snapshot_.FindDisk(part.parent, diskCount)->transport == VolumeTransport::Removable;
            const bool denied = Contains(policy_.none, part.uuid) ||
                                (removable && i != configuredData && policy_.removable == VolumeMode::None);
            snapshot_.volumes_[i].mode = denied && i != esp ? VolumeMode::None : VolumeMode::ReadOnly;
            configuredCandidates_[i] = checkedConfig &&
                VolumeResolution::MatchesData(checkedConfig->volumes.dataMatch, checkedConfig->volumes.dataUuid,
                                              checkedConfig->volumes.dataLabel, part);
        }
        snapshot_.Publish(generation, diskCount, partCount, esp, partCount);
        if (checkedData && snapshot_.Esp())
            SelectCheckedRepair(*checkedData, configuredData, parts);
        return ResolveError::None;
    }

    ResolveError EspStatus() const { return espStatus_; }
    const ResolvedVolume* Esp() const { return snapshot_.Esp(); }
    const ResolvedVolume* RepairData() const { return snapshot_.Data(); }
    uint64_t Generation() const { return snapshot_.Generation(); }
    size_t PartitionCount() const { return snapshot_.PartitionCount(); }
    const ResolvedVolume* Partition(size_t index) const { return snapshot_.Partition(index); }

    SpanResult CheckRead(VolumeAlias alias, uint64_t offset, uint64_t bytes) const
    {
        return snapshot_.CheckSpan(alias, offset, bytes, SpanOperation::Read);
    }

    RecoveryWriteResult CheckWrite(VolumeAlias alias, uint64_t offset, uint64_t bytes,
                                   RecoveryWriteRequest request = {},
                                   const ActiveRecoveryWriteLease* active = nullptr) const
    {
        if (CheckRead(alias, offset, bytes) != SpanResult::Eligible)
            return RecoveryWriteResult::BadSpan;
        if (!alias.entry || request.purpose == RecoveryWritePurpose::None)
            return RecoveryWriteResult::ReadOnly;
        if (request.purpose > RecoveryWritePurpose::EvidenceExport)
            return RecoveryWriteResult::WrongOperation;
        if (!active || !request.owner || !request.lease || active->holder.owner != request.owner ||
            active->holder.lease != request.lease)
            return RecoveryWriteResult::LeaseMismatch;
        if (active->holder.purpose != request.purpose)
            return RecoveryWriteResult::WrongOperation;
        const auto* part = FindPin(active->target);
        if (!part || !(part->alias == alias))
            return RecoveryWriteResult::LeaseMismatch;
        if (!snapshot_.Esp() || Transport(*part) == VolumeTransport::Unknown)
            return RecoveryWriteResult::RoleDenied;

        switch (request.purpose) {
        case RecoveryWritePurpose::ConfigRepair:
            return part == snapshot_.Esp() ? RecoveryWriteResult::Eligible : RecoveryWriteResult::RoleDenied;
        case RecoveryWritePurpose::DataRepair:
            return part == snapshot_.Data() ? RecoveryWriteResult::Eligible : RecoveryWriteResult::RoleDenied;
        case RecoveryWritePurpose::EvidenceExport:
            if (Transport(*part) == VolumeTransport::Removable && policy_.removable == VolumeMode::Write &&
                !Restricted(part->uuid) && part != snapshot_.Esp() && part != snapshot_.Data() &&
                !configuredCandidates_[part - snapshot_.volumes_])
                return RecoveryWriteResult::Eligible;
            return RecoveryWriteResult::RoleDenied;
        case RecoveryWritePurpose::None:
            return RecoveryWriteResult::ReadOnly;
        }
        return RecoveryWriteResult::WrongOperation;
    }

private:
    VolumeResolution snapshot_{};
    AccessPolicy policy_{};
    ResolveError espStatus_ = ResolveError::BadEspAnchor;
    bool configuredCandidates_[MaxResolvedPartitions]{};

    VolumeTransport Transport(const ResolvedVolume& part) const
    {
        return snapshot_.FindDisk(part.alias.parent, snapshot_.diskCount_)->transport;
    }

    bool Restricted(const PartUuid& uuid) const
    {
        return Contains(policy_.none, uuid) || Contains(policy_.readOnly, uuid);
    }

    const ResolvedVolume* FindPin(const RecoveryPartitionPin& pin) const
    {
        const auto* part = snapshot_.FindPartition(pin.alias);
        return part && part->alias == pin.alias && part->uuid == pin.uuid &&
               part->bytes == pin.bytes ? part : nullptr;
    }

    void SelectCheckedRepair(const CheckedRecoveryData& checked, size_t configuredData,
                             const GptPartitionCandidate* parts)
    {
        const auto* part = FindPin(checked.pin);
        if (!part || part == snapshot_.Esp() || Transport(*part) == VolumeTransport::Unknown ||
            part->mode == VolumeMode::None || Restricted(part->uuid))
            return;
        const size_t candidate = part - snapshot_.volumes_;
        if (parts[candidate].filesystem != VolumeFilesystem::Ext2 || parts[candidate].type == EfiSystemType)
            return;
        if (candidate != configuredData &&
            (configuredData < snapshot_.partitionCount_ ||
             checked.selection != RecoveryDataSelection::IndependentlyAttended))
            return;
        if (checked.selection == RecoveryDataSelection::IndependentlyAttended &&
            candidate != configuredData && Transport(*part) == VolumeTransport::Removable &&
            policy_.removable != VolumeMode::Write)
            return;
        if (checked.selection == RecoveryDataSelection::Configured ||
            checked.selection == RecoveryDataSelection::IndependentlyAttended)
            snapshot_.data_ = candidate;
    }
};

} // namespace brook::install_boot
