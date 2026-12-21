#pragma once
// Shared facade adapter for both TRIM parity executables.
#include "rust_facade/Ext2TrimPlan.h"

namespace brook::ext2_trim_parity {

// The Rust port's answers, through the facades with the original signatures.
struct RustImpl {
    static bool Parse(const char* s, uint32_t n, brook::SsdTrimRequest& out) {
        return brook::rust_facade::SsdTrimParseRequest(s, n, out);
    }
    static uint16_t PayloadLimit(const uint8_t* p, uint32_t n) { return brook::rust_facade::AtaTrimPayloadLimit(p, n); }
    static bool PlanTrim(brook::AhciReadPlan& out, uint16_t b, uint16_t l, uint64_t dma, bool dma64) {
        return brook::rust_facade::AhciPlanTrim(out, b, l, dma, dma64);
    }
    template<class Submit> static bool Visit(const brook::TrimRange* r, uint32_t c, brook::TrimRange p,
                                             const brook::TrimRange* res, uint32_t rc, uint8_t* scratch,
                                             uint32_t sb, uint16_t lim, Submit submit) {
        return brook::rust_facade::TrimVisitPayloads(r, c, p, res, rc, scratch, sb, lim, submit);
    }
    static bool Validate(const brook::LargeExt2Geometry& g, brook::TrimRange p, uint32_t group, uint32_t ipg,
                         const uint8_t* desc, const uint8_t* disk, const uint8_t* cached, uint32_t bytes,
                         brook::Ext2TrimGroup& out) {
        return brook::rust_facade::Ext2TrimValidateGroup(g, p, group, ipg, desc, disk, cached, bytes, out);
    }
    template<class Read, class Emit> static brook::Ext2TrimScanResult Scan(brook::TrimRange p, const uint8_t* uuid,
                                                                          uint32_t minBlocks, brook::Ext2TrimScan& scratch,
                                                                          Read read, Emit emit) {
        return brook::rust_facade::Ext2TrimScanClean(p, uuid, minBlocks, scratch, read, emit);
    }
};

} // namespace brook::ext2_trim_parity
