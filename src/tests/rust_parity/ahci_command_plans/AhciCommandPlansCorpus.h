#pragma once
// Corpus and record encoding for the AHCI command plan functions, shared by the golden capture
// (src/tests/goldens/capture/ahci_command_plans.cpp) and the parity test, so a parity case and a golden
// record are the same bytes. Covers ahci_read_plan.h, ahci_write_plan.h (except AtaSupportsFlushExt,
// which reads a buffer: task #106) and the value-only part of ahci_completion.h (AhciIrqHealth::Record,
// PciMsiRegisters; AhciWaitCommand is task #106).
//
// A case is one call. Its record is: function tag (u8), the inputs of that function, then whether it
// returned true and every output the function can write. Outputs are pre-set to a sentinel, so the record
// also shows whether a failed call wrote to them.
#include <cstdint>

#include "GoldenWriter.h"
#include "ahci_completion.h"
#include "ahci_read_plan.h"
#include "ahci_write_plan.h"

namespace brook::ahci_plans {

constexpr uint64_t CorpusSeed = 0x6168636970306e31ULL;  // "ahcip0n1"
// Preserve the original four groups of 500 random draws in the golden capture.
constexpr uint64_t RandomGroups = 4;
constexpr uint64_t GoldenRandomCases = RandomGroups * 500;
// Pre-set outputs; a failed call must leave them as they were.
constexpr uint8_t FisSentinel = 0xa5;
constexpr uint16_t FlagsSentinel = 0x5a5a;
constexpr uint32_t WordSentinel = 0x5a5a5a5au;
constexpr uint8_t RegisterSentinel = 0x77;
constexpr uint32_t FisBytes = 20;
// Random draws: right shifts below this spread values over magnitudes; sector counts reach a little past
// the 128-sector limit; MSI offsets reach a little past the 0xe8 limit.
constexpr uint64_t RandomMagnitudeShifts = 20;
constexpr uint32_t RandomSectorBound = 140;
constexpr uint64_t MsiOffsetBound = 0x110;

enum class Function : uint8_t {
    ReadPlanDma = 0,
    PlanIdentify,
    PlanRead,
    CheckedDataContains,
    CheckedDataWritePlan,
    PlanWrite,
    PlanFlush,
    MsiRegisters,
    IrqHealthRecord,
};

// One call; each function reads only the fields it names (see EncodeInputs).
struct Case {
    Function function = Function::ReadPlanDma;
    uint64_t dma = 0, lba = 0, diskSectors = 0, start = 0, extent = 0, offset = 0, length = 0;
    uint32_t sectors = 0, bytes = 0, misses = 0, msiOffset = 0;
    uint16_t control = 0;
    bool dma64 = false, flag = false, interrupted = false, timedOut = false, completed = false, disabled = false;
    uint8_t fis[FisBytes]{};
};

template <class Plan>
Plan SentinelPlan() {
    Plan plan{};
    for (auto& byte : plan.fis) byte = FisSentinel;
    plan.commandFlags = FlagsSentinel;
    plan.prdtEntries = FlagsSentinel;
    plan.dmaLow = plan.dmaHigh = plan.byteCountMinusOne = WordSentinel;
    return plan;
}

template <class Plan>
golden::Record& EncodePlan(golden::Record& record, const Plan& plan) {
    for (uint8_t byte : plan.fis) record.U8(byte);
    return record.U32(plan.commandFlags).U32(plan.prdtEntries).U32(plan.dmaLow).U32(plan.dmaHigh).U32(plan.byteCountMinusOne);
}

inline golden::Record EncodeInputs(const Case& c) {
    golden::Record record;
    record.U8(uint8_t(c.function));
    switch (c.function) {
    case Function::ReadPlanDma: return record.U64(c.dma).U32(c.bytes).Bool(c.dma64);
    case Function::PlanIdentify: return record.U64(c.dma).Bool(c.dma64);
    case Function::PlanRead:
    case Function::PlanWrite:
        return record.U64(c.lba).U32(c.sectors).U64(c.diskSectors).U64(c.dma).Bool(c.dma64);
    case Function::CheckedDataContains: return record.U64(c.start).U64(c.extent).U64(c.offset).U64(c.length);
    case Function::CheckedDataWritePlan:
        for (uint8_t byte : c.fis) record.U8(byte);
        return record.U32(c.bytes).U64(c.start).U64(c.extent);
    case Function::PlanFlush: return record.Bool(c.flag);
    case Function::MsiRegisters: return record.U32(c.msiOffset).U32(c.control);
    case Function::IrqHealthRecord:
        return record.U32(c.misses).Bool(c.disabled).Bool(c.interrupted).Bool(c.timedOut).Bool(c.completed);
    }
    return record;
}

// The result of one call as plain values, so C++ and Rust encode the same way.
struct Outcome {
    bool result = false;
    // PlanDma/Identify/Read/Write/Flush
    uint8_t fis[FisBytes]{};
    uint32_t commandFlags = 0, prdtEntries = 0, dmaLow = 0, dmaHigh = 0, byteCountMinusOne = 0;
    // MsiRegisters
    uint8_t upper = 0, data = 0, mask = 0;
    uint16_t enabled = 0;
    // IrqHealthRecord: the state after the call
    uint32_t misses = 0;
    bool disabled = false;
};

inline golden::Record EncodeOutcome(const Case& c, const Outcome& o) {
    golden::Record record = EncodeInputs(c);
    record.Bool(o.result);
    switch (c.function) {
    case Function::ReadPlanDma:
    case Function::PlanIdentify:
    case Function::PlanRead:
    case Function::PlanWrite:
    case Function::PlanFlush:
        for (uint8_t byte : o.fis) record.U8(byte);
        return record.U32(o.commandFlags).U32(o.prdtEntries).U32(o.dmaLow).U32(o.dmaHigh).U32(o.byteCountMinusOne);
    case Function::MsiRegisters: return record.U8(o.upper).U8(o.data).U8(o.mask).U32(o.enabled);
    case Function::IrqHealthRecord: return record.U32(o.misses).Bool(o.disabled);
    case Function::CheckedDataContains:
    case Function::CheckedDataWritePlan: return record;
    }
    return record;
}

template <class Plan>
Outcome PlanOutcome(bool result, const Plan& plan) {
    Outcome o;
    o.result = result;
    for (uint32_t i = 0; i < FisBytes; i++) o.fis[i] = plan.fis[i];
    o.commandFlags = plan.commandFlags;
    o.prdtEntries = plan.prdtEntries;
    o.dmaLow = plan.dmaLow;
    o.dmaHigh = plan.dmaHigh;
    o.byteCountMinusOne = plan.byteCountMinusOne;
    return o;
}

// The C++ implementation. After the cutover these calls go through the facade, so the same function
// serves as the oracle for the replay of the frozen golden.
inline Outcome RunCpp(const Case& c) {
    AhciReadPlan plan = SentinelPlan<AhciReadPlan>();
    switch (c.function) {
    case Function::ReadPlanDma: return PlanOutcome(AhciReadPlanDma(plan, c.dma, c.bytes, c.dma64), plan);
    case Function::PlanIdentify: return PlanOutcome(AhciPlanIdentify(plan, c.dma, c.dma64), plan);
    case Function::PlanRead:
        return PlanOutcome(AhciPlanRead(plan, c.lba, c.sectors, c.diskSectors, c.dma, c.dma64), plan);
    case Function::PlanWrite:
        return PlanOutcome(AhciPlanWrite(plan, c.lba, c.sectors, c.diskSectors, c.dma, c.dma64), plan);
    case Function::PlanFlush: return PlanOutcome(AhciPlanFlush(plan, c.flag), plan);
    case Function::CheckedDataContains: {
        Outcome o;
        o.result = AhciCheckedDataContains(c.start, c.extent, c.offset, c.length);
        return o;
    }
    case Function::CheckedDataWritePlan: {
        AhciReadPlan input{};
        for (uint32_t i = 0; i < FisBytes; i++) input.fis[i] = c.fis[i];
        Outcome o;
        o.result = AhciCheckedDataWritePlan(input, c.bytes, c.start, c.extent);
        return o;
    }
    case Function::MsiRegisters: {
        PciMsiLayout layout{RegisterSentinel, RegisterSentinel, RegisterSentinel, FlagsSentinel};
        Outcome o;
        o.result = PciMsiRegisters(c.msiOffset, c.control, layout);
        o.upper = layout.upper;
        o.data = layout.data;
        o.mask = layout.mask;
        o.enabled = layout.enabled;
        return o;
    }
    case Function::IrqHealthRecord: {
        AhciIrqHealth health;
        health.consecutiveMisses = c.misses;
        health.disabled = c.disabled;
        Outcome o;
        o.result = health.Record(c.interrupted, c.timedOut, c.completed);
        o.misses = health.consecutiveMisses;
        o.disabled = health.disabled;
        return o;
    }
    }
    return Outcome{};
}

// Boundary values of the 64-bit addresses and counts the plans compare against.
constexpr uint64_t EdgeAddresses[] = {0, 1, 2, 0x1000, 0x1001, 0xfffffe00ull, 0xfffffffeull, 0xffffffffull,
                                      0x100000000ull, 0x100000001ull, ~uint64_t{0} - 0xffff, ~uint64_t{0} - 1, ~uint64_t{0}};
// The addresses crossed with every LBA/sector/disk combination: the 32-bit limit, odd and wrapping ones.
constexpr uint64_t PlanAddresses[] = {0x1000, 0x1001, 0xfffffe00ull, 0xfffffffeull, 0x100000000ull, ~uint64_t{0} - 1, ~uint64_t{0}};
constexpr uint32_t EdgeByteCounts[] = {0, 1, 2, 4, 511, 512, 513, 1024, 65534, 65535, 65536, 65537, 0xffffffffu};
constexpr uint64_t EdgeLbas[] = {0, 1, 127, 128, 999, 0x123456789abcull, (1ull << 48) - 2, (1ull << 48) - 1,
                                 1ull << 48, (1ull << 48) + 1, ~uint64_t{0}};
constexpr uint32_t EdgeSectors[] = {0, 1, 2, 127, 128, 129, 0xffffffffu};
constexpr uint64_t EdgeDiskSectors[] = {0, 1, 128, 129, 1000, 1ull << 48, (1ull << 48) + 1, ~uint64_t{0}};
constexpr uint32_t EdgeOffsets[] = {0, 0x3f, 0x40, 0x41, 0x44, 0xe8, 0xec, 0x100, 0xffffffffu};
constexpr uint16_t EdgeControls[] = {0, 0x80, 0x100, 0x180, 0x70, 0xffff, 0x0001, 0xfe7e};
constexpr uint32_t EdgeMisses[] = {0, 1, 6, 7, 8, 9, 0xffffffffu};
constexpr uint64_t EdgeExtents[] = {0, 512, 1024, 513, 65536, ~uint64_t{0} - 511, ~uint64_t{0}};
constexpr uint64_t EdgeStarts[] = {0, 512, 513, 4096, ~uint64_t{0} - 511, ~uint64_t{0}};
constexpr uint64_t EdgeDataOffsets[] = {0, 511, 512, 513, 4096, 4608, 1ull << 20, ~uint64_t{0}};
// The original length grid captured UINT32_MAX due to a narrowing conversion.
constexpr uint64_t EdgeDataBytes[] = {0, 1, 512, 513, 65536, UINT32_MAX};
// Live compare also exercises the full-width lengths and 28-bit LBA boundary.
constexpr uint64_t AdditionalDataBytes[] = {1ull << 32, (1ull << 32) + 1, UINT64_MAX};
constexpr uint64_t AdditionalLbas[] = {(1ull << 28) - 1, 1ull << 28, (1ull << 28) + 1};
constexpr uint8_t Opcodes[] = {0x35, 0x25, 0x00, 0xec, 0xea};

// Each RNG draw is its own statement (argument evaluation order is unspecified).
template <class Visit>
void ForEachCase(uint64_t randomCases, bool extendedEdges, Visit visit) {
    golden::SplitMix64 random(CorpusSeed);
    uint64_t group = 0;
    const auto nextRandomCount = [&] {
        return randomCases / RandomGroups + (group++ < randomCases % RandomGroups);
    };
    Case c;
    c.function = Function::ReadPlanDma;
    for (uint64_t dma : EdgeAddresses)
        for (uint32_t bytes : EdgeByteCounts)
            for (bool dma64 : {false, true}) { c.dma = dma; c.bytes = bytes; c.dma64 = dma64; visit(c); }
    for (uint64_t i = 0, count = nextRandomCount(); i < count; i++) {
        c.dma = random.Next();
        c.bytes = random.NextU32() & ~1u;
        c.dma64 = random.NextBelow(2);
        visit(c);
    }
    c = Case{};
    c.function = Function::PlanIdentify;
    for (uint64_t dma : EdgeAddresses)
        for (bool dma64 : {false, true}) { c.dma = dma; c.dma64 = dma64; visit(c); }
    for (Function function : {Function::PlanRead, Function::PlanWrite}) {
        c = Case{};
        c.function = function;
        const auto visitLba = [&](uint64_t lba) {
            for (uint32_t sectors : EdgeSectors)
                for (uint64_t disk : EdgeDiskSectors)
                    for (uint64_t dma : PlanAddresses)
                        for (bool dma64 : {false, true}) {
                            c.lba = lba; c.sectors = sectors; c.diskSectors = disk; c.dma = dma; c.dma64 = dma64;
                            visit(c);
                        }
        };
        for (uint64_t lba : EdgeLbas) visitLba(lba);
        if (extendedEdges)
            for (uint64_t lba : AdditionalLbas) visitLba(lba);
        for (uint64_t i = 0, count = nextRandomCount(); i < count; i++) {
            // A random right shift keeps the values spread over many magnitudes, so small LBAs are common.
            const uint64_t lbaShift = random.NextBelow(RandomMagnitudeShifts);
            c.lba = random.Next() >> lbaShift;
            c.sectors = random.NextU32() % RandomSectorBound;
            const uint64_t diskShift = random.NextBelow(RandomMagnitudeShifts);
            c.diskSectors = random.Next() >> diskShift;
            c.dma = random.Next() & ~1ull;
            c.dma64 = random.NextBelow(2);
            visit(c);
        }
    }
    c = Case{};
    c.function = Function::CheckedDataContains;
    for (uint64_t start : EdgeStarts)
        for (uint64_t extent : EdgeExtents)
            for (uint64_t offset : EdgeDataOffsets) {
                c.start = start; c.extent = extent; c.offset = offset;
                for (uint64_t length : EdgeDataBytes) { c.length = length; visit(c); }
                if (extendedEdges)
                    for (uint64_t length : AdditionalDataBytes) { c.length = length; visit(c); }
            }
    c = Case{};
    c.function = Function::CheckedDataWritePlan;
    for (uint8_t opcode : Opcodes)
        for (uint64_t lba : {uint64_t{0}, uint64_t{8}, uint64_t{0x123456789abc}, (uint64_t{1} << 48) - 1})
            for (uint32_t sectors : {0u, 1u, 8u, 128u, 0xffffu})
                for (uint32_t bytes : {0u, 512u, 4096u, 65536u, 65537u, 0xffffffffu})
                    for (uint64_t start : EdgeStarts)
                        for (uint64_t extent : {uint64_t{0}, uint64_t{512}, uint64_t{1} << 20, ~uint64_t{0} - 511}) {
                            c.fis[2] = opcode;
                            c.fis[4] = uint8_t(lba); c.fis[5] = uint8_t(lba >> 8); c.fis[6] = uint8_t(lba >> 16);
                            c.fis[8] = uint8_t(lba >> 24); c.fis[9] = uint8_t(lba >> 32); c.fis[10] = uint8_t(lba >> 40);
                            c.fis[12] = uint8_t(sectors); c.fis[13] = uint8_t(sectors >> 8);
                            c.bytes = bytes; c.start = start; c.extent = extent;
                            visit(c);
                        }
    c = Case{};
    c.function = Function::PlanFlush;
    for (bool flag : {false, true}) { c.flag = flag; visit(c); }
    c = Case{};
    c.function = Function::MsiRegisters;
    for (uint32_t offset : EdgeOffsets)
        for (uint16_t control : EdgeControls) { c.msiOffset = offset; c.control = control; visit(c); }
    for (uint64_t i = 0, count = nextRandomCount(); i < count; i++) {
        const uint32_t offset = uint32_t(random.NextBelow(MsiOffsetBound));
        const bool aligned = random.NextBelow(2);
        c.msiOffset = aligned ? offset & ~3u : offset;
        c.control = uint16_t(random.NextU32());
        visit(c);
    }
    c = Case{};
    c.function = Function::IrqHealthRecord;
    for (uint32_t misses : EdgeMisses)
        for (bool disabled : {false, true})
            for (unsigned flags = 0; flags < 8; flags++) {
                c.misses = misses; c.disabled = disabled;
                c.interrupted = flags & 1; c.timedOut = flags & 2; c.completed = flags & 4;
                visit(c);
            }
}

}  // namespace brook::ahci_plans
