#pragma once

#include "boot_install_volumes.h"

namespace brook {

inline constexpr uint16_t BootInstallStorageVersion = 1;
inline constexpr uint32_t BootInstallStorageSata = 1u << 0;

// Observed firmware identity. This record carries no data selector or policy.
struct BootInstallStorage {
    uint16_t version, size;
    uint32_t flags;
    uint64_t espStartLba, espSectors;
    uint8_t espPartUuid[16];
    uint32_t espBlockSize, espPartitionNumber;
    uint16_t segment;
    uint8_t bus, device, function, port;
    uint8_t reserved[2];
};
static_assert(sizeof(BootInstallStorage) == 56);
static_assert(__builtin_offsetof(BootInstallStorage, espPartUuid) == 24);
static_assert(__builtin_offsetof(BootInstallStorage, segment) == 48);

constexpr bool BootInstallStorageValid(const BootInstallStorage& storage) {
    return storage.version == BootInstallStorageVersion && storage.size == sizeof(storage) &&
           storage.flags == BootInstallStorageSata && storage.device < 32 && storage.function < 8 &&
           storage.port < 32 && !storage.reserved[0] && !storage.reserved[1] &&
           BootInstallEspExtentValid(storage.espStartLba, storage.espSectors, storage.espBlockSize,
                                     storage.espPartitionNumber, storage.espPartUuid);
}

constexpr bool BootInstallStorageEspMatches(const BootInstallStorage& storage,
                                            const BootInstallVolumes& volumes) {
    return storage.espStartLba == volumes.espStartLba && storage.espSectors == volumes.espSectors &&
           storage.espBlockSize == volumes.espBlockSize &&
           storage.espPartitionNumber == volumes.espPartitionNumber &&
           BootInstallUuidEqual(storage.espPartUuid, volumes.espPartUuid);
}

} // namespace brook
