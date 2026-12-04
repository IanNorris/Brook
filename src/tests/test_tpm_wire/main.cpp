#include <cassert>
#include <cstring>
#include <initializer_list>
#include "tpm_wire.h"
#include "tpm_crb.h"
#include "tpm_deadline.h"
#include "tpm_fifo.h"

using namespace brook;
using namespace brook::tpm;

static void TestCrbFirmwareLocality() {
    using namespace brook::tpm::crb;
    uint32_t regs[0x50 / 4]{};
    unsigned writes = 0;
    bool requested = false, canWrite = true, acknowledge = true;
    auto claim = [&] {
        return ClaimLocalityZero([&](uint32_t offset) { return regs[offset / 4]; },
            [&](uint32_t offset, uint32_t value) {
                assert(offset == LocalControl && value == RequestAccess);
                ++writes;
                if (!acknowledge) regs[LocalStatus / 4] = Seized;
            }, [&] { return canWrite; }, [&](auto predicate) { return predicate(); }, requested);
    };
    regs[LocalState / 4] = 0x83; // QEMU after the final firmware GoIdle.
    regs[LocalStatus / 4] = Granted;
    regs[Status / 4] = IdleStatus;
    assert(claim() == TpmResult::Success && requested && writes == 1);
    for (const auto offset : {Start, Request, Status, LocalState, LocalStatus}) {
        const uint32_t existing = regs[offset / 4];
        regs[offset / 4] = offset == LocalState ? existing | 4 :
            offset == LocalStatus ? existing | Seized : 1;
        assert(claim() == TpmResult::Busy && !requested && writes == 1);
        regs[offset / 4] = existing;
    }
    regs[Status / 4] = 0; // Command reception/completion is not Idle.
    assert(claim() == TpmResult::Busy && !requested && writes == 1);
    regs[Status / 4] = IdleStatus;
    canWrite = false;
    assert(claim() == TpmResult::Timeout && !requested && writes == 1);
    canWrite = true;
    acknowledge = false;
    assert(claim() == TpmResult::Timeout && requested && writes == 2);
    regs[LocalState / 4] = InvalidRead;
    assert(claim() == TpmResult::InterfaceError && !requested && writes == 2);
}

static void TestFifoFirmwareLocality() {
    using namespace brook::tpm::fifo;
    uint8_t access = 0xa1; // QEMU after the firmware drained the FIFO.
    uint32_t status = 0x04100040;
    unsigned writes = 0;
    bool requested = false, acknowledge = true;
    auto claim = [&] {
        return ClaimLocalityZero([&](uint32_t offset) {
                assert(offset == Access);
                return access;
            }, [&](uint32_t offset) {
                assert(offset == Status);
                return status;
            }, [&](uint32_t offset, uint8_t value) {
                assert(offset == Access && value == Use);
                ++writes;
                if (!acknowledge) access = AccessValid | Seized;
            }, [] { return true; }, [&](auto predicate) { return predicate(); }, requested);
    };
    assert(claim() == TpmResult::Success && requested && writes == 1);
    for (const auto bit : {Pending, Seized, Use}) {
        access = 0xa1 | bit;
        assert(claim() == TpmResult::Busy && !requested && writes == 1);
    }
    access = 0xa1;
    for (const auto value : {Tpm20StatusFamily, uint32_t(Tpm20StatusFamily | Ready | Available),
                             uint32_t(Tpm20StatusFamily | Ready | Expect), ~uint32_t{0}}) {
        status = value;
        assert(claim() == TpmResult::Busy && !requested && writes == 1);
    }
    status = Tpm20StatusFamily | Ready;
    acknowledge = false;
    assert(claim() == TpmResult::Timeout && requested && writes == 2);
    access = 0xff;
    assert(claim() == TpmResult::InterfaceError && !requested && writes == 2);
}

static void TestCrbHandshakes() {
    using namespace brook::tpm::crb;
    struct Device {
        uint32_t capability = 1u << 9;  // Advertised idle bypass, actual Idle state.
        uint32_t request = 0, status = IdleStatus, cancel = 1;
        uint32_t readyWrites = 0, idleWrites = 0, cancelClears = 0, invokes = 0;
        uint64_t now = 1, due = 0, delay = 120'000'000;
        uint32_t Read(uint32_t offset) const {
            if (offset == Request) return request;
            if (offset == Status) return status;
            assert(offset == Cancel);
            return cancel;
        }
        void Write(uint32_t offset, uint32_t value) {
            if (offset == Cancel) {
                assert(cancel == 1 && !value && status == 0 && request == 0);
                cancel = 0;
                ++cancelClears;
                return;
            }
            assert(offset == Request && !request);
            request = value;
            due = now + delay;
            if (value == CmdReady) { assert(status == IdleStatus); ++readyWrites; }
            else { assert(value == GoIdle && status == 0); ++idleWrites; }
        }
        void Step() {
            now += 1'000'000;
            if (request && now >= due) {
                status = request == GoIdle ? IdleStatus : 0;
                request = 0;
            }
        }
        void Invoke(const uint8_t* command, uint32_t count, uint8_t* reply) {
            assert(status == 0 && !request && !cancel && AllowedCommand(command, count));
            ++invokes;
            Header(reply, HeaderBytes, 0);
        }
    } device;
    auto read = [&](uint32_t offset) { return device.Read(offset); };
    auto write = [&](uint32_t offset, uint32_t value) { device.Write(offset, value); };
    const uint64_t overall = device.now + ServiceBudgetNs;
    ElapsedDeadline budget{device.now};
    auto wait = [&](auto ready) {
        const auto until = budget.ForPhase(overall, CrbTransitionBudgetNs);
        while (budget.Before(device.now, until)) {
            if (ready()) return true;
            device.Step();
        }
        return false;
    };
    assert(device.capability && device.status == IdleStatus);
    uint8_t command[GetBytes]{}, shutdown[ShutdownBytes]{}, reply[HeaderBytes]{};
    MakeGet(command, Property::LockoutCounter);
    MakeShutdown(shutdown);
    for (uint32_t i = 0; i < 2; ++i) {
        assert(Transition(read, write, wait, CmdReady));
        assert(ClearStaleCancel(read, write));
        if (!i) device.Invoke(command, sizeof(command), reply);
        else device.Invoke(shutdown, sizeof(shutdown), reply);
        assert(Transition(read, write, wait, GoIdle));
    }
    assert(device.readyWrites == 2 && device.idleWrites == 2 &&
           device.cancelClears == 1 && device.invokes == 2 && device.status == IdleStatus);
    device.delay = 250'000'000;
    assert(!Transition(read, write, wait, CmdReady));
    assert(device.invokes == 2);
}

static void TestBoundedDeadlineAndFinalStep() {
    constexpr uint64_t start = 100, duration = ServiceBudgetNs;
    ElapsedDeadline running{start};
    assert(running.ForPhase(start + duration, LocalityBudgetNs) == start + LocalityBudgetNs);
    for (uint64_t elapsed = 1; elapsed <= 600'000'000; elapsed += 100) {
        assert(running.Before(start + elapsed, start + duration));
    }
    assert(running.Before(start + duration - 20'000'000, start + duration));
    assert(running.ForPhase(start + duration, CrbTransitionBudgetNs) == start + duration);
    assert(!running.Before(start + duration, start + duration));

    ElapsedDeadline frozen{start};
    for (uint32_t i = 1; i < FrozenClockPolls; ++i) assert(frozen.Before(start, start + duration));
    assert(!frozen.Before(start, start + duration));
    assert(!frozen.Before(start + 1, start + duration));
    ElapsedDeadline revoked{start};
    assert(!revoked.Before(0, start + duration));
    assert(!revoked.Before(start + 1, start + duration));
    ElapsedDeadline backwards{start};
    assert(!backwards.Before(start - 1, start + duration));

    FinalStep step;
    unsigned diagnosticCommands = 0;
    const auto diagnostic = [&] { if (!step.Sealed()) ++diagnosticCommands; };
    diagnostic();
    assert(step.Seal());       // Seals even if the final command itself has to fail open.
    diagnostic();
    assert(!step.Seal());
    assert(diagnosticCommands == 1);
}

int main() {
    TestCrbFirmwareLocality();
    TestFifoFirmwareLocality();
    TestCrbHandshakes();
    TestBoundedDeadlineAndFinalStep();
    uint8_t shutdown[ShutdownBytes]{};
    MakeShutdown(shutdown);
    constexpr uint8_t expectedShutdown[]{0x80,1, 0,0,0,12, 0,0,1,0x45, 0,0};
    assert(std::memcmp(shutdown, expectedShutdown, sizeof(shutdown)) == 0);
    assert(AllowedCommand(shutdown, sizeof(shutdown)));

    uint8_t command[GetBytes]{};
    MakeGet(command, Property::LockoutCounter);
    constexpr uint8_t expectedGet[]{0x80,1, 0,0,0,22, 0,0,1,0x7a, 0,0,0,6, 0,0,2,0x0e, 0,0,0,1};
    assert(std::memcmp(command, expectedGet, sizeof(command)) == 0);
    for (uint32_t code = 0; code <= 0x1fff; ++code) {
        PutBe(shutdown + 6, 4, code);
        PutBe(command + 6, 4, code);
        assert(AllowedCommand(shutdown, sizeof(shutdown)) == (code == Shutdown));
        assert(AllowedCommand(command, sizeof(command)) == (code == GetCapability));
    }
    // Exercise high code bits and authorization, size, property, count and shutdown type.
    MakeShutdown(shutdown);
    MakeGet(command, Property::LockoutCounter);
    shutdown[6] = command[6] = 0x80;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    assert(!AllowedCommand(command, sizeof(command)));
    MakeShutdown(shutdown);
    shutdown[11] = 1;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    MakeShutdown(shutdown);
    shutdown[1] = 2;
    assert(!AllowedCommand(shutdown, sizeof(shutdown)));
    MakeGet(command, Property::LockoutCounter);
    assert(!AllowedCommand(command, sizeof(command) - 1));
    command[1] = 2;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[5] = 21;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[13] = 5;
    assert(!AllowedCommand(command, sizeof(command)));
    MakeGet(command, Property::LockoutCounter);
    command[21] = 2;
    assert(!AllowedCommand(command, sizeof(command)));
    for (uint32_t property = 0; property < 0x300; ++property) {
        MakeGet(command, Property(property));
        const bool expected = property == 0x105 || property == 0x10b || property == 0x10c ||
                              property == 0x200 || property == 0x201 ||
                              (property >= 0x20e && property <= 0x211);
        assert(AllowedCommand(command, sizeof(command)) == expected);
    }

    MakeGet(command, Property::LockoutCounter);
    uint8_t reply[PropertyBytes]{};
    Header(reply, sizeof(reply), 0);
    reply[10] = 1;
    PutBe(reply + 11, 4, CapProperties);
    PutBe(reply + 15, 4, 1);
    PutBe(reply + 19, 4, uint32_t(Property::LockoutCounter));
    PutBe(reply + 23, 4, 31);
    uint32_t rc = 0, value = 0;
    assert(ParseResponse(reply, sizeof(reply), command, rc, value) == TpmResult::Success);
    assert(rc == 0 && value == 31);
    assert(ParseResponse(reply, sizeof(reply) - 1, command, rc, value) == TpmResult::InvalidResponse);
    reply[22] = 0x0f;
    assert(ParseResponse(reply, sizeof(reply), command, rc, value) == TpmResult::InvalidResponse);
    MakeShutdown(shutdown);
    Header(reply, HeaderBytes, 0);
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::Success);
    Header(reply, HeaderBytes, 0x100);
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::DeviceError);
    assert(rc == 0x100);
    reply[1] = 2;
    assert(ParseResponse(reply, HeaderBytes, shutdown, rc, value) == TpmResult::InvalidResponse);

    uint8_t table[52]{};
    Table parsed{};
    table[8] = 3;   // Report the older Dell table layout, including its ACPI Start method.
    table[40] = 0;
    table[41] = 0xf0;
    table[42] = 0xaf;
    table[43] = 0xdb;
    table[48] = 2;
    assert(ParseTpm2Prefix(table, sizeof(table), parsed));
    assert(parsed.method == 2 && parsed.control == 0xdbaff000);
    assert(!FixedLocalityZero(parsed));
    assert(FixedLocalityZero({6, 0}));
    assert(FixedLocalityZero({6, LocalityZeroBase}));
    assert(FixedLocalityZero({7, LocalityZeroBase + CrbControlOffset}));
    for (uint64_t locality = 1; locality <= 4; ++locality) {
        const uint64_t other = LocalityZeroBase + locality * 4096;
        assert(!FixedLocalityZero({6, other}));
        assert(!FixedLocalityZero({7, other + CrbControlOffset}));
    }
    assert(!FixedLocalityZero({7, LocalityZeroBase}));
    assert(!FixedLocalityZero({6, 0xdead0000}));
    assert(!FixedLocalityZero({8, LocalityZeroBase + CrbControlOffset}));
    table[8] = 2;
    assert(!ParseTpm2Prefix(table, sizeof(table), parsed));
    table[8] = 4;
    assert(!ParseTpm2Prefix(table, sizeof(table) - 1, parsed));
}
