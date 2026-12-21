#pragma once
#include <stdint.h>

// Read-only evidence about why the previous boot ended, captured once at boot.
// Nothing here writes a register or clears a status bit: MCA banks are read
// with RDMSR, the PCH PMC/SMBus functions through PCI configuration reads, and
// PM1_STS/TCO status through narrow port reads after their decode is checked.
// Firmware may already have consumed (and cleared) some of these at POST, so
// a zero is "no evidence left", not "no event".
namespace brook {

// IA32 machine-check architecture (SDM vol. 3B, ch. 16).
namespace mca {
static constexpr uint32_t kMcgCapMsr = 0x179;
static constexpr uint32_t kMcgStatusMsr = 0x17a;
static constexpr uint32_t kBankStatusMsrBase = 0x401;  // MCi_STATUS = base + 4*i
static constexpr uint32_t kBankMsrStride = 4;
static constexpr uint32_t kBankAddrOffset = 1;  // MCi_ADDR = status + 1
static constexpr uint32_t kBankMiscOffset = 2;  // MCi_MISC = status + 2
static constexpr uint32_t kMaxBanks = 32;       // MCG_CAP.Count is 8 bits; real parts have <= 32
static constexpr uint64_t kStatusValid = 1ull << 63;
static constexpr uint64_t kStatusOverflow = 1ull << 62;
static constexpr uint64_t kStatusUncorrected = 1ull << 61;
static constexpr uint64_t kStatusEnabled = 1ull << 60;
static constexpr uint64_t kStatusMiscValid = 1ull << 59;
static constexpr uint64_t kStatusAddrValid = 1ull << 58;
static constexpr uint64_t kStatusContextCorrupt = 1ull << 57;
static constexpr uint64_t kMcgStatusInProgress = 1ull << 2;  // MCIP

inline uint32_t BankCount(uint64_t mcgCap) {
    const uint32_t count = uint32_t(mcgCap & 0xff);
    return count < kMaxBanks ? count : kMaxBanks;
}
inline bool Valid(uint64_t status) { return status & kStatusValid; }
inline uint32_t McaCode(uint64_t status) { return uint32_t(status & 0xffff); }
inline uint32_t ModelCode(uint64_t status) { return uint32_t((status >> 16) & 0xffff); }
// Short class for logs: "fatal" (UC and PCC: the CPU cannot continue, a
// shutdown/reset follows), "uc" (uncorrected), "ce" (corrected), or "-".
inline const char* Severity(uint64_t status) {
    if (!Valid(status)) return "-";
    if ((status & kStatusUncorrected) && (status & kStatusContextCorrupt)) return "fatal";
    if (status & kStatusUncorrected) return "uc";
    return "ce";
}
}  // namespace mca

// Intel 100/200-series PCH power-management controller (PMC, 0:31.2) and
// TCO (via SMBus 0:31.4). Offsets and bits as coreboot soc/intel/skylake pmc.h
// and smbus.h; this PCH (Z370, 200-series) uses the same layout.
namespace pch {
static constexpr uint8_t kPmcDevice = 31, kPmcFunction = 2;
static constexpr uint8_t kSmbusDevice = 31, kSmbusFunction = 4;
static constexpr uint8_t kAbase = 0x40, kPwrmBase = 0x48;
static constexpr uint8_t kGenPmconA = 0xa0, kGenPmconB = 0xa4, kEtr3 = 0xac;
static constexpr uint8_t kTcoBase = 0x50, kTcoCtl = 0x54;
static constexpr uint32_t kTcoBaseEnable = 1u << 8;
static constexpr uint16_t kTcoBaseMask = 0xffe0;
static constexpr uint16_t kAbaseMask = 0xff80;
static constexpr uint16_t kTco1Status = 0x04, kTco2Status = 0x06, kTco1Control = 0x08;
static constexpr uint16_t kPmTimerOffset = 0x08;  // PM1_TMR = ABASE + 8; PM1_STS = ABASE + 0

// GEN_PMCON_A
static constexpr uint32_t kGblRstSts = 1u << 24;   // a global reset happened
static constexpr uint32_t kMs4v = 1u << 18;        // SLP_S4# minimum assertion violated
static constexpr uint32_t kSusPwrFlr = 1u << 16;   // suspend well lost power
static constexpr uint32_t kPwrFlrA = 1u << 14;     // power failure
static constexpr uint32_t kHostRstSts = 1u << 9;   // host reset (CF9 or similar)
// GEN_PMCON_B
static constexpr uint32_t kRtcBatteryDead = 1u << 2;
static constexpr uint32_t kPwrFlrB = 1u << 1;
// PM1_STS
static constexpr uint16_t kPwrBtnOverride = 1u << 11;  // 4 s power-button override
static constexpr uint16_t kWakeStatus = 1u << 15;
// TCO2_STS
static constexpr uint16_t kSecondTimeout = 1u << 1;  // TCO watchdog expired twice -> reset
static constexpr uint16_t kBootStatus = 1u << 2;     // TCO reset with no BIOS fetch
// TCO1_CNT
static constexpr uint16_t kTcoTimerHalt = 1u << 11;

// A comma-free, space-separated list of the set reset-relevant bits.
struct Flags { char text[160]; };
inline void FlagAppend(Flags& f, uint32_t& n, const char* s) {
    if (n && n + 1 < sizeof(f.text)) f.text[n++] = ' ';
    while (*s && n + 1 < sizeof(f.text)) f.text[n++] = *s++;
    f.text[n] = 0;
}
inline Flags Decode(uint32_t pmconA, uint32_t pmconB, bool pm1Valid, uint16_t pm1,
                    bool tcoValid, uint16_t tco2) {
    Flags f{}; uint32_t n = 0;
    if (pmconA & kGblRstSts) FlagAppend(f, n, "GBL_RST_STS");
    if (pmconA & kMs4v) FlagAppend(f, n, "MS4V");
    if (pmconA & kSusPwrFlr) FlagAppend(f, n, "SUS_PWR_FLR");
    if (pmconA & kPwrFlrA) FlagAppend(f, n, "PWR_FLR");
    if (pmconA & kHostRstSts) FlagAppend(f, n, "HOST_RST_STS");
    if (pmconB & kRtcBatteryDead) FlagAppend(f, n, "RTC_BATTERY_DEAD");
    if (pmconB & kPwrFlrB) FlagAppend(f, n, "PWR_FLR_B");
    if (pm1Valid && (pm1 & kPwrBtnOverride)) FlagAppend(f, n, "PWRBTNOR_STS");
    if (tcoValid && (tco2 & kSecondTimeout)) FlagAppend(f, n, "SECOND_TO_STS");
    if (tcoValid && (tco2 & kBootStatus)) FlagAppend(f, n, "BOOT_STS");
    if (!n) FlagAppend(f, n, "none");
    return f;
}
}  // namespace pch

struct ResetCauseBank { uint8_t cpu = 0, bank = 0; uint64_t status = 0, addr = 0, misc = 0; };
struct ResetCauseSnapshot {
    bool captured = false;
    uint64_t mcgCap = 0, mcgStatus = 0;
    uint32_t banks = 0, cpusRead = 0, validBanks = 0, droppedBanks = 0;
    static constexpr uint32_t kMaxRecords = 48;
    ResetCauseBank records[kMaxRecords]{};
    bool pmc = false; uint32_t pmcId = 0, abase = 0, pwrmBase = 0, pmconA = 0, pmconB = 0, etr3 = 0;
    bool pm1Valid = false; uint16_t pm1Status = 0;
    bool tcoValid = false; uint32_t smbusId = 0, tcoBaseReg = 0, tcoCtl = 0;
    uint16_t tco1Status = 0, tco2Status = 0, tco1Control = 0;
    bool bert = false, bertRegionRead = false;
    uint32_t bertLength = 0; uint64_t bertRegion = 0;
    uint32_t bertBlockStatus = 0, bertDataLength = 0, bertSeverity = 0;
};

#ifndef BROOK_HOST_TEST
// Each AP calls this on itself before reporting online (core-scope MCA banks).
void ResetCauseCaptureAp(uint32_t cpuIndex);
// BSP, after SMP bring-up: own banks, PCH status, BERT; then logs "reset-cause:" lines.
void ResetCauseCaptureAndLog();
const ResetCauseSnapshot& ResetCauseGet();
#endif
}  // namespace brook
