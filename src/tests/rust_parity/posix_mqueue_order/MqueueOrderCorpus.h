#pragma once
// Stateful parity records the full ten-slot table after each valid operation, including stale
// tail entries and the wrapped byte count. One stream starts from the all-zero state.
#include <cstdint>
#include "GoldenWriter.h"
#include "posix_mqueue_order.h"

namespace brook::mqueue_corpus {
using golden::Record;
using golden::SplitMix64;
constexpr uint64_t Seed = 0x6d71756575653031ULL;
constexpr uint64_t LiveSeed = 0x6d71756575653032ULL;
constexpr uint32_t GoldenSteps = 4096;
enum class Action : uint8_t { Push, Pop };
struct Step { Action action; uint32_t length; uint32_t priority; };
inline Record Inputs(const Step& step) { Record r; r.U8(uint8_t(step.action)).U32(step.length).U32(step.priority); return r; }
template<class Order>
Record Run(Order& order, const Step& step) {
    Record r = Inputs(step);
    if (step.action == Action::Push) r.U32(order.Push(step.length, step.priority));
    else {
        const auto message = order.Pop();
        r.U32(message.length).U32(message.priority).U32(message.slot);
    }
    r.U32(order.count).U32(order.Bytes());
    for (const auto& message : order.messages) r.U32(message.length).U32(message.priority).U32(message.slot);
    return r;
}
inline Step NextStep(SplitMix64& rng, uint32_t count) {
    if (count == MqueueOrder::MaxMessages || (count && rng.NextBelow(2))) return {Action::Pop, 0, 0};
    const uint32_t length = rng.NextBelow(8) == 0 ? rng.NextU32() : uint32_t(rng.NextBelow(8193));
    const uint32_t priority = rng.NextBelow(8) == 0 ? rng.NextU32() : uint32_t(rng.NextBelow(4));
    return {Action::Push, length, priority};
}
// Fixed prefix fills the queue, checks equal-priority FIFO, reused slots, and wrap in Bytes.
template<class Visit>
void ForEachFixed(Visit visit) {
    for (uint32_t i=0;i<MqueueOrder::MaxMessages;++i) visit(Step{Action::Push, i == 0 ? UINT32_MAX : i, i % 3});
    for (uint32_t i=0;i<MqueueOrder::MaxMessages;++i) visit(Step{Action::Pop,0,0});
    visit(Step{Action::Push,0,UINT32_MAX});
    visit(Step{Action::Push,1,UINT32_MAX});
    visit(Step{Action::Pop,0,0});
    visit(Step{Action::Push,2,UINT32_MAX});
    visit(Step{Action::Pop,0,0});
    visit(Step{Action::Pop,0,0});
}
} // namespace brook::mqueue_corpus
