#pragma once
#include <stddef.h>
#include <stdint.h>

namespace brook::nvgsp {

// NV2080_CTRL_INTERNAL_INTR_GET_KERNEL_TABLE, RM 570.144. The GR0
// engine index is versioned independently of RM_ENGINE_TYPE_GR0.
constexpr uint32_t kRmGetInterruptTable = 0x20800a5c;
constexpr uint16_t kRm570McGr0 = 84;
constexpr uint32_t kTuringVfnVectors = 8 * 32;

struct RmInterruptEntry {
    uint16_t engineIdx, reserved;
    uint32_t pmcMask, stall, nonstall;
};
struct RmInterruptTable {
    uint32_t count;
    RmInterruptEntry entries[128];
    uint8_t subtreeMap[7][2];
};
static_assert(sizeof(RmInterruptEntry) == 16 && offsetof(RmInterruptEntry, nonstall) == 12);
static_assert(offsetof(RmInterruptTable, subtreeMap) == 2052 && sizeof(RmInterruptTable) == 2068);

constexpr uint32_t TuringVfnLeafStatus(uint32_t vector) {
    return 0xb81000u + (vector / 32) * sizeof(uint32_t);
}
constexpr uint32_t TuringVfnLeafMask(uint32_t vector) {
    return uint32_t(1) << (vector % 32);
}

// NV_PCFG (0x088000) + NV_XVE_CYA_2 (0x704). Plain PCI MSI
// consumes the write as an EOI; MSI-X uses the VFN retrigger path.
constexpr uint32_t kTuringMsiRearm = 0x088704u;

inline void AckTuringCompletion(volatile uint32_t* topDisable, volatile uint32_t* leaf,
                                volatile uint32_t* topEnable, volatile uint32_t* rearm,
                                uint32_t topBit, uint32_t leafBit) {
    *topDisable = topBit;
    if (rearm) *rearm = 0;
    *leaf = leafBit;
    *topEnable = topBit;
    (void)*topEnable;
}

constexpr uint32_t kVfnTopStatus = 0xb81600u;
constexpr uint32_t kVfnTopEnable = 0xb81608u;
constexpr uint32_t kVfnTopDisable = 0xb81610u;
constexpr uint32_t TuringVfnTopMask(uint32_t vector) {
    return uint32_t(1) << (vector / 64);
}

inline bool CanOwnCompletionTree(uint32_t vector, uint32_t topEnabled, uint32_t topPending,
                                uint32_t lowLeafEnabled, uint32_t highLeafEnabled) {
    if (vector >= kTuringVfnVectors || topEnabled) return false;
    // The successful software probe may leave the selected subtree pending.
    if (topPending & ~TuringVfnTopMask(vector)) return false;
    const uint64_t enabled = uint64_t(lowLeafEnabled) | (uint64_t(highLeafEnabled) << 32);
    return !(enabled & ~(uint64_t(1) << (vector % 64)));
}

struct GrCompletionRoute {
    uint32_t vector = 0;
    const char* error = nullptr;
    bool notificationTree = false;
};

inline GrCompletionRoute FindGrCompletionRoute(const RmInterruptTable& table) {
    if (table.count > sizeof(table.entries) / sizeof(table.entries[0]))
        return {0, "invalid interrupt table count"};
    const RmInterruptEntry* gr = nullptr;
    for (uint32_t i = 0; i < table.count; ++i) {
        if (table.entries[i].engineIdx != kRm570McGr0) continue;
        if (gr) return {0, "duplicate GR0 interrupt entry"};
        gr = &table.entries[i];
    }
    if (!gr) return {0, "GR0 interrupt entry missing"};
    if (gr->nonstall >= kTuringVfnVectors) return {0, "GR0 non-stall vector unavailable"};
    for (uint32_t i = 0; i < table.count; ++i) {
        if (table.entries[i].stall == gr->nonstall)
            return {0, "non-stall vector aliases a stall vector"};
    }
    constexpr uint32_t engineNotification = 2;
    const auto* range = table.subtreeMap[engineNotification];
    const uint32_t subtree = gr->nonstall / 64;
    return {gr->nonstall, nullptr, range[0] <= subtree && subtree <= range[1] &&
            range[1] < kTuringVfnVectors / 64};
}

} // namespace brook::nvgsp
