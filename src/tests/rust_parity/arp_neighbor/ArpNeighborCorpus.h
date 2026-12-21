#pragma once
// A sequential, deterministic state-machine corpus. All pointer-like context
// values are opaque integer tokens in this host fixture, never dereferenced.
#include <array>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include "GoldenWriter.h"
#include "../common/Sha256.h"

namespace brook::arp_neighbor_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t CorpusSeed = 0x4152504e45494748ULL;
constexpr uint32_t GoldenSteps = 4096;
constexpr uint32_t SmallCapacity = 8, SmallSlots = 6, SmallLimit = 3, SmallFrame = 64;
constexpr uint32_t LargeCapacity = 64, LargeSlots = 16, LargeLimit = 4, LargeFrame = 1514;
constexpr uint8_t Sentinel = 0xa5;

enum class Action : uint8_t { Resolve, Queue, Confirm, Pop, Probe, Flush, Has };
struct Step {
    uint8_t shape;
    Action action;
    uint32_t ip;
    uint64_t now;
    bool create;
    uint32_t length;
    uint32_t capacity;
    uint8_t framePattern;
    uint8_t context;
    bool absent;
    bool omitLength;
    bool omitContext;
};

inline Record Inputs(const Step& step) {
    Record record;
    record.U8(step.shape).U8(static_cast<uint8_t>(step.action)).U32(step.ip).U64(step.now)
        .Bool(step.create).U32(step.length).U32(step.capacity).U8(step.framePattern)
        .U8(step.context).Bool(step.absent).Bool(step.omitLength).Bool(step.omitContext);
    return record;
}

inline void HashBytes(Record& record, const uint8_t* bytes, size_t size) {
    const auto digest = parity::Sha256Hex(bytes, size);
    for (uint8_t byte : digest) record.U8(byte);
}

inline Step RandomStep(SplitMix64& random, uint8_t shape, uint64_t& now, uint64_t index) {
    const uint32_t capacity = shape ? LargeCapacity : SmallCapacity;
    const uint32_t frameMax = shape ? LargeFrame : SmallFrame;
    Step step{};
    step.shape = shape;
    // Bias toward queueing and confirmation; flushes remain rare enough for
    // table saturation, shared-pool displacement and refresh to occur.
    const auto choice = random.NextBelow(32);
    if (choice < 6) step.action = Action::Resolve;
    else if (choice < 15) step.action = Action::Queue;
    else if (choice < 23) step.action = Action::Confirm;
    else if (choice < 27) step.action = Action::Pop;
    else if (choice < 30) step.action = Action::Probe;
    else if (choice == 30 && index % 64 == 0) step.action = Action::Flush;
    else step.action = Action::Has;
    step.ip = static_cast<uint32_t>(random.NextBelow(capacity * 2 + 1));
    now += random.NextBelow(900);
    if (index % 257 == 0) now += 70000;
    // C++ unsigned timestamp arithmetic wraps; test both a backwards clock
    // and a timer that crosses the uint64_t boundary.
    if (index % 1021 == 0) now = UINT64_MAX - 128;
    step.now = now;
    step.create = random.NextBelow(4) != 0;
    step.length = static_cast<uint32_t>(random.NextBelow(frameMax + 2));
    step.capacity = static_cast<uint32_t>(random.NextBelow(frameMax + 1));
    step.framePattern = static_cast<uint8_t>(random.NextU32());
    step.context = static_cast<uint8_t>(random.NextBelow(8));
    step.absent = random.NextBelow(16) == 0;
    step.omitLength = random.NextBelow(4) == 0;
    step.omitContext = random.NextBelow(4) == 0;
    return step;
}

// Address and payload data are generated from a reproducible input pattern;
// the frame has guard space even for the invalid length cases.
template<class Table, class Snapshot>
Record RunStep(Table& table, const Step& step, Snapshot snapshot) {
    Record record = Inputs(step);
    uint8_t mac[6];
    for (unsigned i = 0; i < sizeof mac; ++i) mac[i] = uint8_t(step.framePattern + i);
    std::array<uint8_t, LargeFrame + 2> frame;
    for (unsigned i = 0; i < frame.size(); ++i) frame[i] = uint8_t(step.framePattern + i * 7);
    auto context = reinterpret_cast<void*>(static_cast<uintptr_t>(step.context));
    auto encodeLookup = [&](const typename Table::Lookup& result) {
        record.U8(static_cast<uint8_t>(result.result)).Bool(result.sendRequest);
        for (uint8_t byte : result.mac) record.U8(byte);
    };
    switch (step.action) {
        case Action::Resolve: encodeLookup(table.Resolve(step.ip, step.now, step.create)); break;
        case Action::Queue:
            encodeLookup(table.ResolveOrQueue(step.ip, step.now, step.absent ? nullptr : frame.data(), step.length, context));
            break;
        case Action::Confirm: record.Bool(table.Confirm(step.ip, mac, step.now, step.create)); break;
        case Action::Pop: {
            std::array<uint8_t, LargeFrame + 2> output;
            output.fill(Sentinel);
            uint32_t length = UINT32_MAX;
            void* returned = reinterpret_cast<void*>(uintptr_t(255));
            const bool result = table.PopReady(step.absent ? nullptr : output.data() + 1,
                step.capacity, step.omitLength ? nullptr : &length, step.omitContext ? nullptr : &returned);
            record.Bool(result).U32(length).U64(reinterpret_cast<uintptr_t>(returned));
            HashBytes(record, output.data(), output.size());
            break;
        }
        case Action::Probe: {
            uint32_t ip = UINT32_MAX;
            record.Bool(table.NextProbe(step.now, step.omitLength ? nullptr : &ip)).U32(ip);
            break;
        }
        case Action::Flush: table.Flush(); break;
        case Action::Has: {
            typename Table::State state = Table::State::Valid;
            record.Bool(table.Has(step.ip, step.omitLength ? nullptr : &state)).U8(static_cast<uint8_t>(state));
            break;
        }
    }
    const auto& stats = table.Stats();
    record.U32(table.Count()).U32(table.QueuedFrames())
        .U64(stats.requests).U64(stats.refreshProbes).U64(stats.resolved).U64(stats.created)
        .U64(stats.updated).U64(stats.macChanges).U64(stats.failures).U64(stats.refreshFailures)
        .U64(stats.evictions).U64(stats.queued).U64(stats.queueDrops).U64(stats.failDrops).U64(stats.released);
    // Verify the public ForEach transcript (including order) independently of
    // the private state snapshot. It also exercises all state query methods.
    table.ForEach([&](const typename Table::EntryView& entry) {
        record.U32(entry.ip).U8(static_cast<uint8_t>(entry.state));
        for (uint8_t byte : entry.mac) record.U8(byte);
        record.U32(entry.probes).U64(entry.confirmedMs).U64(entry.usedMs).U32(entry.queued);
    });
    const auto fullState = snapshot(table);
    HashBytes(record, fullState.data(), fullState.size());
    return record;
}
} // namespace brook::arp_neighbor_corpus
