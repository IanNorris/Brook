#pragma once

#include "nv_gsp_chip.h"

namespace brook::nvgsp {

constexpr uint32_t kMmuTrigger = 1u << 31;
constexpr uint32_t kMmuAllVa = 1u << 0;
constexpr uint32_t kMmuSysMembar = 1u << 6;
constexpr uint32_t kMmuAckGlobal = 1u << 7;
constexpr uint64_t kMmuTimeoutUs = 2000000;

enum class MmuStatus { Complete, PriorBusy, PriorFramebuffer, Framebuffer, Trigger, RegisterUnavailable, InvalidPdb };

struct MmuResult {
    MmuStatus status;
    uint32_t word;
    uint64_t elapsed_us;
};

template<class Bus>
MmuResult MmuWaitClear(Bus& bus, uint32_t reg, uint32_t busy, MmuStatus timeout,
                       uint64_t budget = kMmuTimeoutUs) {
    const uint64_t start = bus.now_us();
    for (;;) {
        const uint32_t word = bus.rd32(reg);
        const uint64_t elapsed = bus.now_us() - start;
        if (word == ~uint32_t{0}) return {MmuStatus::RegisterUnavailable, word, elapsed};
        if (!(word & busy)) return {MmuStatus::Complete, word, elapsed};
        if (elapsed >= budget) return {timeout, word, elapsed};
        bus.udelay(10);
    }
}

// The caller serializes the MMU registers and all PRAMIN table updates.
// TU102 PAGE_ALL with CACHE_LEVEL=ALL covers the PTEs and parent PDEs,
// including a PD0 leaf that was replaced by a small-page table.
template<class Bus>
MmuResult RenderMmuInvalidate(Bus& bus, const ChipOps& c, uint64_t pdb,
                              bool downgrade, uint64_t fb_budget) {
    if (!pdb || (pdb & 0xfff) || pdb >= (1ull << 60))
        return {MmuStatus::InvalidPdb, 0, 0};
    auto result = MmuWaitClear(bus, c.reg_mmu_inval_trigger, kMmuTrigger, MmuStatus::PriorBusy);
    if (result.status != MmuStatus::Complete) return result;
    result = MmuWaitClear(bus, c.reg_fb_flush, 2, MmuStatus::PriorFramebuffer, fb_budget);
    if (result.status != MmuStatus::Complete) return result;
    bus.wr32(c.reg_fb_flush, 1);
    result = MmuWaitClear(bus, c.reg_fb_flush, 2, MmuStatus::Framebuffer, fb_budget);
    if (result.status != MmuStatus::Complete) return result;
    uint32_t command = kMmuTrigger | kMmuAllVa;
    // The external render VAS root lives in VIDMEM (aperture bit 1 = 0).
    bus.wr32(c.reg_mmu_inval_pdb_lo, uint32_t(pdb >> 8));
    bus.wr32(c.reg_mmu_inval_pdb_hi, uint32_t(pdb >> 40));
    if (downgrade) command |= kMmuSysMembar | kMmuAckGlobal;
    bus.wr32(c.reg_mmu_inval_trigger, command);
    return MmuWaitClear(bus, c.reg_mmu_inval_trigger, kMmuTrigger, MmuStatus::Trigger);
}

// RM first stops use of this VAS. The PDB is still reserved and can be
// invalidated by address before its table pages and backing are reused.
template<class Close, class Invalidate>
bool RetireRenderVas(Close close, Invalidate invalidate) {
    return close() && invalidate();
}

} // namespace brook::nvgsp
