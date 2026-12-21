// The original and the port run sequential operations against independent
// tables. Every operation compares results, visible views/statistics, output
// buffer guards, and a digest of every internal state field and frame byte.
#include "OriginalSnapshot.h"
#include "Parity.h"
#include "rust_facade/ArpNeighbor.h"
#include <type_traits>

using namespace brook;
using namespace brook::arp_neighbor_corpus;
using brook::parity::Bytes;
using brook::parity::RecordReader;

namespace {
using SmallCpp = ArpNeighborTable<SmallCapacity, SmallSlots, SmallLimit, SmallFrame>;
using LargeCpp = ArpNeighborTable<LargeCapacity, LargeSlots, LargeLimit, LargeFrame>;
using SmallRust = rust_facade::ArpNeighborTable<SmallCapacity, SmallSlots, SmallLimit, SmallFrame>;
using LargeRust = rust_facade::ArpNeighborTable<LargeCapacity, LargeSlots, LargeLimit, LargeFrame>;
static_assert(!std::is_copy_constructible_v<LargeRust> && !std::is_move_constructible_v<LargeRust>);
static_assert(!std::is_copy_assignable_v<LargeRust> && !std::is_move_assignable_v<LargeRust>);
static_assert(alignof(LargeRust) >= BrookRustArpStateAlignment);
#if defined(__clang__)
[[clang::require_constant_initialization]]
#endif
static LargeRust ConstantInitialized;

constexpr size_t SnapshotCounters = 12, SnapshotEntry = 47, SnapshotSlot = 25;
template<class Table, unsigned Slots, unsigned Frame>
std::vector<uint8_t> RustSnapshot(const Table& table) {
    std::vector<uint8_t> state(SnapshotCounters + Table::kCapacity * SnapshotEntry + Slots * (SnapshotSlot + Frame));
    if (!table.SnapshotForTests(state.data(), state.size())) parity::Fail("Rust state snapshot refused");
    return state;
}

struct Tables {
    SmallCpp smallCpp{ArpNeighborTiming{0, 0, 0}};
    LargeCpp largeCpp{ArpNeighborTiming{37, 2, 1300}};
    SmallRust smallRust{ArpNeighborTiming{0, 0, 0}};
    LargeRust largeRust{ArpNeighborTiming{37, 2, 1300}};

    Record Cpp(const Step& step) {
        if (step.shape) return RunStep(largeCpp, step, OriginalSnapshot<LargeCpp>);
        return RunStep(smallCpp, step, OriginalSnapshot<SmallCpp>);
    }
    Record Rust(const Step& step) {
        if (step.shape) return RunStep(largeRust, step, RustSnapshot<LargeRust, LargeSlots, LargeFrame>);
        return RunStep(smallRust, step, RustSnapshot<SmallRust, SmallSlots, SmallFrame>);
    }
};

void CompareStream(parity::ParityRun& run, uint64_t seed, uint64_t count) {
    Tables tables;
    SplitMix64 random(seed);
    uint64_t now[2]{};
    for (uint64_t i = 0; i < count; ++i) {
        const auto shape = uint8_t(i % 2);
        const Step step = RandomStep(random, shape, now[shape], i / 2);
        CHECK_PARITY(run, Inputs(step), tables.Cpp(step), tables.Rust(step));
    }
}

void Compare(parity::ParityRun& run) {
    // Const access before mutation is part of the constant-initialized state
    // contract. A stats reference remains live across every mutation.
    const auto& constant = ConstantInitialized;
    if (constant.Count() != 0 || constant.QueuedFrames() != 0 || constant.Has(1))
        parity::Fail("empty constexpr state differs");
    SmallRust table;
    const auto& stats = table.Stats();
    if (stats.requests != 0) parity::Fail("empty stats differs");
    (void)table.Resolve(1, 0, true);
    if (stats.requests != 1 || &stats != &table.Stats()) parity::Fail("retained stats reference lost mutation");
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 1};
    if (!table.Confirm(1, mac, 1, false) || stats.resolved != 1) parity::Fail("retained stats reference lost confirm");
    CompareStream(run, CorpusSeed, GoldenSteps);
    CompareStream(run, 0x4152505354524553ULL, parity::CaseCount());
}

Step Decode(const Bytes& golden) {
    RecordReader reader(golden);
    Step step{};
    step.shape = reader.U8();
    step.action = static_cast<Action>(reader.U8());
    step.ip = reader.U32();
    step.now = reader.U64();
    step.create = reader.Bool();
    step.length = reader.U32();
    step.capacity = reader.U32();
    step.framePattern = reader.U8();
    step.context = reader.U8();
    step.absent = reader.Bool();
    step.omitLength = reader.Bool();
    step.omitContext = reader.Bool();
    return step;
}

Record Replay(const Bytes& golden) {
    // Golden records are ordered operations; replay keeps a separate table for
    // each of the two shapes for the duration of this one process.
    static Tables tables;
    return tables.Rust(Decode(golden));
}
} // namespace

int main(int argc, char** argv) {
    return parity::Main(argc, argv, {"arp_neighbor", Compare, Replay});
}
