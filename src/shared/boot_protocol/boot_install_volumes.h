#pragma once

#include <stdint.h>

namespace brook {

// Fixed-width optional handoff for generic signed installers. The fields
// identify volumes for later checked resolution. They grant no write authority.
inline constexpr uint16_t BootInstallVolumesVersion = 1;
inline constexpr uint32_t BootInstallVolumesEspAnchor = 1u << 0;
inline constexpr unsigned BootInstallMaxWriteVolumes = 8;
inline constexpr unsigned BootInstallMaxLabelBytes = 16;

enum class BootInstallDataMatch : uint8_t { PartUuid = 1, Label = 2 };

struct BootInstallVolumes {
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint64_t espStartLba;
    uint64_t espSectors;
    uint32_t espBlockSize;
    uint32_t espPartitionNumber;
    uint8_t espPartUuid[16];
    uint8_t dataPartUuid[16];
    uint8_t writePartUuids[BootInstallMaxWriteVolumes][16];
    char dataLabel[BootInstallMaxLabelBytes + 1];
    BootInstallDataMatch dataMatch;
    uint8_t writeCount;
    uint8_t reserved[5];
};
static_assert(sizeof(BootInstallVolumes) == 216);
static_assert(__builtin_offsetof(BootInstallVolumes, espPartUuid) == 32);
static_assert(__builtin_offsetof(BootInstallVolumes, writePartUuids) == 64);
static_assert(__builtin_offsetof(BootInstallVolumes, dataMatch) == 209);

constexpr bool BootInstallUuidEqual(const uint8_t (&left)[16], const uint8_t (&right)[16]) {
    for (unsigned i = 0; i < 16; ++i)
        if (left[i] != right[i]) return false;
    return true;
}

constexpr bool BootInstallVolumesValid(const BootInstallVolumes& volumes) {
    const uint8_t zeroUuid[16]{};
    if (volumes.version != BootInstallVolumesVersion || volumes.size != sizeof(volumes) ||
        volumes.flags != BootInstallVolumesEspAnchor ||
        (volumes.espBlockSize != 512 && volumes.espBlockSize != 4096) ||
        !volumes.espStartLba || !volumes.espSectors || !volumes.espPartitionNumber ||
        volumes.espStartLba > ~uint64_t{0} / volumes.espBlockSize ||
        volumes.espSectors > ~uint64_t{0} / volumes.espBlockSize - volumes.espStartLba ||
        BootInstallUuidEqual(volumes.espPartUuid, zeroUuid) ||
        volumes.writeCount > BootInstallMaxWriteVolumes) return false;

    for (uint8_t bytes : volumes.reserved)
        if (bytes) return false;
    for (unsigned i = 0; i < BootInstallMaxWriteVolumes; ++i) {
        const auto& uuid = volumes.writePartUuids[i];
        const bool listed = i < volumes.writeCount;
        const bool nonzero = !BootInstallUuidEqual(uuid, zeroUuid);
        if (listed != nonzero) return false;
        if (!listed) continue;
        for (unsigned j = 0; j < i; ++j)
            if (BootInstallUuidEqual(uuid, volumes.writePartUuids[j])) return false;
    }

    if (volumes.dataMatch == BootInstallDataMatch::PartUuid) {
        if (BootInstallUuidEqual(volumes.dataPartUuid, zeroUuid) ||
            BootInstallUuidEqual(volumes.dataPartUuid, volumes.espPartUuid)) return false;
        for (char c : volumes.dataLabel)
            if (c) return false;
        return true;
    }
    if (volumes.dataMatch != BootInstallDataMatch::Label ||
        !BootInstallUuidEqual(volumes.dataPartUuid, zeroUuid) ||
        !volumes.dataLabel[0] || volumes.dataLabel[0] == ' ' ||
        volumes.dataLabel[BootInstallMaxLabelBytes]) return false;
    bool ended = false;
    for (char c : volumes.dataLabel) {
        if (!c) ended = true;
        else if (ended || c < 0x20 || c > 0x7e) return false;
    }
    return true;
}

} // namespace brook
