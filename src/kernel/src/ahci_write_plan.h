#pragma once
#include "ahci_read_plan.h"
#include "ata_identify.h"

namespace brook {
// Private generic writes pin a whole-sector extent. Check both the byte
// request and every resulting DMA command, including partial-sector RMWs.
inline bool AhciCheckedDataContains(uint64_t start, uint64_t extent, uint64_t offset, uint64_t bytes)
{
    return extent && !(start % 512) && !(extent % 512) && start <= ~uint64_t{0} - extent &&
           bytes && offset >= start && offset - start < extent && bytes <= extent - (offset - start);
}

inline bool AhciCheckedDataWritePlan(const AhciReadPlan& plan, uint32_t bytes, uint64_t start,
                                    uint64_t extent)
{
    if (plan.fis[2] != 0x35 || !bytes || bytes > 65536) return false;
    const auto* fis = plan.fis;
    const uint64_t lba = uint64_t(fis[4]) | (uint64_t(fis[5]) << 8) | (uint64_t(fis[6]) << 16) |
                         (uint64_t(fis[8]) << 24) | (uint64_t(fis[9]) << 32) | (uint64_t(fis[10]) << 40);
    const uint32_t sectors = uint32_t(fis[12]) | (uint32_t(fis[13]) << 8);
    return sectors * 512 == bytes && AhciCheckedDataContains(start, extent, lba * 512, bytes);
}

// Pure command descriptions. Submission still requires driver admission.
inline bool AhciPlanWrite(AhciReadPlan& out, uint64_t lba, uint32_t sectors,
                          uint64_t diskSectors, uint64_t dma, bool dma64) {
    if(!AhciPlanRead(out,lba,sectors,diskSectors,dma,dma64))return false;
    out.fis[2]=0x35; // WRITE DMA EXT
    out.commandFlags |= 1u<<6; // host to device
    return true;
}

// Require an explicitly advertised, valid FLUSH CACHE EXT capability before
// admitting durable writes. The 20-byte FIS has no associated data or PRDT.
inline bool AtaSupportsFlushExt(const uint8_t* identify, uint32_t bytes) {
    if(!identify || bytes<512)return false;
    return (AtaIdentifyWord(identify,83)&0xe000u)==0x6000u;
}
inline bool AhciPlanFlush(AhciReadPlan& out, bool flushExtSupported) {
    out={};
    if(!flushExtSupported)return false;
    out.commandFlags=5;
    out.fis[0]=0x27;out.fis[1]=0x80;out.fis[2]=0xea; // FLUSH CACHE EXT
    return true;
}
} // namespace brook
