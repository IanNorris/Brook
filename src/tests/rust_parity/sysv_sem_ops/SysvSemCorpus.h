#pragma once
// Golden and parity share these case descriptions. Every preview records both caller scratch
// arrays (including partial results on refusal), the result, and intact original arrays.
#include <cstdint>
#include <vector>
#include <utility>
#include "GoldenWriter.h"
#include "sysv_sem_ops.h"

namespace brook::sem_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x73656d7072657631ULL;
constexpr uint64_t LiveSeed = 0x73656d7072657632ULL;
constexpr uint32_t RandomGoldenCases = 4096;
constexpr uint32_t MaximumCount = 250;
constexpr uint32_t SmallCount = 16;
constexpr uint16_t ValueSentinel = 0x5a5a;
constexpr int32_t UndoSentinel = 0x5a5a5a5a;
constexpr uint64_t Infinite = UINT64_MAX;
constexpr uint64_t Millisecond = 1000000;

enum class Kind : uint8_t { Wake, Preview };
enum class Shape : uint8_t { Normal, NoUndo, NoValues, EmptyValues, NoOps, EmptyOps, NoProposed, NoProposedUndo, AliasValues, AliasUndo };
struct Preview {
    Shape shape = Shape::Normal;
    std::vector<uint16_t> values;
    std::vector<int32_t> undo;
    std::vector<SysvSemOp> ops;
};
struct Spec {
    Kind kind = Kind::Preview;
    uint64_t deadline = 0, now = 0, tick = 0;
    Preview preview;
};
inline Record Inputs(const Spec& s) {
    Record r;
    r.U8(uint8_t(s.kind));
    if (s.kind == Kind::Wake) return r.U64(s.deadline).U64(s.now).U64(s.tick);
    const auto& p = s.preview;
    r.U8(uint8_t(p.shape)).U32(uint32_t(p.values.size())).U32(uint32_t(p.ops.size()));
    for (uint16_t value : p.values) r.U32(value);
    for (int32_t adjustment : p.undo) r.I64(adjustment);
    for (const auto& op : p.ops) r.U32(op.number).I64(op.delta).U32(op.flags);
    return r;
}
struct CppImpl {
    static uint64_t Wake(uint64_t deadline, uint64_t now, uint64_t tick) { return SysvSemWakeTick(deadline, now, tick); }
    static SysvSemOpResult Preview(const uint16_t* values, unsigned count, const int32_t* undo,
        const SysvSemOp* ops, unsigned operations, uint16_t* proposed, int32_t* proposedUndo) {
        return SysvSemPreview(values, count, undo, ops, operations, proposed, proposedUndo);
    }
};

template<class Impl>
Record Run(const Spec& s) {
    Record r = Inputs(s);
    if (s.kind == Kind::Wake) return r.U64(Impl::Wake(s.deadline, s.now, s.tick));
    const auto& p = s.preview;
    auto values = p.values;
    auto undo = p.undo;
    const unsigned count = unsigned(values.size());
    const unsigned operations = unsigned(p.ops.size());
    std::vector<uint16_t> proposed(count, ValueSentinel);
    std::vector<int32_t> proposedUndo(count, UndoSentinel);
    const auto result = Impl::Preview(p.shape == Shape::NoValues ? nullptr : values.data(),
        p.shape == Shape::EmptyValues ? 0 : count,
        p.shape == Shape::NoUndo ? nullptr : undo.data(),
        p.shape == Shape::NoOps ? nullptr : p.ops.data(), p.shape == Shape::EmptyOps ? 0 : operations,
        p.shape == Shape::NoProposed ? nullptr : p.shape == Shape::AliasValues ? values.data() : proposed.data(),
        p.shape == Shape::NoProposedUndo ? nullptr : p.shape == Shape::AliasUndo ? undo.data() : proposedUndo.data());
    r.U8(uint8_t(result.state)).I64(result.error).U32(result.waitSemaphore).Bool(result.waitZero);
    for (uint16_t value : proposed) r.U32(value);
    for (int32_t adjustment : proposedUndo) r.I64(adjustment);
    r.Bool(values == p.values).Bool(undo == p.undo);
    return r;
}

inline Spec Transaction(std::vector<uint16_t> values, std::vector<int32_t> undo,
                        std::vector<SysvSemOp> ops, Shape shape = Shape::Normal) {
    Spec s;
    s.preview = {shape, std::move(values), std::move(undo), std::move(ops)};
    return s;
}

inline Spec RandomTransaction(SplitMix64& rng, uint64_t index) {
    // The larger draws cover every count up to 250; shorter transactions keep deep runs practical.
    const uint32_t limit = index % 9 == 0 ? MaximumCount : SmallCount;
    const uint32_t count = 1 + uint32_t(rng.NextBelow(limit));
    const uint32_t operations = 1 + uint32_t(rng.NextBelow(limit));
    Preview p;
    p.values.resize(count);
    p.undo.resize(count);
    const uint32_t mode = uint32_t(index % 8);
    p.shape = mode == 0 ? Shape::NoUndo : Shape::Normal;
    for (uint16_t& v : p.values) v = uint16_t(mode == 2 ? SysvSemMaxValue - rng.NextBelow(4) : rng.NextBelow(16));
    for (int32_t& u : p.undo) {
        const int32_t magnitude = mode == 3 ? SysvSemMaxAdjustment - int32_t(rng.NextBelow(3)) : int32_t(rng.NextBelow(8));
        u = rng.NextBelow(2) ? magnitude : -magnitude;
    }
    for (uint32_t i = 0; i < operations; ++i) {
        const uint16_t number = uint16_t(rng.NextBelow(count));
        const int16_t delta = mode == 1 ? int16_t(1 + rng.NextBelow(4)) : int16_t(int32_t(rng.NextBelow(9)) - 4);
        uint16_t flags = rng.NextBelow(2) ? SysvSemUndo : 0;
        if (rng.NextBelow(2)) flags |= SysvSemNowait;
        p.ops.push_back({number, delta, flags});
    }
    if (mode == 4) p.ops.back().number = uint16_t(count); // complete index pass must precede operations
    if (mode == 5) p.values[rng.NextBelow(count)] = uint16_t(SysvSemMaxValue + 1u);
    Spec s;
    s.preview = std::move(p);
    return s;
}

template<class Visit>
void ForEachGolden(Visit visit) {
    constexpr uint64_t clocks[] = {0, 1, Millisecond - 1, Millisecond, Millisecond + 1,
                                    5 * Millisecond, Infinite - 3, Infinite - 1, Infinite};
    for (uint64_t deadline : clocks) for (uint64_t now : clocks) for (uint64_t tick : clocks) {
        Spec s; s.kind = Kind::Wake; s.deadline = deadline; s.now = now; s.tick = tick; visit(s);
    }
    const std::vector<uint16_t> values{2, 0, 1};
    const std::vector<int32_t> undo{0, 0, 0};
    for (Shape shape : {Shape::Normal, Shape::NoUndo, Shape::NoValues, Shape::EmptyValues,
                        Shape::NoOps, Shape::EmptyOps, Shape::NoProposed, Shape::NoProposedUndo,
                        Shape::AliasValues, Shape::AliasUndo})
        visit(Transaction(values, undo, {{0,-2,0},{0,0,0},{1,1,SysvSemUndo}}, shape));
    visit(Transaction(values, undo, {{0,-1,0},{1,-1,0}}));
    visit(Transaction(values, undo, {{0,0,SysvSemNowait},{3,1,0}}));
    visit(Transaction(values, undo, {{2,32767,0}}));
    visit(Transaction(values, {32767,0,0}, {{0,-1,SysvSemUndo}}));
    visit(Transaction(values, {-32767,0,0}, {{0,1,SysvSemUndo}}));
    visit(Transaction(values, undo, {{0,-32768,0}}));
    visit(Transaction({0,32768,1}, undo, {{0,1,0}}));
    visit(Transaction(values, undo, {{0,0,0}}));
    visit(Transaction(values, undo, {{0,0,SysvSemNowait}}));
    // A long transaction with repeated indices, including the last admitted count.
    std::vector<uint16_t> many(MaximumCount,1);
    std::vector<int32_t> ledger(MaximumCount,0);
    std::vector<SysvSemOp> operations;
    for (uint32_t i=0;i<MaximumCount;++i) operations.push_back({uint16_t(i),-1,SysvSemUndo});
    visit(Transaction(many,ledger,operations));
    SplitMix64 rng(Seed);
    for (uint32_t i=0;i<RandomGoldenCases;++i) visit(RandomTransaction(rng,i));
}

template<class Visit>
void ForEachLive(uint64_t count, Visit visit) {
    SplitMix64 rng(LiveSeed);
    for (uint64_t i=0;i<count;++i) visit(RandomTransaction(rng,i));
}
} // namespace brook::sem_corpus
