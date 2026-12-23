#pragma once
// The register read the PCI formatter makes for one function (hw_inventory.cpp). Offsets below 0x100 are
// legacy configuration space, read through the configuration port. From 0x100 up they come from the one
// mapped ECAM page, when the function has extended space; past that page (offset >= 0x1000) there is
// nothing to read, and the register reads as all ones. A capability in the last bytes of the page (a
// resizable BAR at 0xff8, say) makes the formatter ask for the dwords after it, so the read must stop at
// the page edge instead of indexing past it (review #58, item 1.5).
#include <stdint.h>

namespace brook {

constexpr uint32_t HwEcamPageBytes = 0x1000;
constexpr uint32_t HwLegacyConfigBytes = 0x100;
constexpr uint32_t HwUnreadableRegister = 0xffffffffu;

// legacyRead(offset) reads one dword below HwLegacyConfigBytes; ecamPage holds the mapped page as dwords.
template <class LegacyRead>
inline uint32_t HwReadConfigDword(uint16_t offset, bool extended, const volatile uint32_t* ecamPage,
                                  LegacyRead legacyRead) {
    if (offset >= HwEcamPageBytes) return HwUnreadableRegister;
    if (offset >= HwLegacyConfigBytes) return extended ? ecamPage[offset / 4] : HwUnreadableRegister;
    return legacyRead(offset);
}

}  // namespace brook
