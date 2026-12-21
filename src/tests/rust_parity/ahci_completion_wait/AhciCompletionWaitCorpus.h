#pragma once
// A scripted command: independent input for each poll, and the exact ordered I/O calls
// (including answers) captured from the original for comparison and golden replay.
#include <cstdlib>
#include <cstdint>
#include <vector>
#include "GoldenWriter.h"
#include "ahci_completion.h"

namespace brook::ahci_wait_corpus {
using golden::Record;
constexpr uint64_t CorpusSeed = 0x6168636977616974ULL;
constexpr uint32_t RandomCases = 2000, ScriptPolls = 8;
constexpr uint32_t Busy = 1, Absent = UINT32_MAX;
struct Poll {
    uint32_t ci = Busy;
    uint64_t ticks = 100, ns = 100;
    AhciWaitMode mode = AhciWaitMode::Sleep;
};
struct Case {
    uint64_t timeout = 20, spin = 16, maximum = ScriptPolls;
    uint64_t startTick = 100, startNs = 100;
    std::vector<Poll> polls = std::vector<Poll>(ScriptPolls);
};
enum class Call : uint8_t { Ticks, Nanoseconds, CommandIssue, Mode, Pause, Sleep, Yield };
struct ScriptedIo {
    const Case& input;
    Record transcript;
    size_t index = 0;
    uint32_t calls = 0;
    bool firstTick = true, firstNs = true;

    uint64_t record(Call call, uint64_t value = 0) {
        // A stalled facade must fail the test instead of hanging it.
        if (++calls > 2 + 6 * ScriptPolls) std::abort();
        transcript.U8(uint8_t(call)).U64(value);
        return value;
    }
    const Poll& current() const {
        if (!index || index > input.polls.size()) std::abort();
        return input.polls[index - 1];
    }
    uint64_t ticks() {
        const uint64_t value = firstTick ? input.startTick : current().ticks;
        firstTick = false;
        return record(Call::Ticks, value);
    }
    uint64_t nowNs() {
        const uint64_t value = firstNs ? input.startNs : current().ns;
        firstNs = false;
        return record(Call::Nanoseconds, value);
    }
    uint32_t ci() { ++index; return uint32_t(record(Call::CommandIssue, current().ci)); }
    AhciWaitMode mode() { return AhciWaitMode(record(Call::Mode, uint8_t(current().mode))); }
    void pause() { record(Call::Pause); }
    void sleep() { record(Call::Sleep); }
    void yield() { record(Call::Yield); }
};

inline Record EncodeInputs(const Case& c) {
    Record record;
    record.U64(c.timeout).U64(c.spin).U64(c.maximum).U64(c.startTick).U64(c.startNs).U32(uint32_t(c.polls.size()));
    for (const Poll& p : c.polls) record.U32(p.ci).U64(p.ticks).U64(p.ns).U8(uint8_t(p.mode));
    return record;
}

template<class Wait> Record Run(const Case& c, Wait wait) {
    ScriptedIo io{c, {}};
    AhciWaitTrace trace{UINT32_MAX, UINT32_MAX, UINT32_MAX, true};
    const AhciWaitResult result = wait(io, c, trace);
    Record record = EncodeInputs(c);
    record.U8(uint8_t(result)).U32(trace.spins).U32(trace.sleeps).U32(trace.yields).Bool(trace.spunOut).U32(io.calls);
    for (uint8_t byte : io.transcript.Bytes()) record.U8(byte);
    return record;
}
inline Record RunCpp(const Case& c) {
    return Run(c, [](auto& io, const Case& input, auto& trace) {
        return AhciWaitCommand(io, input.timeout, input.spin, input.maximum, trace);
    });
}

template<class Visit> void Edges(Visit visit) {
    Case c;
    c.maximum = 0; visit(c);
    c.maximum = UINT64_MAX; c.polls[0].ci = 2; visit(c);
    c.polls[0].ci = Absent; visit(c);
    c = Case{}; c.maximum = 1; visit(c);
    c.timeout = 0; visit(c);
    c = Case{}; c.polls[1].ticks = c.startTick + c.timeout; visit(c);
    c.polls[1].ticks--; visit(c);
    // Backward tick clock must not expire; an exact nanosecond deadline ends spinning.
    c = Case{}; c.startTick = UINT64_MAX - 1; c.polls[0].ticks = 0;
    c.polls[0].ns = c.startNs + c.spin; c.polls[1].ci = 0; visit(c);
    c.polls[0].ns = c.startNs - 1; visit(c);
    // Clockless budget is based on the initial clock, and reads stay lazy even if a clock appears.
    c = Case{}; c.startNs = 0;
    for (uint64_t spin : std::vector<uint64_t>{0, 15, 16, 31, 32, UINT64_MAX}) {
        c.spin = spin; visit(c);
    }
    // Every wait mode, including mode changes after the one-way spin transition.
    c = Case{}; c.spin = 0;
    for (AhciWaitMode mode : {AhciWaitMode::Sleep, AhciWaitMode::Yield, AhciWaitMode::Spin}) {
        for (Poll& p : c.polls) p.mode = mode;
        c.polls.back().ci = 0; visit(c);
    }
    for (size_t i = 0; i < c.polls.size(); ++i) c.polls[i].mode = AhciWaitMode(i % 3);
    visit(c);
    // Clock arithmetic near the full width, and a stalled clock at the limit.
    c = Case{}; c.startTick = 0; c.timeout = UINT64_MAX;
    c.startNs = UINT64_MAX; c.spin = UINT64_MAX;
    c.polls[0].ticks = UINT64_MAX - 1; c.polls[0].ns = UINT64_MAX;
    c.polls[1].ticks = UINT64_MAX; c.polls[1].ns = 0;
    visit(c);
}
inline Case RandomCase(golden::SplitMix64& random) {
    Case c;
    c.timeout = random.NextBelow(20);
    c.spin = random.NextBelow(65);
    c.maximum = random.NextBelow(ScriptPolls + 1);
    c.startTick = random.Next();
    c.startNs = random.NextBelow(4) == 0 ? 0 : random.Next();
    for (Poll& p : c.polls) {
        p.ci = random.NextBelow(6) == 0 ? uint32_t(random.Next()) : Busy;
        if (random.NextBelow(16) == 0) p.ci = Absent;
        p.ticks = c.startTick + random.NextBelow(24) - 4;
        p.ns = c.startNs + random.NextBelow(80) - 8;
        p.mode = AhciWaitMode(random.NextBelow(3));
    }
    return c;
}
} // namespace brook::ahci_wait_corpus
