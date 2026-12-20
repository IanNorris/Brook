// Parity of the AHCI command plan functions: the C++ headers against their Rust exports, and the Rust
// exports against the golden captured from C++ (goldens/rust/ahci_command_plans.bin).
//
// RunRust plays the part of the future C++ facade: it calls the exports and assigns the caller's
// out-parameters exactly as each C++ planner left them (see exports/AhciCommandPlansExports.rs).
#include <cstdint>

#include "AhciCommandPlansCorpus.h"
#include "Parity.h"
#include "brook_rust.h"

using namespace brook::ahci_plans;
using brook::parity::Bytes;
using brook::parity::Record;

static_assert(sizeof(BrookRustAhciCommandPlan) == sizeof(brook::AhciReadPlan), "plan layout must match");
static_assert(sizeof(BrookRustAhciInterruptHealth) == sizeof(brook::AhciIrqHealth), "health layout must match");
static_assert(sizeof(BrookRustMsiLayout) == sizeof(brook::PciMsiLayout), "MSI layout must match");

namespace {

BrookRustAhciCommandPlan ToRust(const brook::AhciReadPlan& plan) {
    BrookRustAhciCommandPlan rust{};
    for (uint32_t i = 0; i < FisBytes; i++) rust.fis[i] = plan.fis[i];
    rust.command_flags = plan.commandFlags;
    rust.prdt_entries = plan.prdtEntries;
    rust.dma_low = plan.dmaLow;
    rust.dma_high = plan.dmaHigh;
    rust.byte_count_minus_one = plan.byteCountMinusOne;
    return rust;
}

brook::AhciReadPlan FromRust(const BrookRustAhciCommandPlan& rust) {
    brook::AhciReadPlan plan{};
    for (uint32_t i = 0; i < FisBytes; i++) plan.fis[i] = rust.fis[i];
    plan.commandFlags = rust.command_flags;
    plan.prdtEntries = rust.prdt_entries;
    plan.dmaLow = rust.dma_low;
    plan.dmaHigh = rust.dma_high;
    plan.byteCountMinusOne = rust.byte_count_minus_one;
    return plan;
}

// Facade behaviour: `always` planners overwrite the caller's plan; AhciReadPlanDma only on success.
Outcome PlanResult(const BrookRustAhciPlanOutcome& rust, brook::AhciReadPlan& caller, bool always) {
    if (always || rust.succeeded) caller = FromRust(rust.plan);
    return PlanOutcome(rust.succeeded, caller);
}

Outcome RunRust(const Case& c) {
    brook::AhciReadPlan plan = SentinelPlan<brook::AhciReadPlan>();
    const uint8_t dma64 = c.dma64;
    switch (c.function) {
    case Function::ReadPlanDma:
        return PlanResult(brook_rust_storage_ahci_commands_plan_dma(ToRust(plan), c.dma, c.bytes, dma64), plan, false);
    case Function::PlanIdentify:
        return PlanResult(brook_rust_storage_ahci_commands_plan_identify(c.dma, dma64), plan, true);
    case Function::PlanRead:
        return PlanResult(brook_rust_storage_ahci_commands_plan_read(c.lba, c.sectors, c.diskSectors, c.dma, dma64), plan, true);
    case Function::PlanWrite:
        return PlanResult(brook_rust_storage_ahci_commands_plan_write(c.lba, c.sectors, c.diskSectors, c.dma, dma64), plan, true);
    case Function::PlanFlush:
        return PlanResult(brook_rust_storage_ahci_commands_plan_flush(c.flag), plan, true);
    case Function::CheckedDataContains: {
        Outcome o;
        o.result = brook_rust_storage_ahci_commands_data_contains(c.start, c.extent, c.offset, c.length);
        return o;
    }
    case Function::CheckedDataWritePlan: {
        brook::AhciReadPlan input{};
        for (uint32_t i = 0; i < FisBytes; i++) input.fis[i] = c.fis[i];
        Outcome o;
        o.result = brook_rust_storage_ahci_commands_data_write_plan(ToRust(input), c.bytes, c.start, c.extent);
        return o;
    }
    case Function::MsiRegisters: {
        const BrookRustMsiLayoutOutcome rust = brook_rust_storage_ahci_commands_msi_registers(c.msiOffset, c.control);
        brook::PciMsiLayout layout{RegisterSentinel, RegisterSentinel, RegisterSentinel, FlagsSentinel};
        if (rust.succeeded) layout = {rust.layout.upper, rust.layout.data, rust.layout.mask, rust.layout.enabled};
        Outcome o;
        o.result = rust.succeeded;
        o.upper = layout.upper;
        o.data = layout.data;
        o.mask = layout.mask;
        o.enabled = layout.enabled;
        return o;
    }
    case Function::IrqHealthRecord: {
        const BrookRustAhciHealthOutcome rust = brook_rust_storage_ahci_commands_irq_health_record(
            c.misses, c.disabled, c.interrupted, c.timedOut, c.completed);
        Outcome o;
        o.result = rust.interrupts_usable;
        o.misses = rust.health.consecutive_misses;
        o.disabled = rust.health.disabled;
        return o;
    }
    }
    return Outcome{};
}

// Reads the inputs of one golden record back into a Case (the inverse of EncodeInputs).
Case DecodeCase(brook::parity::RecordReader& reader) {
    Case c;
    const uint8_t tag = reader.U8();
    if (tag > uint8_t(Function::IrqHealthRecord)) brook::parity::Fail("unknown function tag in the ahci_command_plans golden");
    c.function = Function(tag);
    switch (c.function) {
    case Function::ReadPlanDma: c.dma = reader.U64(); c.bytes = reader.U32(); c.dma64 = reader.Bool(); break;
    case Function::PlanIdentify: c.dma = reader.U64(); c.dma64 = reader.Bool(); break;
    case Function::PlanRead:
    case Function::PlanWrite:
        c.lba = reader.U64(); c.sectors = reader.U32(); c.diskSectors = reader.U64(); c.dma = reader.U64();
        c.dma64 = reader.Bool();
        break;
    case Function::CheckedDataContains:
        c.start = reader.U64(); c.extent = reader.U64(); c.offset = reader.U64(); c.length = reader.U64();
        break;
    case Function::CheckedDataWritePlan:
        for (uint8_t& byte : c.fis) byte = reader.U8();
        c.bytes = reader.U32(); c.start = reader.U64(); c.extent = reader.U64();
        break;
    case Function::PlanFlush: c.flag = reader.Bool(); break;
    case Function::MsiRegisters: c.msiOffset = reader.U32(); c.control = uint16_t(reader.U32()); break;
    case Function::IrqHealthRecord:
        c.misses = reader.U32(); c.disabled = reader.Bool(); c.interrupted = reader.Bool();
        c.timedOut = reader.Bool(); c.completed = reader.Bool();
        break;
    }
    return c;
}

Record Replay(const Bytes& goldenRecord) {
    brook::parity::RecordReader reader(goldenRecord);
    const Case c = DecodeCase(reader);
    return EncodeOutcome(c, RunRust(c));
}

void Compare(brook::parity::ParityRun& run) {
    // A truncated length of one would fit; the full 64-bit request must fail.
    Case fullWidth;
    fullWidth.function = Function::CheckedDataContains;
    fullWidth.extent = 512;
    fullWidth.length = (1ull << 32) + 1;
    const Record refused = EncodeOutcome(fullWidth, Outcome{});
    CHECK_PARITY(run, EncodeInputs(fullWidth), refused, EncodeOutcome(fullWidth, RunCpp(fullWidth)));
    CHECK_PARITY(run, EncodeInputs(fullWidth), refused, EncodeOutcome(fullWidth, RunRust(fullWidth)));
    CHECK_PARITY(run, EncodeInputs(fullWidth), refused, Replay(refused.Bytes()));

    ForEachCase(brook::parity::CaseCount(), true, [&](const Case& c) {
        CHECK_PARITY(run, EncodeInputs(c), EncodeOutcome(c, RunCpp(c)), EncodeOutcome(c, RunRust(c)));
        // An inbound flag byte other than 0 or 1 must act like true. The C++ side converts to bool,
        // so its result for `disabled = true` is the reference for every non-zero byte.
        if (c.function == Function::IrqHealthRecord && c.disabled) {
            for (uint8_t flagByte : {uint8_t{2}, uint8_t{0x80}, uint8_t{0xff}}) {
                const BrookRustAhciHealthOutcome rust = brook_rust_storage_ahci_commands_irq_health_record(
                    c.misses, flagByte, c.interrupted, c.timedOut, c.completed);
                Outcome o;
                o.result = rust.interrupts_usable;
                o.misses = rust.health.consecutive_misses;
                o.disabled = rust.health.disabled;
                CHECK_PARITY(run, EncodeInputs(c), EncodeOutcome(c, RunCpp(c)), EncodeOutcome(c, o));
            }
        }
    });
}

}  // namespace

int main(int argc, char** argv) {
    return brook::parity::Main(argc, argv, {"ahci_command_plans", Compare, Replay});
}
