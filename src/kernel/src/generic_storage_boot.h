#pragma once

#include "boot_protocol/boot_install_access.h"
#include "boot_protocol/boot_install_storage.h"
#include "strict_gpt_inventory.h"
#include "../../shared/update/install_recovery_storage.h"

namespace brook {

inline bool GenericSataAnchorMatches(const BootInstallStorage& anchor, unsigned segment,
                                     unsigned bus, unsigned device, unsigned function, unsigned port) {
    return BootInstallStorageValid(anchor) && anchor.segment == segment && anchor.bus == bus &&
           anchor.device == device && anchor.function == function && anchor.port == port;
}

inline install_boot::PartUuid GenericPartUuid(const uint8_t* bytes) {
    install_boot::PartUuid uuid{};
    for (unsigned i = 0; i < sizeof(uuid.bytes); ++i) uuid.bytes[i] = bytes[i];
    return uuid;
}

inline bool GenericSataVolumeHandoffMatches(const BootInstallStorage& anchor,
                                            const BootInstallVolumes& volumes,
                                            const BootInstallAccess& access) {
    return BootInstallStorageValid(anchor) && BootInstallVolumesValid(volumes) &&
           BootInstallStorageEspMatches(anchor, volumes) && BootInstallAccessValid(access, volumes) &&
           volumes.dataMatch == BootInstallDataMatch::PartUuid;
}

// The standard installer uses 128 entries of 128 bytes. Larger entry arrays
// are unsupported in this bootstrap path and never partially interpreted.
struct GenericSataInventory {
    static constexpr uint32_t TableBytes = 16384;
    install_boot::GptDiskCandidate disk{};
    install_boot::GptPartitionCandidate parts[install_boot::MaxResolvedPartitions]{};
    size_t count = 0;
    alignas(16) uint8_t primary[TableBytes]{};
    alignas(16) uint8_t backup[TableBytes]{};

    template <typename Read>
    bool Scan(uintptr_t parent, uint64_t sectors, uint32_t blockSize, Read read) {
        using namespace install_boot;
        count = 0;
        if (!parent || blockSize != 512 || sectors < 68 || sectors > (~uint64_t{0}) / 512)
            return false;
        uint8_t sector[512];
        if (!read(0, sector, 512) || StrictGptProtectiveMbr(sector, sectors) != StrictMbrResult::Protective)
            return false;
        StrictGptHeader a{}, b{};
        if (!read(512, sector, 512) ||
            StrictGptCheckHeader(sector, 512, sectors, false, a) != StrictGptResult::Ok ||
            !read((sectors - 1) * 512, sector, 512) ||
            StrictGptCheckHeader(sector, 512, sectors, true, b) != StrictGptResult::Ok)
            return false;
        const uint32_t bytes = a.count * a.entrySize;
        if (bytes > TableBytes || b.count * b.entrySize != bytes ||
            !read(a.entriesLba * 512, primary, bytes) || !read(b.entriesLba * 512, backup, bytes) ||
            StrictGptCheckCopies(a, primary, b, backup, bytes) != StrictGptResult::Ok)
            return false;

        size_t entries = 0;
        for (uint32_t i = 0; i < a.count; ++i) {
            const uint8_t* raw = primary + i * a.entrySize;
            if (StrictAllZero(raw, 16)) continue;
            if (entries == MaxResolvedPartitions) return false;
            auto& part = parts[entries++];
            const uint64_t start = StrictLe64(raw + 32), blocks = StrictLe64(raw + 40) - start + 1;
            part = {parent, i + 1, start, blocks, GenericPartUuid(raw + 16), GenericPartUuid(raw)};
            if (!Probe(part, read, sector)) return false;
        }
        disk = {parent, sectors, a.firstUsable, a.lastUsable, blockSize, VolumeTransport::Internal};
        count = entries;
        return count != 0;
    }

private:
    template <typename Read>
    static bool Probe(install_boot::GptPartitionCandidate& part, Read read, uint8_t (&sector)[512]) {
        using namespace install_boot;
        const uint64_t start = part.first * 512;
        if (part.type == EfiSystemType) {
            if (!read(start, sector, 512)) return false;
            const unsigned bytesPerSector = unsigned(sector[11]) | (unsigned(sector[12]) << 8);
            const unsigned cluster = sector[13], reserved = unsigned(sector[14]) | (unsigned(sector[15]) << 8);
            const unsigned smallCount = unsigned(sector[19]) | (unsigned(sector[20]) << 8);
            const uint32_t fsBlocks = smallCount ? smallCount : StrictLe32(sector + 32);
            if ((sector[0] == 0xeb || sector[0] == 0xe9) && sector[510] == 0x55 && sector[511] == 0xaa &&
                bytesPerSector == 512 && cluster && cluster <= 64 && !(cluster & (cluster - 1)) &&
                reserved && sector[16] == 2 && sector[21] == 0xf8 &&
                fsBlocks > reserved && fsBlocks <= part.blocks) {
                part.filesystem = VolumeFilesystem::Fat;
                return true;
            }
        }
        if (part.blocks >= 3) {
            if (!read(start + 1024, sector, 512)) return false;
            if (sector[56] == 0x53 && sector[57] == 0xef) {
                const uint32_t blockShift = StrictLe32(sector + 24);
                const uint32_t blockCount = StrictLe32(sector + 4);
                const uint32_t revision = StrictLe32(sector + 76);
                const uint32_t compat = StrictLe32(sector + 92);
                const uint32_t incompat = StrictLe32(sector + 96);
                // Ext2 uses the filetype incompatibility bit. Reject volumes
                // requiring journal recovery, extents or other ext3/4 semantics.
                if (blockShift <= 2 && blockCount && revision <= 1 && !(compat & 4) &&
                    !(incompat & ~uint32_t{2}) && (uint64_t(blockCount) << (blockShift + 1)) <= part.blocks) {
                    part.filesystem = VolumeFilesystem::Ext2;
                    for (unsigned i = 0; i < MaxVolumeLabel && sector[120 + i]; ++i)
                        part.label[i] = char(sector[120 + i]);
                    return true;
                }
            }
        }
        part.filesystem = VolumeFilesystem::Other;
        return true;
    }
};

inline install_boot::ResolveError PrepareGenericInitialStorage(const GenericSataInventory& inventory,
    const BootInstallStorage& storage, bool recovery, uint64_t generation,
    const BootInstallVolumes* volumes, const BootInstallAccess* access,
    install_boot::VolumeResolution& normal, install_boot::RecoveryVolumeAdmission& repair) {
    using namespace install_boot;
    if (!BootInstallStorageValid(storage))
        return ResolveError::BadEspAnchor;
    if (recovery) {
        // Recovery receives no normal access config. Admit only the anchored
        // ESP until an independent read confirms the other rights.
        const InstallEspAnchor anchor{inventory.disk.parent, GenericPartUuid(storage.espPartUuid),
            storage.espStartLba, storage.espSectors, storage.espBlockSize, storage.espPartitionNumber};
        for (size_t i = 0; i < inventory.count; ++i) {
            if (inventory.parts[i].entry != anchor.entry)
                continue;
            const auto result = repair.Prepare(generation, anchor, nullptr, nullptr, &inventory.disk, 1,
                                               &inventory.parts[i], 1);
            return result == ResolveError::None ? repair.EspStatus() : result;
        }
        return ResolveError::BadEspAnchor;
    }
    if (!volumes || !access || !GenericSataVolumeHandoffMatches(storage, *volumes, *access))
        return ResolveError::BadConfig;
    const auto result = normal.Resolve(*volumes, access->policy, generation, inventory.disk.parent,
                                      &inventory.disk, 1, inventory.parts, inventory.count);
    if (result == ResolveError::None)
        normal.RestrictToReadOnly();
    return result;
}

void GenericBootStorageInitialize(const BootInstallStorage&, bool recovery);

} // namespace brook
