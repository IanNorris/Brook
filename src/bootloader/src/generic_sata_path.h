#pragma once

#include "recovery_device_path.h"

namespace brook::bootloader {

struct GenericSataPath {
    RecoveryEspPath esp{};
    uint32_t sataOffset = 0;
    uint8_t device = 0, function = 0, port = 0;
};

// This first transport profile accepts a PCI root with one or more PCI
// nodes, followed by a directly attached SATA drive and exactly one GPT
// partition. A short-form boot option is not a loaded device handle path.
inline bool ParseGenericSataPath(const uint8_t* path, uint32_t bytes, GenericSataPath& out) {
    out = {};
    GenericSataPath candidate{};
    if (!RecoveryParseEspPath(path, bytes, candidate.esp)) return false;
    constexpr uint32_t RootBytes = 12, PciBytes = 6, SataBytes = 10;
    if (candidate.esp.parentPrefixBytes < RootBytes + PciBytes + SataBytes ||
        path[0] != 2 || path[1] != 1 || path[2] != RootBytes || path[3] ||
        path[4] != 0xd0 || path[5] != 0x41 || (path[6] != 0x03 && path[6] != 0x08) ||
        path[7] != 0x0a) return false; // PNP0A03 PCI or PNP0A08 PCIe root bridge
    candidate.sataOffset = candidate.esp.parentPrefixBytes - SataBytes;
    for (uint32_t offset = RootBytes; offset < candidate.sataOffset; offset += PciBytes) {
        if (candidate.sataOffset - offset < PciBytes ||
            path[offset] != 1 || path[offset + 1] != 1 || path[offset + 2] != PciBytes ||
            path[offset + 3] || path[offset + 4] >= 8 || path[offset + 5] >= 32) return false;
        candidate.function = path[offset + 4];
        candidate.device = path[offset + 5];
    }
    const auto* sata = path + candidate.sataOffset;
    if (sata[0] != 3 || sata[1] != 0x12 || sata[2] != SataBytes || sata[3] ||
        sata[4] >= 32 || sata[5] || sata[6] != 0xff || sata[7] != 0xff ||
        sata[8] || sata[9]) return false;
    candidate.port = sata[4];
    out = candidate;
    return true;
}

} // namespace brook::bootloader
