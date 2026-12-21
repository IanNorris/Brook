#pragma once
// Only the queue's order table crosses to Rust by value. The caller retains the payloads and lock.
#include "brook_rust.h"
#include "posix_mqueue_order.h"

namespace brook::rust_facade {

struct MqueueOrder {
    static constexpr unsigned MaxMessages = BrookRustMqueueMaximumMessages;
    using Message = BrookRustMqueueMessage;
    unsigned count = 0;
    Message messages[MaxMessages]{};

    unsigned Push(unsigned length, unsigned priority) {
        const auto outcome = brook_rust_processes_mqueue_order_push(State(), length, priority);
        if (outcome.succeeded) Assign(outcome.order);
        return outcome.slot;
    }

    Message Pop() {
        const auto outcome = brook_rust_processes_mqueue_order_pop(State());
        if (outcome.succeeded) Assign(outcome.order);
        return outcome.message;
    }

    unsigned Bytes() const { return brook_rust_processes_mqueue_order_bytes(State()).bytes; }

private:
    BrookRustMqueueOrder State() const {
        BrookRustMqueueOrder state{};
        state.count = count;
        for (unsigned i = 0; i < MaxMessages; ++i) state.messages[i] = messages[i];
        return state;
    }
    void Assign(const BrookRustMqueueOrder& state) {
        count = state.count;
        for (unsigned i = 0; i < MaxMessages; ++i) messages[i] = state.messages[i];
    }
};

static_assert(MqueueOrder::MaxMessages == brook::MqueueOrder::MaxMessages);
static_assert(sizeof(MqueueOrder::Message) == sizeof(brook::MqueueOrder::Message));
static_assert(sizeof(MqueueOrder) == sizeof(brook::MqueueOrder));
static_assert(sizeof(MqueueOrder) == sizeof(BrookRustMqueueOrder));
static_assert(offsetof(MqueueOrder, count) == offsetof(BrookRustMqueueOrder, count));
static_assert(offsetof(MqueueOrder, messages) == offsetof(BrookRustMqueueOrder, messages));

} // namespace brook::rust_facade
