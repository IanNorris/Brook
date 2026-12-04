#include "tpm.h"

#include "acpi.h"
#include "kvmclock.h"
#include "memory/physical_memory.h"
#include "memory/virtual_memory.h"
#include "scheduler.h"
#include "kprintf.h"
#include "tpm_wire.h"
#include "tsc_clock.h"

namespace brook {
namespace {

constexpr uint64_t PageBytes = 4096;
constexpr uint64_t CommandBudgetNs = 2'000'000'000;
constexpr uint64_t LocalityBudgetNs = 750'000'000;
constexpr uint32_t InvalidRead = ~uint32_t{0};

TpmInfo g_info{};
uint64_t g_registers;
uint64_t g_cachedLockout;
bool g_busy, g_uncertain;

struct Owner {
    const bool held = !__atomic_exchange_n(&g_busy, true, __ATOMIC_ACQUIRE);
    ~Owner() { if (held) __atomic_store_n(&g_busy, false, __ATOMIC_RELEASE); }
};

uint64_t Now() {
    if (KvmClockStableAvailable()) return KvmClockReadNs();
    if (TscClockAvailable()) return TscClockReadNs();
    return 0;
}

bool Before(uint64_t deadline) {
    const uint64_t now = Now();
    return now && now < deadline;
}

// Shared by all waits in one service call, including locality and cleanup.
// The poll cap bounds execution if a normally stable clock stops advancing.
// Sixty-four tests per millisecond keeps useful sub-ms responsiveness without
// spinning continuously; at most 768 sleeps can be requested across the call.
struct PollBudget {
    uint32_t polls = 64 * 768;
};

template<class Predicate>
bool Wait(PollBudget& budget, uint64_t deadline, Predicate ready) {
    while (budget.polls && Before(deadline)) {
        --budget.polls;
        if (ready()) return true;
        __asm__ volatile("pause" ::: "memory");
        if ((budget.polls & 63u) == 0 && budget.polls) SchedulerSleepMs(1);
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
constexpr uint32_t LocalState = 0, LocalControl = 8, LocalStatus = 0xc, Interface = 0x30;
constexpr uint32_t Request = tpm::CrbControlOffset, Status = 0x44, Start = 0x4c;
constexpr uint32_t CommandSize = 0x58, CommandAddress = 0x5c;
constexpr uint32_t ResponseSizeRegister = 0x64, ResponseAddress = 0x68, Data = 0x80;
constexpr uint32_t LocalValid = 1u << 7, LocalAssigned = 1u << 1, ActiveLocality = 7u << 2;
constexpr uint32_t RequestAccess = 1, Relinquish = 2, Granted = 1;
constexpr uint32_t Ready = 1, Idle = 2, Fatal = 1, IdleStatus = 2, Invoke = 1;
constexpr uint32_t CapLocality = 1u << 8, IdleBypass = 1u << 9;

bool Buffer(uint32_t lengthReg, uint32_t addressReg, uint32_t needed, uint32_t& offset) {
    const uint32_t length = Read32(lengthReg);
    const uint64_t address = uint64_t(Read32(addressReg)) | (uint64_t(Read32(addressReg + 4)) << 32);
    if (address < tpm::LocalityZeroBase + Data || address >= tpm::LocalityZeroBase + PageBytes ||
        length < needed || length > tpm::LocalityZeroBase + PageBytes - address) return false;
    offset = uint32_t(address - tpm::LocalityZeroBase);
    return true;
}

TpmResult Transfer(const uint8_t* command, uint32_t count, uint8_t* response,
                   uint32_t& responseBytes, PollBudget& budget, uint64_t deadline, uint64_t acquireDeadline) {
    const uint32_t loc = Read32(LocalState);
    const uint32_t interface = Read32(Interface);
    if (loc == InvalidRead || !(loc & LocalValid) || (interface & 0xf) != 1)
        return TpmResult::InterfaceError;
    if (loc & LocalAssigned) return TpmResult::Busy;
    if (!Before(acquireDeadline)) return TpmResult::Timeout;
    Write32(LocalControl, RequestAccess);
    if (!Wait(budget, acquireDeadline, [] {
        const uint32_t state = Read32(LocalState);
        const uint32_t status = Read32(LocalStatus);
        return (state & (LocalValid | LocalAssigned | ActiveLocality)) == (LocalValid | LocalAssigned) &&
               status != InvalidRead && (status & Granted);
    })) {
        g_uncertain = true; // A late grant must not be mistaken for a new owner.
        return TpmResult::Timeout;
    }

    TpmResult result = TpmResult::InterfaceError;
    bool issued = false;
    bool idleTransition = false;
    bool injectable = false;
    uint32_t in = 0, out = 0;
    const uint32_t status = Read32(Status);
    const bool idleBypass = interface & IdleBypass;
    if (status == InvalidRead || (status & Fatal) || Read32(Start) != 0 || Read32(Request) != 0) {
        g_uncertain = true;
    } else if (!Buffer(CommandSize, CommandAddress, count, in) ||
               !Buffer(ResponseSizeRegister, ResponseAddress, tpm::PropertyBytes, out)) {
        result = TpmResult::Unadmitted;
    } else if (!Before(deadline)) {
        result = TpmResult::Timeout;
    } else {
        injectable = idleBypass || (status & IdleStatus);
        if (!idleBypass && injectable) {
            idleTransition = true;
            Write32(Request, Ready);
            injectable = Wait(budget, deadline, [] {
                const uint32_t current = Read32(Status);
                return current != InvalidRead && !(current & (Fatal | IdleStatus)) && Read32(Request) == 0;
            });
        }
        if (!injectable) {
            result = idleTransition ? TpmResult::Timeout : TpmResult::Busy;
            if (idleTransition) g_uncertain = true;
        } else if (Before(deadline)) {
            for (uint32_t i = 0; i < count; ++i) Write8(in + i, command[i]);
            Write32(Start, Invoke);
            issued = true;
            if (!Wait(budget, deadline, [] { return Read32(Start) == 0; })) {
                result = TpmResult::Timeout;
                g_uncertain = true;
            } else if (Read32(Status) & Fatal) {
                g_uncertain = true;
            } else {
                for (uint32_t i = 0; i < tpm::HeaderBytes; ++i) response[i] = Read8(out + i);
                if (!tpm::ResponseSize(response, responseBytes)) result = TpmResult::InvalidResponse;
                else {
                    for (uint32_t i = tpm::HeaderBytes; i < responseBytes; ++i) response[i] = Read8(out + i);
                    result = TpmResult::Success;
                }
            }
        } else {
            result = TpmResult::Timeout;
        }
    }
    if (!g_uncertain) {
        if (!idleBypass && (idleTransition || issued)) {
            Write32(Request, Idle);
            if (!Wait(budget, deadline, [] {
                const uint32_t current = Read32(Status);
                return current != InvalidRead && !(current & Fatal) && (current & IdleStatus) &&
                       Read32(Request) == 0;
            })) {
                g_uncertain = true;
                if (result == TpmResult::Success) result = TpmResult::Timeout;
            }
        }
        if (!g_uncertain) Write32(LocalControl, Relinquish);
    }
    return result;
}
} // namespace crb

namespace fifo {
constexpr uint32_t Access = 0, Status = 0x18, Data = 0x24, Capability = 0x14, Interface = 0x30, DeviceId = 0xf00;
constexpr uint8_t AccessValid = 0x80, Active = 0x20, Use = 2;
constexpr uint8_t Valid = 0x80, Ready = 0x40, Go = 0x20, Available = 0x10, Expect = 8;
constexpr uint32_t Tpm20StatusFamily = 1u << 26, StatusFamilyMask = 3u << 26;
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

bool ReadResponse(uint8_t* response, uint32_t& responseBytes, PollBudget& budget, uint64_t deadline) {
    uint32_t length = tpm::HeaderBytes, cursor = 0, burst = 0;
    while (cursor < length) {
        if (!burst) burst = Burst(budget, deadline, Valid | Available);
        if (!burst) return false;
        --burst;
        response[cursor++] = Read8(Data);
        if (cursor == tpm::HeaderBytes && !tpm::ResponseSize(response, length)) return false;
    }
    responseBytes = length;
    return Wait(budget, deadline, [] { return State(Valid | Available, Valid); });
}

TpmResult Transfer(const uint8_t* command, uint32_t count, uint8_t* response,
                   uint32_t& responseBytes, PollBudget& budget, uint64_t deadline, uint64_t acquireDeadline) {
    const uint8_t access = Read8(Access);
    if (access == 0xff || !(access & AccessValid)) return TpmResult::InterfaceError;
    if (access & Active) return TpmResult::Busy;
    if (!Before(acquireDeadline)) return TpmResult::Timeout;
    Write8(Access, Use);
    if (!Wait(budget, acquireDeadline, [] {
        const uint8_t current = Read8(Access);
        return current != 0xff && (current & (AccessValid | Active)) == (AccessValid | Active);
    })) {
        g_uncertain = true;
        return TpmResult::Timeout;
    }
    TpmResult result = TpmResult::Timeout;
    if (!State(StatusFamilyMask, Tpm20StatusFamily)) {
        result = TpmResult::InterfaceError;
    } else if (Before(deadline)) {
        Write8(Status, Ready);
        if (Wait(budget, deadline, [] { return State(Ready, Ready); })) {
            uint32_t cursor = 0;
            while (cursor < count - 1) {
                uint32_t burst = Burst(budget, deadline, 0);
                if (!burst) break;
                while (burst-- && cursor < count - 1) Write8(Data, command[cursor++]);
                if (!Wait(budget, deadline, [] { return State(Valid | Expect, Valid | Expect); })) break;
            }
            if (cursor == count - 1 && Before(deadline) &&
                Wait(budget, deadline, [] { return State(Valid | Expect, Valid | Expect); })) {
                Write8(Data, command[count - 1]);
                if (Wait(budget, deadline, [] { return State(Valid | Expect, Valid); })) {
                    Write8(Status, Go);
                    if (Wait(budget, deadline, [] { return State(Valid | Available, Valid | Available); })) {
                        result = ReadResponse(response, responseBytes, budget, deadline) ? TpmResult::Success :
                                                                                   TpmResult::InvalidResponse;
                    } else {
                        g_uncertain = true;
                    }
                }
            }
        }
        if (!g_uncertain) Write8(Status, Ready);
    }
    if (!g_uncertain) Write8(Access, Active);
    return result;
}
} // namespace fifo

TpmResult Command(const uint8_t* command, uint32_t count, PollBudget& budget, uint64_t deadline,
                  uint32_t& tpmRc, uint32_t& value) {
    if (!tpm::AllowedCommand(command, count)) return TpmResult::InterfaceError;
    if (g_uncertain) return TpmResult::InterfaceError;
    const uint64_t now = Now();
    if (!now) return TpmResult::NoClock;
    if (now >= deadline) return TpmResult::Timeout;
    const uint64_t localityDeadline = deadline - now < LocalityBudgetNs ? deadline : now + LocalityBudgetNs;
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
}

TpmInfo TpmReadInfo() {
    TpmInfo out = g_info;
    if (out.result != TpmResult::Success) return out;
    Owner owner;
    if (!owner.held) { out.result = TpmResult::Busy; return out; }
    const uint64_t now = Now();
    if (!now) { out.result = TpmResult::NoClock; return out; }
    const uint64_t deadline = now + CommandBudgetNs;
    PollBudget budget;
    using tpm::Property;
    const struct { Property id; TpmProperty* result; } queries[]{
        {Property::Manufacturer, &out.manufacturer}, {Property::Firmware1, &out.firmware1},
        {Property::Firmware2, &out.firmware2}, {Property::Permanent, &out.permanent},
        {Property::StartupClear, &out.startupClear}, {Property::LockoutCounter, &out.lockoutCounter},
        {Property::MaxAuthFail, &out.maxAuthFail}, {Property::LockoutInterval, &out.lockoutInterval},
        {Property::LockoutRecovery, &out.lockoutRecovery}
    };
    for (const auto& query : queries) {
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

TpmShutdownResult TpmShutdownClear() {
    TpmShutdownResult out{g_info.result, 0, CachedLockout()};
    if (out.result != TpmResult::Success) return out;
    const uint64_t now = Now();
    if (!now) { out.result = TpmResult::NoClock; return out; }
    Owner owner;
    if (!owner.held) { out.result = TpmResult::Busy; return out; }
    uint32_t unused = 0;
    uint8_t command[tpm::ShutdownBytes]{};
    tpm::MakeShutdown(command);
    PollBudget budget;
    out.result = Command(command, sizeof(command), budget, now + CommandBudgetNs, out.tpmRc, unused);
    return out;
}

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
