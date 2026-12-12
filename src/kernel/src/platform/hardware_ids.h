#pragma once
// platform/hardware_ids.h -- the exact PCI identities Brook's hardware-specific
// code was written against, as constants and constexpr tuple checks. No
// dependencies, so low-level headers (pci.h, intel_bdw_inventory.h) can use
// them; platform/identity.h builds the named platform predicates on top.
// Host-tested in src/tests/test_platform_identity.
#include <stdint.h>

namespace brook::platform {

// The exact identities Brook's hardware-specific code was written against.
// Call sites use these instead of inline vendor/device constants.

// Dell XPS 13 9343 Broadwell GT2 iGPU: 00:02.0 8086:1616 rev 9, 1028:0665.
constexpr uint16_t BdwGt2Vendor = 0x8086, BdwGt2Device = 0x1616;
constexpr uint8_t BdwGt2DellRevision = 9;
constexpr uint16_t DellSubVendor = 0x1028, Xps9343SubDevice = 0x0665;
constexpr bool BdwGt2DellIds(uint16_t vendor, uint16_t device, uint8_t revision, uint16_t subVendor,
                             uint16_t subDevice) {
    return vendor == BdwGt2Vendor && device == BdwGt2Device && revision == BdwGt2DellRevision &&
           subVendor == DellSubVendor && subDevice == Xps9343SubDevice;
}
// The same GPU, any revision (callers that also check class and header).
constexpr bool BdwGt2DellBoardIds(uint16_t vendor, uint16_t device, uint16_t subVendor, uint16_t subDevice) {
    return vendor == BdwGt2Vendor && device == BdwGt2Device && subVendor == DellSubVendor &&
           subDevice == Xps9343SubDevice;
}
// NVIDIA TU104 (RTX 2080 desktop): 10de:1e87.
constexpr uint16_t NvidiaVendor = 0x10de, Tu104Device = 0x1e87;
constexpr bool Tu104Ids(uint16_t vendor, uint16_t device) { return vendor == NvidiaVendor && device == Tu104Device; }
// Lynx Point-LP xHCI (the Dell's USB controller): 8086:9cb1.
constexpr uint16_t IntelVendor = 0x8086, LynxPointLpXhciDevice = 0x9cb1;
constexpr bool LynxPointLpXhciIds(uint16_t vendor, uint16_t device) {
    return vendor == IntelVendor && device == LynxPointLpXhciDevice;
}
// Lynx Point-LP LPC bridge (00:1f.0) and HD Audio controller: 8086:9cc3, 8086:9ca0.
constexpr uint16_t LynxPointLpLpcDevice = 0x9cc3, LynxPointLpHdaDevice = 0x9ca0;
constexpr bool LynxPointLpLpcIds(uint16_t vendor, uint16_t device) {
    return vendor == IntelVendor && device == LynxPointLpLpcDevice;
}
// Broadwell-U host bridge on the Dell board (00:00.0): 8086:1604 rev 9, 1028:0665.
constexpr uint16_t BdwHostBridgeDevice = 0x1604;
constexpr bool BdwHostBridgeDellIds(uint16_t vendor, uint16_t device, uint8_t revision, uint16_t subVendor,
                                    uint16_t subDevice) {
    return vendor == IntelVendor && device == BdwHostBridgeDevice && revision == BdwGt2DellRevision &&
           subVendor == DellSubVendor && subDevice == Xps9343SubDevice;
}
// PCI config dword 0x2c (subsystem device << 16 | subsystem vendor) on Dell XPS 13 9343 functions.
constexpr uint32_t Xps9343SubsystemDword = uint32_t(Xps9343SubDevice) << 16 | DellSubVendor;
// PCI config dword 0 (device << 16 | vendor).
constexpr uint32_t PciIdDword(uint16_t vendor, uint16_t device) { return uint32_t(device) << 16 | vendor; }

} // namespace brook::platform
