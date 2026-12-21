#include "reset_cause.h"
#include "acpi.h"
#include "cpu.h"
#include "kprintf.h"
#include "pci.h"
#include "portio.h"
#include "smp.h"

// Read-only: see reset_cause.h. No register write and no status clear here.
namespace brook {
namespace {
ResetCauseSnapshot g_snapshot;

// APs record their own valid banks before going online; the BSP merges them.
struct ApBanks { uint32_t valid = 0; ResetCauseBank records[8]; volatile uint32_t done = 0; };
ApBanks g_ap[MAX_CPUS];

bool McaSupported() {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    constexpr uint32_t kMce = 1u << 7, kMca = 1u << 14;
    return (d & kMce) && (d & kMca);
}

// Reads this CPU's banks; calls sink(bank) for every bank with VAL set.
template<class Sink> uint32_t ReadBanks(uint32_t cpu, uint32_t count, Sink sink) {
    uint32_t valid = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t msr = mca::kBankStatusMsrBase + mca::kBankMsrStride * i;
        const uint64_t status = ReadMsr(msr);
        if (!mca::Valid(status)) continue;
        ResetCauseBank bank{};
        bank.cpu = uint8_t(cpu); bank.bank = uint8_t(i); bank.status = status;
        // ADDR/MISC only when the status says they hold data.
        if (status & mca::kStatusAddrValid) bank.addr = ReadMsr(msr + mca::kBankAddrOffset);
        if (status & mca::kStatusMiscValid) bank.misc = ReadMsr(msr + mca::kBankMiscOffset);
        sink(bank); ++valid;
    }
    return valid;
}

void Record(const ResetCauseBank& bank) {
    auto& s = g_snapshot;
    ++s.validBanks;
    if (s.validBanks <= ResetCauseSnapshot::kMaxRecords) s.records[s.validBanks - 1] = bank;
    else ++s.droppedBanks;
}

void CapturePch() {
    auto& s = g_snapshot;
    const uint32_t pmcId = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, 0);
    if ((pmcId & 0xffff) == 0x8086) {
        s.pmc = true; s.pmcId = pmcId;
        s.abase = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, pch::kAbase);
        s.pwrmBase = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, pch::kPwrmBase);
        s.pmconA = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, pch::kGenPmconA);
        s.pmconB = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, pch::kGenPmconB);
        s.etr3 = PciConfigRead32(0, pch::kPmcDevice, pch::kPmcFunction, pch::kEtr3);
        // PM1_STS only when ABASE is an enabled I/O BAR that agrees with the
        // FADT PM timer (ABASE + 8), so the port is known to be PM1.
        const uint16_t abase = uint16_t(s.abase & pch::kAbaseMask);
        const auto& timer = AcpiGetPmTimerInfo();
        if ((s.abase & 1) && abase && timer.available && timer.port == abase + pch::kPmTimerOffset) {
            s.pm1Valid = true; s.pm1Status = inw(abase);
        }
    }
    const uint32_t smbusId = PciConfigRead32(0, pch::kSmbusDevice, pch::kSmbusFunction, 0);
    if ((smbusId & 0xffff) == 0x8086) {
        s.smbusId = smbusId;
        s.tcoBaseReg = PciConfigRead32(0, pch::kSmbusDevice, pch::kSmbusFunction, pch::kTcoBase);
        s.tcoCtl = PciConfigRead32(0, pch::kSmbusDevice, pch::kSmbusFunction, pch::kTcoCtl);
        const uint16_t base = uint16_t(s.tcoBaseReg & pch::kTcoBaseMask);
        if ((s.tcoCtl & pch::kTcoBaseEnable) && base && base != pch::kTcoBaseMask) {
            s.tcoValid = true;
            s.tco1Status = inw(uint16_t(base + pch::kTco1Status));
            s.tco2Status = inw(uint16_t(base + pch::kTco2Status));
            s.tco1Control = inw(uint16_t(base + pch::kTco1Control));
        }
    }
}
}  // namespace

void ResetCauseCaptureAp(uint32_t cpuIndex) {
    if (cpuIndex >= MAX_CPUS || !McaSupported()) return;
    auto& slot = g_ap[cpuIndex];
    const uint32_t count = mca::BankCount(ReadMsr(mca::kMcgCapMsr));
    ReadBanks(cpuIndex, count, [&](const ResetCauseBank& bank) {
        if (slot.valid < 8) slot.records[slot.valid] = bank;
        ++slot.valid;
    });
    __atomic_store_n(&slot.done, 1u, __ATOMIC_RELEASE);
}

void ResetCauseCaptureAndLog() {
    auto& s = g_snapshot;
    s = {};
    if (McaSupported()) {
        s.mcgCap = ReadMsr(mca::kMcgCapMsr);
        s.mcgStatus = ReadMsr(mca::kMcgStatusMsr);
        s.banks = mca::BankCount(s.mcgCap);
        ReadBanks(0, s.banks, Record); s.cpusRead = 1;
        for (uint32_t cpu = 1; cpu < MAX_CPUS; ++cpu) {
            const auto& slot = g_ap[cpu];
            if (!__atomic_load_n(&slot.done, __ATOMIC_ACQUIRE)) continue;
            ++s.cpusRead;
            for (uint32_t i = 0; i < slot.valid; ++i) {
                if (i < 8) Record(slot.records[i]); else ++s.droppedBanks;
            }
        }
    }
    CapturePch();
    AcpiBootErrorRecord bert{};
    if (AcpiReadBootErrorRecord(bert)) {
        s.bert = true; s.bertRegionRead = bert.regionRead; s.bertLength = bert.regionLength;
        s.bertRegion = bert.region; s.bertBlockStatus = bert.blockStatus;
        s.bertDataLength = bert.dataLength; s.bertSeverity = bert.severity;
    }
    s.captured = true;

    const auto flags = pch::Decode(s.pmconA, s.pmconB, s.pm1Valid, s.pm1Status, s.tcoValid, s.tco2Status);
    KPrintf("reset-cause: flags %s\n", flags.text);
    KPrintf("reset-cause: mca cap=0x%lx status=0x%lx banks=%u cpus=%u valid=%u dropped=%u\n",
            s.mcgCap, s.mcgStatus, s.banks, s.cpusRead, s.validBanks, s.droppedBanks);
    const uint32_t shown = s.validBanks < ResetCauseSnapshot::kMaxRecords ? s.validBanks : ResetCauseSnapshot::kMaxRecords;
    for (uint32_t i = 0; i < shown; ++i) {
        const auto& b = s.records[i];
        KPrintf("reset-cause: mc cpu=%u bank=%u %s status=0x%lx mcacod=0x%x mscod=0x%x addr=0x%lx misc=0x%lx\n",
                b.cpu, b.bank, mca::Severity(b.status), b.status, mca::McaCode(b.status),
                mca::ModelCode(b.status), b.addr, b.misc);
    }
    KPrintf("reset-cause: pmc id=0x%x abase=0x%x pwrm=0x%x gen_pmcon_a=0x%x gen_pmcon_b=0x%x etr3=0x%x pm1_sts=%s0x%x\n",
            s.pmcId, s.abase, s.pwrmBase, s.pmconA, s.pmconB, s.etr3, s.pm1Valid ? "" : "n/a ", s.pm1Status);
    KPrintf("reset-cause: tco smbus=0x%x tcobase=0x%x tcoctl=0x%x tco1_sts=%s0x%x tco2_sts=0x%x tco1_cnt=0x%x\n",
            s.smbusId, s.tcoBaseReg, s.tcoCtl, s.tcoValid ? "" : "n/a ", s.tco1Status, s.tco2Status, s.tco1Control);
    KPrintf("reset-cause: bert present=%u region_read=%u length=%u block_status=0x%x data_length=%u severity=%u\n",
            s.bert, s.bertRegionRead, s.bertLength, s.bertBlockStatus, s.bertDataLength, s.bertSeverity);
}

const ResetCauseSnapshot& ResetCauseGet() { return g_snapshot; }
}  // namespace brook
