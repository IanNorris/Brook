#pragma once
// Shared facade adapter for the TRIM parity executables (task #48, #60). The corpora run on the C++
// reference copies (brook::cpp_reference), and the facades take the kernel's types. The types have the
// same layout, which the static_asserts below check field by field, so the conversions are exact.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "../reference/ext2_trim_plan.h"
#include "rust_facade/Ext2TrimPlan.h"

namespace brook::ext2_trim_parity {

namespace ref = brook::cpp_reference;

// TrimRange: two uint64_t fields, lba then sectors.
static_assert(sizeof(ref::TrimRange) == sizeof(brook::TrimRange), "TrimRange size");
static_assert(alignof(ref::TrimRange) == alignof(brook::TrimRange), "TrimRange alignment");
static_assert(offsetof(ref::TrimRange, lba) == offsetof(brook::TrimRange, lba), "TrimRange::lba offset");
static_assert(offsetof(ref::TrimRange, sectors) == offsetof(brook::TrimRange, sectors), "TrimRange::sectors offset");

// SsdTrimRequest: run, minimumMiB, maximumMiB, in that order.
static_assert(sizeof(ref::SsdTrimRequest) == sizeof(brook::SsdTrimRequest), "SsdTrimRequest size");
static_assert(offsetof(ref::SsdTrimRequest, run) == offsetof(brook::SsdTrimRequest, run), "SsdTrimRequest::run");
static_assert(offsetof(ref::SsdTrimRequest, minimumMiB) == offsetof(brook::SsdTrimRequest, minimumMiB),
              "SsdTrimRequest::minimumMiB offset");
static_assert(offsetof(ref::SsdTrimRequest, maximumMiB) == offsetof(brook::SsdTrimRequest, maximumMiB),
              "SsdTrimRequest::maximumMiB offset");

// Ext2TrimGroup: reserved ranges, reservedCount, freeBlocks.
static_assert(sizeof(ref::Ext2TrimGroup) == sizeof(brook::Ext2TrimGroup), "Ext2TrimGroup size");
static_assert(offsetof(ref::Ext2TrimGroup, reserved) == offsetof(brook::Ext2TrimGroup, reserved),
              "Ext2TrimGroup::reserved offset");
static_assert(offsetof(ref::Ext2TrimGroup, reservedCount) == offsetof(brook::Ext2TrimGroup, reservedCount),
              "Ext2TrimGroup::reservedCount offset");
static_assert(offsetof(ref::Ext2TrimGroup, freeBlocks) == offsetof(brook::Ext2TrimGroup, freeBlocks),
              "Ext2TrimGroup::freeBlocks offset");
static_assert(ref::Ext2TrimMaximumReservedRanges == brook::Ext2TrimMaximumReservedRanges, "reserved capacity");

// Ext2TrimScan: superblock, descriptor, bitmap, in that order.
static_assert(sizeof(ref::Ext2TrimScan) == sizeof(brook::Ext2TrimScan), "Ext2TrimScan size");
static_assert(offsetof(ref::Ext2TrimScan, superblock) == offsetof(brook::Ext2TrimScan, superblock),
              "Ext2TrimScan::superblock offset");
static_assert(offsetof(ref::Ext2TrimScan, descriptor) == offsetof(brook::Ext2TrimScan, descriptor),
              "Ext2TrimScan::descriptor offset");
static_assert(offsetof(ref::Ext2TrimScan, bitmap) == offsetof(brook::Ext2TrimScan, bitmap),
              "Ext2TrimScan::bitmap offset");

// Ext2TrimScanResult: the same enumerators in the same order, so the facade's raw results convert exactly.
static_assert(std::is_same_v<std::underlying_type_t<ref::Ext2TrimScanResult>,
                             std::underlying_type_t<brook::Ext2TrimScanResult>>, "scan result type");
static_assert(int(ref::Ext2TrimScanResult::Ok) == int(brook::Ext2TrimScanResult::Ok) &&
              int(ref::Ext2TrimScanResult::IoError) == int(brook::Ext2TrimScanResult::IoError) &&
              int(ref::Ext2TrimScanResult::Invalid) == int(brook::Ext2TrimScanResult::Invalid) &&
              int(ref::Ext2TrimScanResult::Dirty) == int(brook::Ext2TrimScanResult::Dirty) &&
              int(ref::Ext2TrimScanResult::Cancelled) == int(brook::Ext2TrimScanResult::Cancelled),
              "scan result enumerators");

inline brook::TrimRange ToKernel(ref::TrimRange range) { return {range.lba, range.sectors}; }
inline ref::TrimRange FromKernel(brook::TrimRange range) { return {range.lba, range.sectors}; }

inline ref::SsdTrimRequest FromKernel(const brook::SsdTrimRequest& request) {
    ref::SsdTrimRequest out{};
    out.run = request.run;
    out.minimumMiB = request.minimumMiB;
    out.maximumMiB = request.maximumMiB;
    return out;
}

inline ref::Ext2TrimGroup FromKernel(const brook::Ext2TrimGroup& group) {
    ref::Ext2TrimGroup out{};
    for (uint32_t i = 0; i < brook::Ext2TrimMaximumReservedRanges; ++i) out.reserved[i] = FromKernel(group.reserved[i]);
    out.reservedCount = group.reservedCount;
    out.freeBlocks = group.freeBlocks;
    return out;
}

inline ref::Ext2TrimScanResult FromKernel(brook::Ext2TrimScanResult result) {
    return static_cast<ref::Ext2TrimScanResult>(static_cast<int>(result));
}

inline brook::Ext2TrimScanResult ToKernel(ref::Ext2TrimScanResult result) {
    return static_cast<brook::Ext2TrimScanResult>(static_cast<int>(result));
}

// Copies the scan's three arrays; the static_asserts above fix the layout both ways.
inline void CopyScan(const ref::Ext2TrimScan& from, brook::Ext2TrimScan& to) {
    std::memcpy(to.superblock, from.superblock, sizeof to.superblock);
    std::memcpy(to.descriptor, from.descriptor, sizeof to.descriptor);
    std::memcpy(to.bitmap, from.bitmap, sizeof to.bitmap);
}
inline void CopyScan(const brook::Ext2TrimScan& from, ref::Ext2TrimScan& to) {
    std::memcpy(to.superblock, from.superblock, sizeof to.superblock);
    std::memcpy(to.descriptor, from.descriptor, sizeof to.descriptor);
    std::memcpy(to.bitmap, from.bitmap, sizeof to.bitmap);
}

// The Rust port's answers, through the facades, with the reference's types at the boundary.
struct RustImpl {
    static bool Parse(const char* s, uint32_t n, ref::SsdTrimRequest& out) {
        brook::SsdTrimRequest request{};
        const bool ok = brook::rust_facade::SsdTrimParseRequest(s, n, request);
        out = FromKernel(request);
        return ok;
    }
    static uint16_t PayloadLimit(const uint8_t* p, uint32_t n) { return brook::rust_facade::AtaTrimPayloadLimit(p, n); }
    static bool PlanTrim(brook::AhciReadPlan& out, uint16_t b, uint16_t l, uint64_t dma, bool dma64) {
        return brook::rust_facade::AhciPlanTrim(out, b, l, dma, dma64);
    }
    template<class Submit> static bool Visit(const ref::TrimRange* r, uint32_t c, ref::TrimRange p,
                                             const ref::TrimRange* res, uint32_t rc, uint8_t* scratch,
                                             uint32_t sb, uint16_t lim, Submit submit) {
        std::vector<brook::TrimRange> ranges;
        for (uint32_t i = 0; r && i < c; ++i) ranges.push_back(ToKernel(r[i]));
        std::vector<brook::TrimRange> reserved;
        for (uint32_t i = 0; res && i < rc; ++i) reserved.push_back(ToKernel(res[i]));
        return brook::rust_facade::TrimVisitPayloads(r ? ranges.data() : nullptr, c, ToKernel(p),
                                                     res ? reserved.data() : nullptr, rc, scratch, sb, lim, submit);
    }
    static bool Validate(const brook::LargeExt2Geometry& g, ref::TrimRange p, uint32_t group, uint32_t ipg,
                         const uint8_t* desc, const uint8_t* disk, const uint8_t* cached, uint32_t bytes,
                         ref::Ext2TrimGroup& out) {
        brook::Ext2TrimGroup plan{};
        const bool ok = brook::rust_facade::Ext2TrimValidateGroup(g, ToKernel(p), group, ipg, desc, disk, cached,
                                                                  bytes, plan);
        out = FromKernel(plan);
        return ok;
    }
    template<class Read, class Emit> static ref::Ext2TrimScanResult Scan(ref::TrimRange p, const uint8_t* uuid,
                                                                        uint32_t minBlocks, ref::Ext2TrimScan& scratch,
                                                                        Read read, Emit emit) {
        brook::Ext2TrimScan kernelScratch{};
        CopyScan(scratch, kernelScratch);
        const brook::Ext2TrimScanResult result = brook::rust_facade::Ext2TrimScanClean(
            ToKernel(p), uuid, minBlocks, kernelScratch, read,
            [&](brook::TrimRange range) { return emit(FromKernel(range)); });
        CopyScan(kernelScratch, scratch);
        return FromKernel(result);
    }
};

} // namespace brook::ext2_trim_parity
