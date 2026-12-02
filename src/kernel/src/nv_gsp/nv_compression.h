#pragma once
// TU10x colour/Z compression admission (`nv-drm-compression`).
//
// On Turing under GSP-RM, RM sets up the compbit backing store for all of VRAM at boot with
// a 1:1 physical-to-comptag mapping, so a client only writes a compressible PTE kind plus
// COMPTAGLINE = 1 + PA[35:16] (nv_gmmu.h Tu102Comptagline). This header checks, once per
// boot, that the running RM really uses that policy before the kernel writes such PTEs.
//
// NV2080_CTRL_CMD_INTERNAL_MEMSYS_GET_STATIC_CONFIG (0x20800a1c) on the internal
// client/subdevice. Layout from open-gpu-kernel-modules 570.144
// (src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080internal.h), the version Brook's pinned
// GSP-RM firmware and nvrm_r570.h headers come from. The 620.73.04 struct is identical.
#include <stddef.h>
#include <stdint.h>

namespace brook::nvgsp {

namespace rm570 {
constexpr uint32_t NV2080_CTRL_CMD_INTERNAL_MEMSYS_GET_STATIC_CONFIG = 0x20800a1cu;
struct MemsysStaticConfig {
    uint8_t bOneToOneComptagLineAllocation;
    uint8_t bUseOneToFourComptagLineAllocation;
    uint8_t bUseRawModeComptaglineAllocation;
    uint8_t bDisableCompbitBacking;
    uint8_t bDisablePostL2Compression;
    uint8_t bEnabledEccFBPA;
    uint8_t bL2PreFill;
    uint8_t pad07;
    uint64_t l2CacheSize;          // NV_DECLARE_ALIGNED(NvU64, 8)
    uint8_t bFbpaPresent;
    uint8_t pad11[3];
    uint32_t comprPageSize;        // bytes covered by one comptag
    uint32_t comprPageShift;
    uint32_t ramType;
    uint32_t ltcCount;
    uint32_t ltsPerLtcCount;
};
static_assert(offsetof(MemsysStaticConfig, l2CacheSize) == 8);
static_assert(offsetof(MemsysStaticConfig, bFbpaPresent) == 16);
static_assert(offsetof(MemsysStaticConfig, comprPageSize) == 20);
static_assert(offsetof(MemsysStaticConfig, comprPageShift) == 24);
static_assert(offsetof(MemsysStaticConfig, ltsPerLtcCount) == 36);
static_assert(sizeof(MemsysStaticConfig) == 40);
}  // namespace rm570

struct CompressionInputs {
    bool requested = false;        // flag on, or /etc/nv-drm-compression
    uint16_t chipset = 0;          // BOOT0 implementation (0x164 = TU104)
    bool page_experiment = false;  // VmPages runtime bindings (nv-drm-pages)
    uint8_t max_page_shift = 12;   // 16 = 64 KiB, 21 = 2 MiB
    bool rm_ok = false;            // the GET_STATIC_CONFIG control succeeded
    rm570::MemsysStaticConfig rm{};
};

// nullptr: admitted. Otherwise the reason compression stays off.
inline const char* CompressionRefusal(const CompressionInputs& in) {
    if (!in.requested) return "not requested";
    // Ampere and later compress without comptag lines; only the Turing scheme is implemented.
    if ((in.chipset & 0x1f0) != 0x160) return "not a TU10x GPU";
    if (!in.page_experiment || in.max_page_shift < 16)
        return "needs nv-drm-pages 64k or 2m (compressed kinds need 64 KiB or 2 MiB leaves)";
    if (!in.rm_ok) return "RM MEMSYS_GET_STATIC_CONFIG failed";
    if (!in.rm.bOneToOneComptagLineAllocation) return "RM does not use 1:1 comptag lines";
    if (in.rm.bUseOneToFourComptagLineAllocation || in.rm.bUseRawModeComptaglineAllocation)
        return "RM uses a different comptag line policy";
    if (in.rm.bDisableCompbitBacking) return "RM compbit backing store is disabled";
    if (in.rm.comprPageShift != 16 || in.rm.comprPageSize != 0x10000) return "RM compression page is not 64 KiB";
    return nullptr;
}

}  // namespace brook::nvgsp
