#pragma once

#include "../boot_protocol/boot_install_volumes.h"
#include "install_boot_config.h"

namespace brook::install_boot {

inline constexpr size_t MaxResolvedDisks = 16;
inline constexpr size_t MaxResolvedPartitions = 128;
inline constexpr PartUuid EfiSystemType{{0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b}};

// The caller supplies a complete checked GPT snapshot. Transport is the
// trusted controller/bus classification, never a partition label or config
// claim. Use StrictGptHeader's usable bounds when ingesting checked GPTs.
struct GptDiskCandidate {
    uintptr_t parent = 0;
    uint64_t blocks = 0;
    uint64_t firstUsable = 0;
    uint64_t lastUsable = 0;
    uint32_t blockSize = 0;
    VolumeTransport transport = VolumeTransport::Unknown;
};

enum class VolumeFilesystem : uint8_t { Unprobed, Fat, Ext2, Other };

struct GptPartitionCandidate {
    uintptr_t parent = 0;
    uint32_t entry = 0; // one-based GPT index
    uint64_t first = 0;
    uint64_t blocks = 0;
    PartUuid uuid{};
    PartUuid type{};
    VolumeFilesystem filesystem = VolumeFilesystem::Unprobed;
    // Filesystem label only. A successful probe with no selectable label
    // leaves this empty. Unprobed entries prevent label-only selection.
    char label[MaxVolumeLabel + 1]{};
};

struct InstallEspAnchor {
    uintptr_t parent = 0;
    PartUuid uuid{};
    uint64_t first = 0;
    uint64_t blocks = 0;
    uint32_t blockSize = 0;
    uint32_t entry = 0;
};

struct VolumeExtent {
    uint64_t start = 0;
    uint64_t length = 0;
    constexpr bool operator==(const VolumeExtent& other) const {
        return start == other.start && length == other.length;
    }
};

struct VolumeAlias {
    uint64_t generation = 0;
    uintptr_t parent = 0;
    uint32_t entry = 0; // zero for the actual whole disk
    constexpr bool operator==(const VolumeAlias& other) const {
        return generation == other.generation && parent == other.parent && entry == other.entry;
    }
};

struct ResolvedVolume {
    VolumeAlias alias{};
    PartUuid uuid{};
    VolumeExtent bytes{};
    VolumeMode mode = VolumeMode::None;
};

enum class ResolveError : uint8_t {
    None, BadConfig, BadInventory, InvalidDisk, InvalidPartition, DuplicateUuid,
    DuplicateEntry, OverlappingExtents, MissingEsp, BadEspAnchor, MissingData,
    AmbiguousDataLabel, UnresolvedDataLabel, DataNotExt2, SystemAccessConflict
};
enum class SpanOperation : uint8_t { Read, Write };
enum class SpanResult : uint8_t {
    Eligible, Stale, UnknownAlias, Empty, InvalidOperation, OutOfBounds,
    Metadata, Unresolved, CrossBoundary, Denied, ReadOnly
};

class RecoveryVolumeAdmission;

// Pure snapshot. The runtime must pin each parent and preserve the generation
// through submission. Rebuild on any topology/probe change; stale aliases
// are rejected. Eligibility does not reserve writes, flush, mount, or do I/O.
class VolumeResolution {
public:
    // loadedEspParent is independently resolved from EFI topology to a
    // pinned current parent. Do not derive it from the desired PARTUUID.
    ResolveError Resolve(const BootInstallVolumes& boot, const AccessPolicy& policy, uint64_t generation,
                         uintptr_t loadedEspParent, const GptDiskCandidate* disks, size_t diskCount,
                         const GptPartitionCandidate* parts, size_t partCount)
    {
        Reset();
        if (!BootInstallVolumesValid(boot) || !ValidPolicy(policy))
            return ResolveError::BadConfig;
        if (!loadedEspParent)
            return ResolveError::BadInventory;
        const auto loaded = LoadInventory(generation, disks, diskCount, parts, partCount);
        if (loaded != ResolveError::None)
            return loaded;

        const InstallEspAnchor anchor{loadedEspParent, ReadUuid(boot.espPartUuid), boot.espStartLba,
                                      boot.espSectors, boot.espBlockSize, boot.espPartitionNumber};
        size_t esp = partCount, data = partCount;
        const auto anchored = SelectEsp(anchor, parts, partCount, diskCount, esp);
        if (anchored != ResolveError::None)
            return anchored;
        const auto mode = boot.dataMatch == BootInstallDataMatch::PartUuid ? DataMatch::PartUuid : DataMatch::Label;
        const auto selected = SelectData(mode, ReadUuid(boot.dataPartUuid), boot.dataLabel,
                                         parts, partCount, esp, data);
        if (selected != ResolveError::None)
            return selected;

        for (size_t i = 0; i < partCount; ++i) {
            const auto& part = parts[i];
            const bool system = i == esp || i == data;
            auto access = DecideVolumeAccess(policy, part.uuid, FindDisk(part.parent, diskCount)->transport,
                                             system);
            if (access.systemConflict || (system && access.mode != VolumeMode::Write))
                return ResolveError::SystemAccessConflict;
            volumes_[i].mode = access.mode;
        }

        Publish(generation, diskCount, partCount, esp, data);
        return ResolveError::None;
    }

    uint64_t Generation() const { return generation_; }
    void RestrictToReadOnly() {
        for (size_t i = 0; i < partitionCount_; ++i)
            if (volumes_[i].mode == VolumeMode::Write)
                volumes_[i].mode = VolumeMode::ReadOnly;
    }
    size_t PartitionCount() const { return partitionCount_; }
    const ResolvedVolume* Partition(size_t index) const
    {
        return index < partitionCount_ ? &volumes_[index] : nullptr;
    }
    const ResolvedVolume* Esp() const { return Partition(esp_); }
    const ResolvedVolume* Data() const { return Partition(data_); }

    SpanResult CheckSpan(VolumeAlias alias, uint64_t offset, uint64_t length,
                         SpanOperation operation) const
    {
        if (!generation_ || alias.generation != generation_)
            return SpanResult::Stale;
        const auto* disk = FindDisk(alias.parent, diskCount_);
        if (!disk)
            return SpanResult::UnknownAlias;
        if (!length)
            return SpanResult::Empty;
        if (operation != SpanOperation::Read && operation != SpanOperation::Write)
            return SpanResult::InvalidOperation;
        if (alias.entry) {
            const auto* part = FindPartition(alias);
            if (!part)
                return SpanResult::UnknownAlias;
            if (offset >= part->bytes.length || length > part->bytes.length - offset)
                return SpanResult::OutOfBounds;
            return Rights(part->mode, operation);
        }
        if (offset >= disk->bytes || length > disk->bytes - offset)
            return SpanResult::OutOfBounds;
        if (offset < disk->usableStart || offset + length > disk->usableEnd)
            return SpanResult::Metadata;
        for (size_t i = 0; i < partitionCount_; ++i) {
            const auto& part = volumes_[i];
            if (part.alias.parent != alias.parent || offset < part.bytes.start || offset >= End(part.bytes))
                continue;
            if (length > End(part.bytes) - offset)
                return SpanResult::CrossBoundary;
            return Rights(part.mode, operation);
        }
        return SpanResult::Unresolved;
    }

private:
    friend class RecoveryVolumeAdmission;

    void Reset()
    {
        generation_ = 0;
        diskCount_ = partitionCount_ = 0;
    }

    void Publish(uint64_t generation, size_t disks, size_t partitions, size_t esp, size_t data)
    {
        esp_ = esp;
        data_ = data;
        diskCount_ = disks;
        partitionCount_ = partitions;
        generation_ = generation;
    }

    ResolveError LoadInventory(uint64_t generation, const GptDiskCandidate* disks, size_t diskCount,
                               const GptPartitionCandidate* parts, size_t partCount)
    {
        Reset();
        if (!generation || !disks || !parts || !diskCount || diskCount > MaxResolvedDisks ||
            !partCount || partCount > MaxResolvedPartitions)
            return ResolveError::BadInventory;
        for (size_t i = 0; i < diskCount; ++i) {
            const auto& disk = disks[i];
            if (!disk.parent || (disk.blockSize != 512 && disk.blockSize != 4096) ||
                !disk.firstUsable || disk.firstUsable > disk.lastUsable ||
                disk.blocks > (~uint64_t{0}) / disk.blockSize || disk.blocks < 3 ||
                disk.lastUsable >= disk.blocks - 1 || disk.transport > VolumeTransport::Removable ||
                FindDisk(disk.parent, i))
                return ResolveError::InvalidDisk;
            disks_[i] = {disk.parent, disk.firstUsable * disk.blockSize,
                         (disk.lastUsable + 1) * disk.blockSize, disk.blocks * disk.blockSize,
                         disk.blockSize, disk.transport};
        }

        for (size_t i = 0; i < partCount; ++i) {
            const auto& part = parts[i];
            const auto* disk = FindDisk(part.parent, diskCount);
            VolumeExtent extent{};
            if (!disk || !part.entry || part.entry > MaxResolvedPartitions ||
                !part.blocks || part.uuid == PartUuid{} || part.type == PartUuid{} ||
                part.filesystem > VolumeFilesystem::Other ||
                (part.filesystem == VolumeFilesystem::Unprobed && part.label[0]) ||
                !ValidLabel(part.label) || !CheckedBytes(part, *disk, extent))
                return ResolveError::InvalidPartition;
            for (size_t j = 0; j < i; ++j) {
                const auto& other = volumes_[j];
                if (part.uuid == other.uuid)
                    return ResolveError::DuplicateUuid;
                if (part.parent != other.alias.parent)
                    continue;
                if (part.entry == other.alias.entry)
                    return ResolveError::DuplicateEntry;
                if (extent.start < End(other.bytes) && other.bytes.start < End(extent))
                    return ResolveError::OverlappingExtents;
            }
            volumes_[i] = {{generation, part.parent, part.entry}, part.uuid, extent, VolumeMode::None};
        }
        return ResolveError::None;
    }

    ResolveError SelectEsp(const InstallEspAnchor& anchor, const GptPartitionCandidate* parts,
                           size_t count, size_t diskCount, size_t& index) const
    {
        index = count;
        if (!anchor.parent || anchor.uuid == PartUuid{})
            return ResolveError::BadEspAnchor;
        for (size_t i = 0; i < count; ++i) {
            const auto& part = parts[i];
            if (!(part.uuid == anchor.uuid))
                continue;
            if (part.parent != anchor.parent || !(part.type == EfiSystemType) ||
                part.filesystem != VolumeFilesystem::Fat || part.entry != anchor.entry ||
                part.first != anchor.first || part.blocks != anchor.blocks ||
                FindDisk(part.parent, diskCount)->blockSize != anchor.blockSize)
                return ResolveError::BadEspAnchor;
            index = i;
            return ResolveError::None;
        }
        return ResolveError::MissingEsp;
    }

    static bool MatchesData(DataMatch match, const PartUuid& uuid,
                            const char (&label)[MaxVolumeLabel + 1], const GptPartitionCandidate& part)
    {
        if (match == DataMatch::PartUuid)
            return part.uuid == uuid;
        return match == DataMatch::Label && label[0] && LabelEqual(part.label, label);
    }

    static ResolveError SelectData(DataMatch match, const PartUuid& uuid,
                                   const char (&label)[MaxVolumeLabel + 1],
                                   const GptPartitionCandidate* parts, size_t count,
                                   size_t esp, size_t& index)
    {
        index = count;
        bool incompleteLabels = false;
        for (size_t i = 0; i < count; ++i) {
            const auto& part = parts[i];
            incompleteLabels |= match == DataMatch::Label && part.filesystem == VolumeFilesystem::Unprobed;
            if (!MatchesData(match, uuid, label, part))
                continue;
            if (index != count)
                return ResolveError::AmbiguousDataLabel;
            index = i;
        }
        if (incompleteLabels)
            return ResolveError::UnresolvedDataLabel;
        if (index == count)
            return ResolveError::MissingData;
        if (index == esp || parts[index].type == EfiSystemType ||
            parts[index].filesystem != VolumeFilesystem::Ext2)
            return ResolveError::DataNotExt2;
        return ResolveError::None;
    }

    static PartUuid ReadUuid(const uint8_t (&bytes)[16])
    {
        PartUuid uuid{};
        for (size_t i = 0; i < sizeof(uuid.bytes); ++i)
            uuid.bytes[i] = bytes[i];
        return uuid;
    }

    struct Disk {
        uintptr_t parent;
        uint64_t usableStart, usableEnd, bytes;
        uint32_t blockSize;
        VolumeTransport transport;
    };
    Disk disks_[MaxResolvedDisks]{};
    ResolvedVolume volumes_[MaxResolvedPartitions]{};
    uint64_t generation_ = 0;
    size_t diskCount_ = 0, partitionCount_ = 0;
    size_t esp_ = 0, data_ = 0;

    const Disk* FindDisk(uintptr_t parent, size_t count) const
    {
        for (size_t i = 0; i < count; ++i)
            if (disks_[i].parent == parent)
                return &disks_[i];
        return nullptr;
    }

    const ResolvedVolume* FindPartition(VolumeAlias alias) const
    {
        for (size_t i = 0; i < partitionCount_; ++i)
            if (volumes_[i].alias.parent == alias.parent && volumes_[i].alias.entry == alias.entry)
                return &volumes_[i];
        return nullptr;
    }

    static uint64_t End(VolumeExtent extent) { return extent.start + extent.length; }

    static bool CheckedBytes(const GptPartitionCandidate& part, const Disk& disk, VolumeExtent& bytes)
    {
        if (part.first > disk.bytes / disk.blockSize ||
            part.blocks > disk.bytes / disk.blockSize - part.first)
            return false;
        bytes = {part.first * disk.blockSize, part.blocks * disk.blockSize};
        return bytes.start >= disk.usableStart && End(bytes) <= disk.usableEnd;
    }

    static bool ValidLabel(const char (&label)[MaxVolumeLabel + 1])
    {
        bool ended = false;
        for (char byte : label) {
            if (!byte)
                ended = true;
            else if (ended || byte < 0x20 || byte > 0x7e)
                return false;
        }
        return !label[MaxVolumeLabel];
    }

    static bool LabelEqual(const char (&a)[MaxVolumeLabel + 1], const char (&b)[MaxVolumeLabel + 1])
    {
        static_assert(MaxVolumeLabel == BootInstallMaxLabelBytes);
        for (size_t i = 0; i <= MaxVolumeLabel; ++i)
            if (a[i] != b[i])
                return false;
        return true;
    }

    static bool ValidList(const AccessUuids& list)
    {
        if (list.count > MaxAccessUuids)
            return false;
        for (size_t i = 0; i < list.count; ++i) {
            if (list.uuids[i] == PartUuid{})
                return false;
            for (size_t j = 0; j < i; ++j)
                if (list.uuids[i] == list.uuids[j])
                    return false;
        }
        return true;
    }

    static bool ValidPolicy(const AccessPolicy& policy)
    {
        return ValidList(policy.none) && ValidList(policy.readOnly) && ValidList(policy.write) &&
               (policy.hasWrite || !policy.write.count) &&
               (policy.removable == VolumeMode::None || policy.removable == VolumeMode::ReadOnly ||
                policy.removable == VolumeMode::Write);
    }

    static SpanResult Rights(VolumeMode mode, SpanOperation op)
    {
        if (mode == VolumeMode::None)
            return SpanResult::Denied;
        if (op != SpanOperation::Read && mode != VolumeMode::Write)
            return SpanResult::ReadOnly;
        return SpanResult::Eligible;
    }
};

} // namespace brook::install_boot
