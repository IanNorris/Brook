#include "tpm.h"

#include "acpi.h"
#include "kvmclock.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "kprintf.h"
#include "tpm_crb.h"
#include "tpm_deadline.h"
#include "tpm_fifo.h"
#if defined(BROOK_TPM_SEAL)
#include "tpm2/tpm2_wire.h"
#endif
#include "tsc_clock.h"

namespace brook {
namespace {

constexpr uint64_t PageBytes = 4096;
constexpr uint32_t InvalidRead = ~uint32_t{0};

TpmInfo g_info{};
uint64_t g_registers;
uint64_t g_cachedLockout;
bool g_busy, g_uncertain;
tpm::FinalStep g_finalStep;

struct Owner {
    const bool held = !__atomic_exchange_n(&g_busy, true, __ATOMIC_ACQUIRE);
    ~Owner() { if (held) __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE); }
};

enum class DeadlineClock { None, Pvclock, NativeTsc };

struct PollBudget {
    const DeadlineClock clock;
    const uint64_t started;
    tpm::ElapsedDeadline elapsed;

    PollBudget()
        : clock(KvmClockStableAvailable() ? DeadlineClock::Pvclock :
                TscClockAvailable() ? DeadlineClock::NativeTsc : DeadlineClock::None),
          started(Now()), elapsed{started} {}

    uint64_t Now() const {
        if (clock == DeadlineClock::Pvclock) {
            uint64_t sample = 0;
            return KvmClockReadStableNs(&sample) ? sample : 0;
        }
        return clock == DeadlineClock::NativeTsc ? TscClockReadNs() : 0;
    }

    bool Before(uint64_t deadline) { return elapsed.Before(Now(), deadline); }
    uint64_t ForPhase(uint64_t overall, uint64_t maximumNs) const {
        return elapsed.ForPhase(overall, maximumNs);
    }
};

template<class Predicate>
bool Wait(PollBudget& budget, uint64_t deadline, Predicate ready) {
    // No scheduler sleep: it could stay blocked when the selected clock
    // stops advancing. The selected clock is bounded and never replaced.
    while (budget.Before(deadline)) {
        if (ready()) return true;
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

uint32_t Read32(uint32_t offset) {
    return *reinterpret_cast<const volatile uint32_t*>(g_registers + offset);
}

void Write32(uint32_t offset, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(g_registers + offset) = value;
}

uint8_t Read8(uint32_t offset) {
    return *reinterpret_cast<const volatile uint8_t*>(g_registers + offset);
}

void Write8(uint32_t offset, uint8_t value) {
    *reinterpret_cast<volatile uint8_t*>(g_registers + offset) = value;
}

bool PortPageAllowed() {
    BootResourceClassification range{};
    if (!AcpiClassifyBootRange(tpm::LocalityZeroBase, PageBytes, range)) return false;
    const uint32_t mmio = 1u << uint32_t(MemoryType::Mmio);
    // EFI may omit the architectural locality-0 aperture. Refuse any
    // overlapping non-MMIO descriptor, even if it is marked reserved.
    return !(range.types & ~mmio);
}

uint64_t MapPortPage(uint64_t physical) {
    const auto virt = VmmAllocPages(1, VMM_WRITABLE, MemTag::Device, KernelPid);
    if (!virt) return 0;
    const auto old = VmmVirtToPhys(KernelPageTable, virt);
    VmmUnmapPage(KernelPageTable, virt);
    if (old) PmmFreePage(old);
    if (!VmmMapPage(KernelPageTable, virt, PhysicalAddress(physical),
                    VMM_WRITABLE | VMM_NO_EXEC | VMM_CACHE_DISABLE | VMM_WRITE_THRU,
                    MemTag::Device, KernelPid)) return 0;
    return virt.raw();
}

namespace crb {
using namespace tpm::crb;
constexpr uint32_t Interface = 0x30;
constexpr uint32_t CapLocality = 1u << 8;

TpmCrbSnapshot SnapshotCrb() {
    if (!g_registers || g_info.transport != TpmTransport::Crb || (Read32(Interface) & 0xf) != 1)
        return {};
    TpmCrbSnapshot snapshot{true, Read32(LocalState), Read32(LocalStatus), Read32(Status),
                            Read32(Start), Read32(Request)};
    if (snapshot.localState == InvalidRead || snapshot.localStatus == InvalidRead ||
        snapshot.status == InvalidRead || snapshot.start == InvalidRead || snapshot.request == InvalidRead)
        return {};
    return snapshot;
}

// Only called by the serialized direct-CRB path after its aperture and
// interface have been admitted. Preserve one shutdown sample even if info
// queries exhausted the boot's diagnostic allowance.
void ReportControlFailure(const char* phase, TpmResult result, bool finalCommand) {
    if (result == TpmResult::Success || result == TpmResult::DeviceError) return;
    static unsigned reports;
    if (!finalCommand && reports >= 8) return;
    if (!finalCommand) ++reports;
    const uint32_t localState = Read32(LocalState), localStatus = Read32(LocalStatus);
    const uint32_t status = Read32(Status), start = Read32(Start), request = Read32(Request);
    KPrintf("tpm: crb phase=%s result=%s LocalState=0x%x LocalStatus=0x%x Status=0x%x Start=0x%x Request=0x%x "
            "CmdSize=0x%x CmdAddr=0x%x RspSize=0x%x RspAddr=0x%x\n",
            phase, TpmResultName(result), localState, localStatus, status, start, request,
            Read32(CommandSize), Read32(CommandAddress), Read32(ResponseSizeRegister), Read32(ResponseAddress));
}

// Register access and bounded waits for tpm::crb::Transact.
struct CrbIo {
    PollBudget& budget;
    uint64_t deadline, acquire;
    bool& uncertain;
    uint32_t Read32(uint32_t offset) const { return brook::Read32(offset); }
    void Write32(uint32_t offset, uint32_t value) const { brook::Write32(offset, value); }
    uint8_t Read8(uint32_t offset) const { return brook::Read8(offset); }
    void Write8(uint32_t offset, uint8_t value) const { brook::Write8(offset, value); }
    bool Before() { return budget.Before(deadline); }
    bool BeforeAcquire() { return budget.Before(acquire); }
    bool BeforePhase() { return budget.Before(budget.ForPhase(deadline, tpm::CrbTransitionBudgetNs)); }
    template<class P> bool Wait(P p) { return brook::Wait(budget, deadline, p); }
    template<class P> bool WaitAcquire(P p) { return brook::Wait(budget, acquire, p); }
    template<class P> bool WaitPhase(P p) {
        return brook::Wait(budget, budget.ForPhase(deadline, tpm::CrbTransitionBudgetNs), p);
    }
};

TpmResult Transfer(const uint8_t* command, uint32_t count, uint8_t* response,
                   uint32_t& responseBytes, PollBudget& budget, uint64_t deadline, uint64_t acquireDeadline,
                   uint32_t capacity = tpm::PropertyBytes) {
    const bool finalCommand = count == tpm::ShutdownBytes;
    if ((Read32(Interface) & 0xf) != 1) {
        ReportControlFailure("interface", TpmResult::InterfaceError, finalCommand);
        return TpmResult::InterfaceError;
    }
    CrbIo io{budget, deadline, acquireDeadline, g_uncertain};
    const char* phase = "prepare";
    const TpmResult result = tpm::crb::Transact(io, command, count, response, capacity,
                                                responseBytes, phase);
    ReportControlFailure(phase, result, finalCommand);
    return result;
}
} // namespace crb

namespace fifo {
using namespace tpm::fifo;
constexpr uint32_t Data = 0x24, Capability = 0x14, Interface = 0x30, DeviceId = 0xf00;
constexpr uint8_t Valid = 0x80, Go = 0x20;
constexpr uint32_t CapLocality = 1u << 8;

bool State(uint32_t mask, uint32_t expected) {
    const uint32_t status = Read32(Status);
    return status != InvalidRead && (status & mask) == expected;
}

uint32_t Burst(PollBudget& budget, uint64_t deadline, uint32_t bits) {
    uint32_t burst = 0;
    Wait(budget, deadline, [&] {
        const uint32_t status = Read32(Status);
        if (status == InvalidRead || (status & bits) != bits) return false;
        burst = (status >> 8) & 0xffff;
        return burst != 0;
    });
    return burst;
}

bool ReadResponse(uint8_t* response, uint32_t& responseBytes, PollBudget& budget, uint64_t deadline,
                  uint32_t capacity = tpm::PropertyBytes) {
    uint32_t length = tpm::HeaderBytes, cursor = 0, burst = 0;
    const auto sized = [&] {
        if (capacity == tpm::PropertyBytes) return tpm::ResponseSize(response, length);
        length = tpm::GetBe(response + 2, 4); // seal path: either tag, bounded by the caller's buffer
        const uint32_t tag = tpm::GetBe(response, 2);
        return (tag == 0x8001 || tag == 0x8002) && length >= tpm::HeaderBytes && length <= capacity;
    };
    while (cursor < length) {
        if (!burst) burst = Burst(budget, deadline, Valid | Available);
        if (!burst) return false;
        --burst;
        response[cursor++] = Read8(Data);
        if (cursor == tpm::HeaderBytes && !sized()) return false;
    }
    responseBytes = length;
    return Wait(budget, deadline, [] { return State(Valid | Available, Valid); });
}

TpmResult Transfer(const uint8_t* command, uint32_t count, uint8_t* response,
                   uint32_t& responseBytes, PollBudget& budget, uint64_t deadline, uint64_t acquireDeadline,
                   uint32_t capacity = tpm::PropertyBytes) {
    bool requested = false;
    const auto claim = ClaimLocalityZero(Read8, Read32, Write8,
        [&] { return budget.Before(acquireDeadline); },
        [&](auto predicate) { return Wait(budget, acquireDeadline, predicate); }, requested);
    if (claim != TpmResult::Success) {
        if (requested) g_uncertain = true;
        return claim;
    }
    TpmResult result = TpmResult::Timeout;
    if (!State(StatusFamilyMask, Tpm20StatusFamily)) {
        result = TpmResult::InterfaceError;
    } else if (budget.Before(deadline)) {
        if (!State(Ready, Ready)) Write8(Status, Ready);
        if (Wait(budget, deadline, [] { return State(Ready, Ready); })) {
            uint32_t cursor = 0;
            while (cursor < count - 1) {
                uint32_t burst = Burst(budget, deadline, 0);
                if (!burst) break;
                while (burst-- && cursor < count - 1) Write8(Data, command[cursor++]);
                if (!Wait(budget, deadline, [] { return State(Valid | Expect, Valid | Expect); })) break;
            }
            if (cursor == count - 1 && budget.Before(deadline) &&
                Wait(budget, deadline, [] { return State(Valid | Expect, Valid | Expect); })) {
                Write8(Data, command[count - 1]);
                if (Wait(budget, deadline, [] {
                    return State(Valid | Expect, Valid) && LocalityZeroOwned(Read8(Access));
                })) {
                    Write8(Status, Go);
                    if (Wait(budget, deadline, [] { return State(Valid | Available, Valid | Available); })) {
                        result = ReadResponse(response, responseBytes, budget, deadline, capacity) ? TpmResult::Success :
                                                                                   TpmResult::InvalidResponse;
                    } else {
                        g_uncertain = true;
                    }
                }
            }
        }
        if (!g_uncertain && LocalityZeroOwned(Read8(Access))) Write8(Status, Ready);
    }
    if (!g_uncertain && LocalityZeroOwned(Read8(Access))) Write8(Access, Active);
    return result;
}
} // namespace fifo

TpmResult Command(const uint8_t* command, uint32_t count, PollBudget& budget, uint64_t deadline,
                  uint32_t& tpmRc, uint32_t& value) {
    if (!tpm::AllowedCommand(command, count)) return TpmResult::InterfaceError;
    if (g_uncertain) {
        // Sticky after an unfinished transaction. Say so once per boot, and
        // again for the final Shutdown, so a refused command is never silent.
        static bool reported;
        if (!reported || count == tpm::ShutdownBytes)
            KPrintf("tpm: command 0x%x refused: an earlier transaction left the interface uncertain\n",
                    tpm::GetBe(command + 6, 4));
        reported = true;
        return TpmResult::InterfaceError;
    }
    if (!budget.Before(deadline)) return TpmResult::Timeout;
    const uint64_t localityDeadline = budget.ForPhase(deadline, tpm::LocalityBudgetNs);
    uint8_t response[tpm::PropertyBytes]{};
    uint32_t size = 0;
    const TpmResult result = g_info.transport == TpmTransport::Crb ?
        crb::Transfer(command, count, response, size, budget, deadline, localityDeadline) :
        fifo::Transfer(command, count, response, size, budget, deadline, localityDeadline);
    if (result != TpmResult::Success) return result;
    return tpm::ParseResponse(response, size, command, tpmRc, value);
}

TpmProperty CachedLockout() {
    const uint64_t cache = __atomic_load_n(&g_cachedLockout, __ATOMIC_ACQUIRE);
    return {uint32_t(cache), (cache >> 32) != 0};
}

} // namespace

void TpmDiscover() {
    struct LogResult {
        ~LogResult() {
            KPrintf("tpm: discovery TPM2=%u TCPA=%u StartMethod=%u control=0x%016lx localityMask=%x transport=%s result=%s\n",
                    g_info.tpm2 ? 1u : 0u, g_info.tcpa ? 1u : 0u, g_info.startMethod,
                    g_info.controlArea, g_info.localityMask, TpmTransportName(g_info.transport),
                    TpmResultName(g_info.result));
        }
    } logResult;

    uint8_t prefix[52]{};
    const auto legacy = AcpiTpmTablePrefix(false, prefix);
    if (legacy == AcpiTpmTableResult::Found) {
        g_info.tcpa = true;
        g_info.tcpaPlatformClass = uint16_t(tpm::GetLe(prefix + 36, 2));
    }
    const auto modern = AcpiTpmTablePrefix(true, prefix);
    if (modern == AcpiTpmTableResult::Absent) {
        if (g_info.tcpa) g_info.result = TpmResult::Unsupported;
        else if (legacy == AcpiTpmTableResult::Invalid) g_info.result = TpmResult::InvalidTable;
        return;
    }
    tpm::Table table{};
    if (modern == AcpiTpmTableResult::Invalid || !tpm::ParseTpm2Prefix(prefix, sizeof(prefix), table)) {
        g_info.result = TpmResult::InvalidTable;
        return;
    }
    g_info.tpm2 = true;
    g_info.startMethod = table.method;
    g_info.controlArea = table.control;
    g_info.result = TpmResult::Unsupported;
    switch (table.method) {
        case 2: case 8:
            g_info.transport = TpmTransport::AcpiStart;
            return;
        case 6:
            g_info.transport = TpmTransport::Fifo;
            break;
        case 7:
            g_info.transport = TpmTransport::Crb;
            break;
        default:
            return;
    }
    g_info.result = TpmResult::Unadmitted;
    if (!tpm::FixedLocalityZero(table) || !PortPageAllowed()) return;
    g_registers = MapPortPage(tpm::LocalityZeroBase);
    if (!g_registers) return;

    g_info.result = TpmResult::InterfaceError;
    if (g_info.transport == TpmTransport::Crb) {
        const uint32_t interface = Read32(crb::Interface);
        if ((interface & 0xf) != 1 || Read32(crb::LocalState) == InvalidRead) return;
        g_info.localityMask = interface & crb::CapLocality ? 0x1f : 1;
    } else {
        const uint32_t id = Read32(fifo::DeviceId);
        const uint32_t interface = Read32(fifo::Interface);
        if (!id || id == InvalidRead || Read32(fifo::Capability) == InvalidRead ||
            (interface & 0xf) != 0 ||
            !fifo::State(fifo::StatusFamilyMask, fifo::Tpm20StatusFamily)) return;
        g_info.localityMask = interface & fifo::CapLocality ? 0x1f : 1;
    }
    g_info.result = TpmResult::Success;
    g_info.initialCrb = crb::SnapshotCrb();
}

void TpmReplayBootDiscovery(const char* boot) {
    static bool replayed;
    if (__atomic_exchange_n(&replayed, true, __ATOMIC_ACQ_REL)) return;
    KPrintf("tpm: late discovery boot=%s TPM2=%u TCPA=%u StartMethod=%u control=0x%016lx localityMask=%x transport=%s result=%s\n",
            boot, g_info.tpm2 ? 1u : 0u, g_info.tcpa ? 1u : 0u, g_info.startMethod,
            g_info.controlArea, g_info.localityMask, TpmTransportName(g_info.transport),
            TpmResultName(g_info.result));
    const auto& snapshot = g_info.initialCrb;
    if (snapshot.valid)
        KPrintf("tpm: initial CRB boot=%s LocalState=0x%x LocalStatus=0x%x Status=0x%x Start=0x%x Request=0x%x\n",
                boot, snapshot.localState, snapshot.localStatus, snapshot.status, snapshot.start, snapshot.request);
    // One GetCapability sample per boot, so the lockout counter is in the
    // persisted log without an operator query.
    if (g_info.result == TpmResult::Success) TpmLogInfo("boot");
}

TpmInfo TpmReadInfo() {
    TpmInfo out = g_info;
    if (out.result != TpmResult::Success) return out;
    Owner owner;
    if (g_finalStep.Sealed()) {
        out.result = TpmResult::Quiesced;
        out.lockoutCounter = CachedLockout();
        return out;
    }
    if (!owner.held) { out.result = TpmResult::Busy; return out; }
    PollBudget budget;
    if (!budget.started || budget.started > ~uint64_t{0} - tpm::ServiceBudgetNs) {
        out.result = TpmResult::NoClock; return out;
    }
    const uint64_t deadline = budget.started + tpm::ServiceBudgetNs;
    using tpm::Property;
    const struct { Property id; TpmProperty* result; } queries[]{
        {Property::Manufacturer, &out.manufacturer}, {Property::Firmware1, &out.firmware1},
        {Property::Firmware2, &out.firmware2}, {Property::Permanent, &out.permanent},
        {Property::StartupClear, &out.startupClear}, {Property::LockoutCounter, &out.lockoutCounter},
        {Property::MaxAuthFail, &out.maxAuthFail}, {Property::LockoutInterval, &out.lockoutInterval},
        {Property::LockoutRecovery, &out.lockoutRecovery}
    };
    for (const auto& query : queries) {
        if (g_finalStep.Sealed()) { out.result = TpmResult::Quiesced; break; }
        uint8_t command[tpm::GetBytes]{};
        tpm::MakeGet(command, query.id);
        uint32_t rc = 0, value = 0;
        const TpmResult result = Command(command, sizeof(command), budget, deadline, rc, value);
        if (result == TpmResult::Success) {
            *query.result = {value, true};
            if (query.id == Property::LockoutCounter)
                __atomic_store_n(&g_cachedLockout, (uint64_t{1} << 32) | value, __ATOMIC_RELEASE);
            continue;
        }
        out.result = result;
        out.tpmRc = rc;
        break;
    }
    return out;
}

void TpmLogInfo(const char* reason) {
    const auto info = TpmReadInfo();
    const auto value = [](const TpmProperty& property) -> long {
        return property.valid ? long(property.value) : -1;
    };
    KPrintf("tpm: info reason=%s result=%s rc=0x%x manufacturer=0x%lx lockoutCounter=%ld maxAuthFail=%ld "
            "lockoutInterval=%ld lockoutRecovery=%ld permanent=0x%lx startupClear=0x%lx\n",
            reason, TpmResultName(info.result), info.tpmRc, value(info.manufacturer), value(info.lockoutCounter),
            value(info.maxAuthFail), value(info.lockoutInterval), value(info.lockoutRecovery),
            value(info.permanent), value(info.startupClear));
}

TpmShutdownResult TpmShutdownClear() {
    TpmShutdownResult out{g_info.result, 0, CachedLockout(), {}};
    if (!g_finalStep.Seal()) { out.result = TpmResult::Quiesced; return out; }
    if (out.result != TpmResult::Success) return out;
    PollBudget budget;
    if (!budget.started || budget.started > ~uint64_t{0} - tpm::ServiceBudgetNs) {
        out.result = TpmResult::NoClock; return out;
    }
    Owner owner;
    if (!owner.held) { out.result = TpmResult::Busy; return out; }
    uint32_t unused = 0;
    uint8_t command[tpm::ShutdownBytes]{};
    tpm::MakeShutdown(command);
    out.result = Command(command, sizeof(command), budget, budget.started + tpm::ServiceBudgetNs, out.tpmRc, unused);
    if (out.result != TpmResult::Success && out.result != TpmResult::DeviceError) out.tpmRc = 0;
    out.finalCrb = crb::SnapshotCrb();
    return out;
}

#if defined(BROOK_TPM_SEAL)
// BRKVOL1 TPM slots (design 5.4). Off unless the `tpm-seal` boot flag armed it;
// every command must pass tpm2::SealCommandAllowed (no NV, no persistent
// handles, no hierarchy/DA/auth changes, PCR 12 only). Shares the busy owner,
// the sticky uncertainty flag and the final-shutdown seal with the
// diagnostic path, so nothing can follow the final Shutdown(CLEAR).
namespace { bool g_sealArmed; }

void TpmSealArm() { __atomic_store_n(&g_sealArmed, true, __ATOMIC_RELEASE); }
void TpmSealDisarm() { __atomic_store_n(&g_sealArmed, false, __ATOMIC_RELEASE); }

TpmResult TpmSealTransact(const uint8_t* command, uint32_t count, uint8_t* response, uint32_t capacity,
                          uint32_t& responseBytes) {
    responseBytes = 0;
    if (!__atomic_load_n(&g_sealArmed, __ATOMIC_ACQUIRE)) return TpmResult::Unsupported;
    if (g_info.result != TpmResult::Success) return g_info.result;
    if (!tpm2::SealCommandAllowed(command, count) || capacity < tpm::HeaderBytes) {
        KPrintf("tpm: seal command 0x%x refused by the allowlist\n", count >= 10 ? tpm::GetBe(command + 6, 4) : 0);
        return TpmResult::InterfaceError;
    }
    Owner owner;
    if (g_finalStep.Sealed()) return TpmResult::Quiesced;
    if (!owner.held) return TpmResult::Busy;
    if (g_uncertain) return TpmResult::InterfaceError;
    PollBudget budget;
    if (!budget.started || budget.started > ~uint64_t{0} - tpm::ServiceBudgetNs) return TpmResult::NoClock;
    // CreatePrimary (ECC key generation) can take far longer than a
    // GetCapability; allow up to 4 service budgets for one seal command.
    const uint64_t deadline = budget.started + 4 * tpm::ServiceBudgetNs;
    const uint64_t localityDeadline = budget.ForPhase(deadline, tpm::LocalityBudgetNs);
    return g_info.transport == TpmTransport::Crb ?
        crb::Transfer(command, count, response, responseBytes, budget, deadline, localityDeadline, capacity) :
        fifo::Transfer(command, count, response, responseBytes, budget, deadline, localityDeadline, capacity);
}
#endif

TpmTransport TpmDiscoveredTransport() { return g_info.transport; }

const char* TpmResultName(TpmResult result) {
    switch (result) {
        case TpmResult::Success: return "success";
        case TpmResult::Absent: return "absent";
        case TpmResult::Unsupported: return "unsupported";
        case TpmResult::InvalidTable: return "invalid-table";
        case TpmResult::Unadmitted: return "unadmitted-mmio";
        case TpmResult::NoClock: return "no-stable-clock";
        case TpmResult::Busy: return "busy";
        case TpmResult::Timeout: return "timeout";
        case TpmResult::InterfaceError: return "interface-error";
        case TpmResult::InvalidResponse: return "invalid-response";
        case TpmResult::DeviceError: return "tpm-error";
        case TpmResult::Quiesced: return "shutdown-quiesced";
    }
    return "unknown";
}

const char* TpmTransportName(TpmTransport transport) {
    switch (transport) {
        case TpmTransport::Crb: return "crb";
        case TpmTransport::Fifo: return "fifo";
        case TpmTransport::AcpiStart: return "acpi-start-unsupported";
        default: return "none";
    }
}

} // namespace brook
