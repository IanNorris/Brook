#include <cassert>
#include <cstring>
#include <initializer_list>
#include "tpm_wire.h"
#include "tpm_crb.h"
#include "tpm_deadline.h"
#include "tpm_fifo.h"
#include "tpm_shutdown_log.h"

using namespace brook;
using namespace brook::tpm;

static void TestShutdownLog() {
    struct Io {
        uint8_t media[2][TpmShutdownLogBytes]{};
        unsigned calls = 0, fail = 0;
        bool Write(unsigned slot, const uint8_t (&bytes)[TpmShutdownLogBytes]) {
            assert(++calls == 1);
            memcpy(media[slot], bytes, fail == 1 ? sizeof(bytes) / 2 : sizeof(bytes));
            return fail != 1;
        }
        bool Flush() { assert(++calls == 2); return fail != 2; }
        bool Read(unsigned slot, uint8_t (&bytes)[TpmShutdownLogBytes]) {
            assert(++calls == 3);
            memcpy(bytes, media[slot], sizeof(bytes));
            if (fail == 4) bytes[92] ^= 1;
            return fail != 3;
        }
    };
    constexpr char boot1[] = "123456789abcdef0123456789abcdef0";
    constexpr char boot2[] = "223456789abcdef0123456789abcdef0";
    constexpr char boot3[] = "323456789abcdef0123456789abcdef0";
    constexpr char unknown[33]{};
    TpmShutdownLog record{};
    memcpy(record.bootId, boot1, sizeof(boot1));
    record.timestamp = 1796358300;
    record.transport = TpmTransport::Crb;
    record.attempt = {TpmResult::Success, 0, {31, true}, {true, 0x83, 1, 2, 0, 0}};
    Io seed;
    TpmShutdownLog slots[2]{};
    assert(TpmShutdownLogNewest(slots) == -1);
    assert(TpmShutdownLogCommit(seed, record, slots) == 0 && seed.calls == 3);
    slots[0] = TpmShutdownLogDecode(seed.media[0], sizeof(seed.media[0]));
    assert(slots[0].sequence == 1 && slots[0].timestamp == record.timestamp);
    assert(slots[0].attempt.finalCrb.valid && slots[0].attempt.finalCrb.localState == 0x83);
    assert(slots[0].attempt.previousLockoutCounter.valid && slots[0].attempt.previousLockoutCounter.value == 31);
    assert(TpmShutdownLogAssociate(slots[0], boot2, boot1) == TpmShutdownAssociation::PreviousBoot);
    assert(TpmShutdownLogAssociate(slots[0], boot2, unknown) == TpmShutdownAssociation::Unknown);
    assert(TpmShutdownLogAssociate(slots[0], boot2, boot3) == TpmShutdownAssociation::Reject);
    assert(TpmShutdownLogAssociate(slots[0], boot1, unknown) == TpmShutdownAssociation::Reject);
    assert(!TpmShutdownLogDecode(seed.media[0], sizeof(seed.media[0])-1).sequence);
    uint8_t future[TpmShutdownLogBytes];
    memcpy(future, seed.media[0], sizeof(future));
    PanicJournalPut32(future + 8, 2);
    PanicJournalPut32(future + 96, PanicJournalCrc(future, 96));
    assert(!TpmShutdownLogDecode(future, sizeof(future)).sequence);
    memcpy(record.bootId, boot2, sizeof(boot2));
    record.attempt = {TpmResult::Timeout, 0, {}, {true, 0x82, 1, 0, 1, 0}};
    for (unsigned fail : {1u, 2u, 3u, 4u}) {
        Io failed = seed;
        failed.calls = 0;
        failed.fail = fail;
        assert(TpmShutdownLogCommit(failed, record, slots) == -5);
        assert(failed.calls == (fail < 3 ? fail : 3));
        assert(!memcmp(seed.media[0], failed.media[0], sizeof(seed.media[0])));
        if (fail == 1) assert(!TpmShutdownLogDecode(failed.media[1], sizeof(failed.media[1])).sequence);
    }
    seed.calls = 0;
    assert(!TpmShutdownLogCommit(seed, record, slots));
    slots[1] = TpmShutdownLogDecode(seed.media[1], sizeof(seed.media[1]));
    assert(TpmShutdownLogNewest(slots) == 1 && slots[1].sequence == 2);
    assert(slots[1].attempt.result == TpmResult::Timeout && slots[1].attempt.finalCrb.start == 1);
    slots[0].sequence = 2;
    assert(TpmShutdownLogNewest(slots) == -1 && TpmShutdownLogCommit(seed, record, slots) == -22);
}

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
    regs[Status / 4] = 0; // Inherited Ready/Reception or Completion.
    assert(claim() == TpmResult::Success && requested && writes == 2);
    regs[LocalStatus / 4] = Granted | 4; // Unknown status is not a clean grant.
    assert(claim() == TpmResult::Busy && !requested && writes == 2);
    regs[LocalStatus / 4] = Granted;
    regs[Status / 4] = IdleStatus;
    canWrite = false;
    assert(claim() == TpmResult::Timeout && !requested && writes == 2);
    canWrite = true;
    acknowledge = false;
    assert(claim() == TpmResult::Timeout && requested && writes == 3);
    regs[LocalState / 4] = InvalidRead;
    assert(claim() == TpmResult::InterfaceError && !requested && writes == 3);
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
        uint32_t request = 0, status = IdleStatus, cancel = 1, start = 0;
        uint32_t localState = LocalValid | LocalAssigned, localStatus = Granted;
        uint32_t readyWrites = 0, idleWrites = 0, cancelClears = 0, invokes = 0;
        uint64_t now = 1, due = 0, delay = 120'000'000;
        uint32_t Read(uint32_t offset) const {
            if (offset == Request) return request;
            if (offset == Status) return status;
            if (offset == Start) return start;
            if (offset == LocalState) return localState;
            if (offset == LocalStatus) return localStatus;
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
    auto transition = [&](uint32_t request) { return Transition(read, write, wait, request); };
    for (uint32_t i = 0; i < 2; ++i) {
        // First firmware left Idle, then simulate an inherited Ready state.
        if (i) device.status = 0;
        assert(PrepareCommand(read, transition) == TpmResult::Success);
        assert(ClearStaleCancel(read, write));
        if (!i) device.Invoke(command, sizeof(command), reply);
        else device.Invoke(shutdown, sizeof(shutdown), reply);
        assert(Transition(read, write, wait, GoIdle));
    }
    assert(device.readyWrites == 2 && device.idleWrites == 3 &&
           device.cancelClears == 1 && device.invokes == 2 && device.status == IdleStatus);
    device.status = 0;
    device.start = 1;
    assert(PrepareCommand(read, transition) == TpmResult::Busy);
    device.start = 0;
    device.request = CmdReady;
    assert(PrepareCommand(read, transition) == TpmResult::Busy);
    device.request = 0;
    device.localState |= 4;
    assert(PrepareCommand(read, transition) == TpmResult::Busy);
    device.localState &= ~4u;
    device.status = Fatal;
    assert(PrepareCommand(read, transition) == TpmResult::Busy);
    assert(device.idleWrites == 3 && device.readyWrites == 2);
    device.status = 0;
    device.delay = 250'000'000;
    assert(PrepareCommand(read, transition) == TpmResult::Timeout);
    assert(device.idleWrites == 4 && device.readyWrites == 2 && device.invokes == 2);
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

// Intel PTT clears tpmRegValidSts briefly while it processes the previous
// transaction's relinquish. The claim must wait for it, never fail outright.
static void TestRegisterValidSettling() {
    {
        using namespace brook::tpm::crb;
        uint32_t regs[0x50 / 4]{};
        unsigned invalidReads = 3, writes = 0;
        bool requested = false;
        const auto read = [&](uint32_t offset) {
            if (offset == LocalState && invalidReads) { --invalidReads; return uint32_t{0x01}; }
            return regs[offset / 4];
        };
        const auto bounded = [](auto predicate) {
            for (unsigned i = 0; i < 16; ++i) if (predicate()) return true;
            return false;
        };
        regs[LocalState / 4] = 0x81; // Relinquished: valid, established, unassigned.
        const auto claim = [&] {
            return ClaimLocalityZero(read, [&](uint32_t offset, uint32_t value) {
                    assert(offset == LocalControl && value == RequestAccess);
                    ++writes;
                    regs[LocalState / 4] = 0x83;
                    regs[LocalStatus / 4] = Granted;
                }, [] { return true; }, bounded, requested);
        };
        assert(claim() == TpmResult::Success && requested && writes == 1 && !invalidReads);
        regs[LocalState / 4] = 0x81;
        invalidReads = 100; // Never settles: a bounded Timeout before any request.
        assert(claim() == TpmResult::Timeout && !requested && writes == 1);
    }
    {
        using namespace brook::tpm::fifo;
        uint8_t access = 0x81;
        unsigned invalidReads = 2, writes = 0;
        bool requested = false;
        const auto claim = [&] {
            return ClaimLocalityZero([&](uint32_t) -> uint8_t {
                    if (invalidReads) { --invalidReads; return 0x01; }
                    return access;
                }, [](uint32_t) { return Tpm20StatusFamily | Ready; },
                [&](uint32_t offset, uint8_t value) {
                    assert(offset == Access && value == Use);
                    ++writes;
                    access = AccessValid | Active;
                }, [] { return true; }, [](auto predicate) {
                    for (unsigned i = 0; i < 16; ++i) if (predicate()) return true;
                    return false;
                }, requested);
        };
        assert(claim() == TpmResult::Success && requested && writes == 1);
        access = 0x81;
        invalidReads = 100;
        assert(claim() == TpmResult::Timeout && !requested && writes == 1);
    }
}

// Model of Intel PTT CRB (RTX): firmware leaves locality 0 assigned and the
// TPM in Ready; every Brook transaction ends in Idle and relinquishes; once
// the PTT has dropped to low-power Idle its buffer address/size registers
// read as zero until cmdReady. tpmRegValidSts drops briefly after relinquish.
// Runs the boot-time sample, then the late on-demand query and the
// shutdown-path Shutdown(CLEAR) after the device has idled.
namespace ptt_model {
using namespace brook::tpm::crb;
struct Ptt {
        uint32_t localState = 0x83, localStatus = Granted, status = 0, request = 0, start = 0, cancel = 0;
        bool lowPower = false;
        unsigned invalidAfterRelinquish = 0, invokes = 0, shutdowns = 0;
        uint8_t buffer[0xf80]{};
        bool BuffersVisible() const { return !(lowPower && status == IdleStatus); }
        uint32_t Read32(uint32_t offset) {
            if (offset == LocalState) {
                if (invalidAfterRelinquish) { --invalidAfterRelinquish; return localState & ~LocalValid; }
                return localState;
            }
            if (offset == LocalStatus) return localStatus;
            if (offset == Status) return status;
            if (offset == Request) return request;
            if (offset == Start) return start;
            if (offset == Cancel) return cancel;
            if (offset == CommandSize || offset == ResponseSizeRegister) return BuffersVisible() ? 0xf80 : 0;
            if (offset == CommandAddress || offset == ResponseAddress) return BuffersVisible() ? 0xfed40080 : 0;
            if (offset == CommandAddress + 4 || offset == ResponseAddress + 4) return 0;
            assert(false);
            return 0;
        }
        void Write32(uint32_t offset, uint32_t value) {
            if (offset == LocalControl) {
                if (value == RequestAccess) { localState = 0x83; localStatus = Granted; }
                else { assert(value == Relinquish); localState = 0x81; localStatus = 0; invalidAfterRelinquish = 2; }
                return;
            }
            if (offset == Request) {
                assert((localState & LocalAssigned) && !request);
                if (value == CmdReady) { assert(status == IdleStatus); status = 0; lowPower = false; }
                else { assert(value == GoIdle); status = IdleStatus; }
                return;
            }
            if (offset == Cancel) { cancel = value; return; }
            assert(offset == Start && value == Invoke && status == 0 && (localState & LocalAssigned));
            ++invokes;
            const uint32_t code = GetBe(buffer + 6, 4);
            if (code == Shutdown) {
                ++shutdowns;
                Header(buffer, HeaderBytes, 0);
                PutBe(buffer, 2, NoSessions);
            } else {
                assert(code == GetCapability);
                const uint32_t property = GetBe(buffer + 14, 4);
                Header(buffer, PropertyBytes, 0);
                PutBe(buffer + 6, 4, 0);
                buffer[10] = 0;
                PutBe(buffer + 11, 4, CapProperties);
                PutBe(buffer + 15, 4, 1);
                PutBe(buffer + 19, 4, property);
                PutBe(buffer + 23, 4, property == uint32_t(Property::LockoutCounter) ? 1 : 7);
            }
        }
        uint8_t Read8(uint32_t offset) { assert(offset >= 0x80 && BuffersVisible()); return buffer[offset - 0x80]; }
        void Write8(uint32_t offset, uint8_t value) { assert(offset >= 0x80 && BuffersVisible()); buffer[offset - 0x80] = value; }
    };
struct PttIo {
        Ptt& device;
        bool uncertain = false;
        uint32_t Read32(uint32_t o) { return device.Read32(o); }
        void Write32(uint32_t o, uint32_t v) { device.Write32(o, v); }
        uint8_t Read8(uint32_t o) { return device.Read8(o); }
        void Write8(uint32_t o, uint8_t v) { device.Write8(o, v); }
        bool Before() { return true; }
        bool BeforeAcquire() { return true; }
        bool BeforePhase() { return true; }
        template<class P> bool Poll(P p) { for (unsigned i = 0; i < 16; ++i) if (p()) return true; return false; }
        template<class P> bool Wait(P p) { return Poll(p); }
        template<class P> bool WaitAcquire(P p) { return Poll(p); }
        template<class P> bool WaitPhase(P p) { return Poll(p); }
    };
} // namespace ptt_model

static void TestPttLateQueryAndShutdown() {
    using namespace brook::tpm::crb;
    using namespace ptt_model;
    Ptt ptt;
    PttIo io{ptt};
    auto query = [&](Property property, uint32_t& value) {
        uint8_t command[GetBytes]{}, response[PropertyBytes]{};
        MakeGet(command, property);
        uint32_t bytes = 0, rc = 0;
        const char* phase = nullptr;
        TpmResult result = Transact(io, command, sizeof(command), response, sizeof(response), bytes, phase);
        if (result == TpmResult::Success) result = ParseResponse(response, bytes, command, rc, value);
        return result;
    };
    // Boot sample: nine back-to-back GetCapability queries.
    for (unsigned i = 0; i < 9; ++i) {
        uint32_t value = 0;
        assert(query(i == 5 ? Property::LockoutCounter : Property::Manufacturer, value) == TpmResult::Success);
        assert(ptt.status == IdleStatus && !(ptt.localState & LocalAssigned));
    }
    // Minutes later the PTT is in low-power Idle: the buffer registers read zero.
    ptt.lowPower = true;
    uint32_t offset = 0;
    assert(!BufferWindow([&](uint32_t o) { return ptt.Read32(o); }, CommandSize, CommandAddress, GetBytes, offset));
    uint32_t counter = 0;
    assert(query(Property::LockoutCounter, counter) == TpmResult::Success && counter == 1);
    ptt.lowPower = true;
    // Shutdown path after boot.
    uint8_t shutdown[ShutdownBytes]{}, response[PropertyBytes]{};
    MakeShutdown(shutdown);
    uint32_t bytes = 0, rc = 0, unused = 0;
    const char* phase = nullptr;
    assert(Transact(io, shutdown, sizeof(shutdown), response, sizeof(response), bytes, phase) == TpmResult::Success);
    assert(ParseResponse(response, bytes, shutdown, rc, unused) == TpmResult::Success && rc == 0);
    assert(ptt.shutdowns == 1 && ptt.invokes == 11 && !io.uncertain && ptt.status == IdleStatus);
}

int main() {
    TestShutdownLog();
    TestCrbFirmwareLocality();
    TestFifoFirmwareLocality();
    TestRegisterValidSettling();
    TestPttLateQueryAndShutdown();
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
