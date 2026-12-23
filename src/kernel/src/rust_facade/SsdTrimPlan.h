#pragma once
// C++ facade for ssd_trim_plan.h, implemented in Rust (rust/kernel/src/storage/trim, exports in
// rust/kernel/src/exports/SsdTrimExports.rs; task #48, cut over in #60). The facade lives in
// brook::rust_facade with the original signatures; the names kernel callers use are exported to brook
// at the end of this file. The helpers with no kernel caller (TrimRangeAllowed, AtaEncodeTrimEntry,
// TrimCountFree, TrimVisitCommonFreeRuns) are reference-only and have no facade.
//
// Sans-IO: Rust plans and never calls back. TrimVisitPayloads is the loop: C++ asks Rust for the
// next payload, lends the scratch it fills, and calls the submitter itself.
#include <stddef.h>
#include <stdint.h>

#include "brook_rust.h"
#include "ahci_read_plan.h"
#include "ssd_trim_plan.h"

namespace brook::rust_facade {

// A TrimRange is two uint64_t fields, 16 bytes, which the Rust record layout reads (little-endian).
static_assert(sizeof(TrimRange) == 16, "TrimRange must be two uint64_t fields");

constexpr size_t TrimRangeRecordBytes = 16;

inline BrookRustTrimRange ToRustRange(TrimRange range) {
    return {range.lba, range.sectors};
}

inline TrimRange FromRustRange(BrookRustTrimRange range) {
    return {range.lba, range.sectors};
}

// The request buffer is the file's bytes, exactly `bytes` long. A null pointer with a length is
// refused by Rust, the same as the original's `!input` refusal.
inline bool SsdTrimParseRequest(const char* input, uint32_t bytes, SsdTrimRequest& out) {
    const BrookRustForeignBytes text{reinterpret_cast<const uint8_t*>(input), size_t{bytes}};
    const BrookRustSsdTrimRequestResult result = brook_rust_storage_trim_request_parse(text);
    out = result.succeeded ? SsdTrimRequest{result.run, result.minimum_mib, result.maximum_mib} : SsdTrimRequest{};
    return result.succeeded;
}

inline bool TrimRangeInside(TrimRange range, TrimRange bounds) {
    return brook_rust_storage_trim_range_inside(ToRustRange(range), ToRustRange(bounds));
}

// The identify buffer is lent at exactly `bytes`, which Rust checks against the sector size.
inline uint16_t AtaTrimPayloadLimit(const uint8_t* identify, uint32_t bytes) {
    const BrookRustForeignBytes lent{identify, size_t{bytes}};
    return brook_rust_storage_trim_payload_limit(lent);
}

// The zero plan is what a refused call leaves in `out`, as the original does.
inline bool AhciPlanTrim(AhciReadPlan& out, uint16_t payloadBlocks, uint16_t identifyLimit,
                         uint64_t dma, bool dma64) {
    const BrookRustSsdTrimPlanResult result =
        brook_rust_storage_trim_plan_command(payloadBlocks, identifyLimit, dma, dma64 ? 1 : 0);
    out = AhciReadPlan{};
    if (!result.succeeded) return false;
    for (unsigned i = 0; i < sizeof(out.fis); ++i) out.fis[i] = result.plan.fis[i];
    out.commandFlags = result.plan.command_flags;
    out.prdtEntries = result.plan.prdt_entries;
    out.dmaLow = result.plan.dma_low;
    out.dmaHigh = result.plan.dma_high;
    out.byteCountMinusOne = result.plan.byte_count_minus_one;
    return true;
}

// Every range is checked before the first submit, as the original does. Each payload is filled into
// `scratch` and submitted by this loop; a failed submit stops the walk with false.
//
// The scratch is zero-filled before it is lent, so every byte Rust may write is initialised memory.
// Only bytes of a payload that Rust reports as submitted are ever read by the submitter.
// ahci_readonly.cpp consumes the reported blocks in the submit callback, and does not inspect
// the scratch tail or the scratch after the loop. The original left that unused tail untouched.
template<class Submit>
bool TrimVisitPayloads(const TrimRange* ranges, uint32_t count, TrimRange partition,
                       const TrimRange* reserved, uint32_t reservedCount, uint8_t* scratch,
                       uint32_t scratchBytes, uint16_t identifyLimit, Submit submit) {
    const BrookRustForeignBytes rangeBytes{reinterpret_cast<const uint8_t*>(ranges),
                                           size_t{count} * TrimRangeRecordBytes};
    const BrookRustForeignBytes reservedBytes{reinterpret_cast<const uint8_t*>(reserved),
                                              size_t{reservedCount} * TrimRangeRecordBytes};
    // A null scratch yields no payload blocks, which Rust refuses: the original refuses it too.
    const uint32_t lentScratchBytes = scratch ? scratchBytes : 0;
    const BrookRustSsdTrimPayloadBeginResult begin = brook_rust_storage_trim_payload_begin(
        rangeBytes, ToRustRange(partition), reservedBytes, lentScratchBytes, identifyLimit);
    if (!begin.succeeded) return false;
    for (uint32_t i = 0; i < lentScratchBytes; ++i) scratch[i] = 0;
    const BrookRustForeignBytesMut scratchBuffer{scratch, size_t{lentScratchBytes}};
    BrookRustTrimPayloadResume resume{0, 0};
    for (;;) {
        const BrookRustSsdTrimPayloadNextResult step =
            brook_rust_storage_trim_payload_next(rangeBytes, resume, identifyLimit, scratchBuffer);
        if (!step.succeeded) return false;
        if (step.finished) return true;
        if (!submit(step.blocks)) return false;
        resume = step.next;
    }
}

}  // namespace brook::rust_facade

namespace brook {
using rust_facade::SsdTrimParseRequest;
using rust_facade::TrimRangeInside;
using rust_facade::AtaTrimPayloadLimit;
using rust_facade::AhciPlanTrim;
using rust_facade::TrimVisitPayloads;
}  // namespace brook
