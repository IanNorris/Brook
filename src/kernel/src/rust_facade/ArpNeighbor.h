#pragma once
// The live C++ table stays in arp_neighbor.h until cutover. The facade keeps
// its public template surface for the kernel and existing host-test shapes.
// The state block is owned here, constexpr-zeroed, never copied/moved or read
// as bytes by C++. Every method is serialized by the original caller's lock.
#include <stddef.h>
#include <stdint.h>
#include "brook_rust.h"
#include "arp_neighbor.h"

#if __STDC_HOSTED__
#include <cstdio>
#include <cstdlib>
#else
#include "panic.h"
#endif

#if defined(BROOK_ARP_PARITY_TEST)
extern "C" bool brook_rust_networking_arp_table_snapshot(BrookRustForeignStateView storage,
    uint8_t selector, BrookRustForeignBytesMut output);
#endif

namespace brook::rust_facade {

// A refused mutation means the caller-owned state contract has failed. Do not
// return plausible lookup/counter values or continue using the same table.
inline void RequireArpMutationAccepted(bool accepted) {
    if (accepted) return;
#if __STDC_HOSTED__
    std::fputs("ARP neighbor state mutation refused\n", stderr);
    std::abort();
#else
    KernelPanic("ARP neighbor state mutation refused\n");
#endif
}

template<unsigned Capacity, unsigned QueueSlots, unsigned PerNeighbor, unsigned FrameMax>
class ArpNeighborTable {
    static constexpr bool SmallShape = Capacity == BrookRustArpSmallCapacity && QueueSlots == BrookRustArpSmallQueueSlots &&
        PerNeighbor == BrookRustArpSmallPerNeighbor && FrameMax == BrookRustArpSmallFrameMax;
    static constexpr bool LargeShape = Capacity == BrookRustArpLargeCapacity && QueueSlots == BrookRustArpLargeQueueSlots &&
        PerNeighbor == BrookRustArpLargePerNeighbor && FrameMax == BrookRustArpLargeFrameMax;
    static_assert(SmallShape || LargeShape, "ARP facade supports the kernel and original host-test shapes");
    static constexpr uint8_t ShapeSelector = SmallShape ? BrookRustArpSmallShapeSelector : BrookRustArpLargeShapeSelector;
    struct alignas(BrookRustArpStateAlignment) StateStorage {
        unsigned char bytes[BrookRustArpStateBytes]{};
    };
    static_assert(sizeof(StateStorage) == BrookRustArpStateBytes);
    static_assert(alignof(StateStorage) == BrookRustArpStateAlignment);
public:
    enum class State : uint8_t { Free, Incomplete, Valid };
    enum class Result : uint8_t { Found, Pending, Failed };
    struct Lookup { Result result = Result::Pending; bool sendRequest = false; uint8_t mac[6]{}; };
    struct EntryView {
        uint32_t ip; State state; uint8_t mac[6]; uint32_t probes;
        uint64_t confirmedMs, usedMs; uint32_t queued;
    };
    static constexpr unsigned kCapacity = Capacity;

    constexpr ArpNeighborTable() : timing_{0, 0, 0} {}
    constexpr explicit ArpNeighborTable(ArpNeighborTiming timing) : timing_(timing) {}
    ArpNeighborTable(const ArpNeighborTable&) = delete;
    ArpNeighborTable(ArpNeighborTable&&) = delete;
    ArpNeighborTable& operator=(const ArpNeighborTable&) = delete;
    ArpNeighborTable& operator=(ArpNeighborTable&&) = delete;

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Exclusive borrow of this object's zero-initialized/tagged state, no concurrent access.
    Lookup Resolve(uint32_t ip, uint64_t now, bool create) {
        const auto result = brook_rust_networking_arp_table_resolve(StateBlock(), ShapeSelector, ip, now,
            create ? 1 : 0, Timing());
        UpdateStats(result);
        return FromRust(result.lookup);
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // The valid frame is a separate, live initialized range. Normalize invalid lengths/null to
    // an empty frame, so Rust still advances resolution and records the original queue drop.
    Lookup ResolveOrQueue(uint32_t ip, uint64_t now, const void* frame, uint32_t length, void* context) {
        const bool valid = frame && length >= sizeof(Lookup::mac) && length <= FrameMax;
        const BrookRustForeignBytes bytes{valid ? static_cast<const uint8_t*>(frame) : nullptr, valid ? length : 0};
        const auto result = brook_rust_networking_arp_table_queue(StateBlock(), ShapeSelector, ip, now,
            bytes, reinterpret_cast<uintptr_t>(context), Timing());
        UpdateStats(result);
        return FromRust(result.lookup);
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Exclusive live state; the caller's six initialized MAC bytes cross by value.
    bool Confirm(uint32_t ip, const uint8_t mac[6], uint64_t now, bool create) {
        if (!mac) return false; // Valid callers always supply the six bytes.
        BrookRustArpMacAddress value{};
        for (unsigned i = 0; i < sizeof(value.bytes); ++i) value.bytes[i] = mac[i];
        const auto result = brook_rust_networking_arp_table_confirm(StateBlock(), ShapeSelector, ip, now,
            create ? 1 : 0, value);
        UpdateStats(result);
        return result.succeeded;
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Output, if present, is a live writable allocation disjoint from state. It need not be
    // initialized. Optional length/context outputs are written only after a successful pop.
    bool PopReady(void* out, uint32_t capacity, uint32_t* length, void** context) {
        const BrookRustForeignBytesMut bytes{static_cast<uint8_t*>(out), out ? capacity : 0};
        const auto result = brook_rust_networking_arp_table_pop(StateBlock(), ShapeSelector, bytes);
        UpdateStats(result);
        if (!result.succeeded) return false;
        if (length) *length = result.length;
        if (context) *context = reinterpret_cast<void*>(result.context);
        return true;
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Exclusive live state; the optional output IP is written only if Rust found a probe.
    bool NextProbe(uint64_t now, uint32_t* ip) {
        const auto result = brook_rust_networking_arp_table_probe(StateBlock(), ShapeSelector, now, Timing());
        UpdateStats(result);
        if (result.succeeded && ip) *ip = result.ip;
        return result.succeeded;
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Exclusive live state. Flush releases entries, never resets the boundary tag or statistics.
    void Flush() {
        UpdateStats(brook_rust_networking_arp_table_flush(StateBlock(), ShapeSelector));
    }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // Read-only state view under the lock, including const access to untouched BSS.
    // Shared-view refusal is reported as Free (false), never as a usable entry.
    bool Has(uint32_t ip, State* state = nullptr) const {
        const auto value = static_cast<State>(brook_rust_networking_arp_table_has(StateView(), ShapeSelector, ip));
        if (state) *state = value;
        return value != State::Free;
    }
    // LOCK CONTEXT: caller holds g_arpLock across the shared count query.
    // A refused shared view reports zero entries and zero queued frames.
    unsigned Count() const { return ReadCounts().entries; }
    unsigned QueuedFrames() const { return ReadCounts().queued_frames; }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock), including the callable. Rust never takes it.
    // Each Rust borrow ends before invoking the C++ callable, which receives a local value. The
    // cursor resumes at the next entry slot, preserving original iteration order under the lock.
    // A refused read ends iteration without publishing an entry or changing the table.
    template<class F> void ForEach(F f) const {
        uint32_t cursor = 0;
        while (cursor < Capacity) {
            const auto step = brook_rust_networking_arp_table_next_entry(StateView(), ShapeSelector, cursor);
            if (!step.found) return;
            // The Rust cursor is bounded by the selected shape; refuse lack of progress.
            if (step.next_cursor <= cursor || step.next_cursor > Capacity) return;
            cursor = step.next_cursor;
            EntryView value{step.entry.ip, static_cast<State>(step.entry.state), {}, step.entry.probes,
                step.entry.confirmed, step.entry.used, step.entry.queued};
            for (unsigned i = 0; i < sizeof(value.mac); ++i) value.mac[i] = step.entry.mac[i];
            f(value);
        }
    }

    // LOCK CONTEXT: caller holds g_arpLock while accessing the mirrored counters.
    // Rust owns the authoritative counters. A C++ mirror is updated from every accepted
    // mutating result, preserving the original const-reference API, including a held reference.
    const ArpNeighborStats& Stats() const { return stats_; }

#if defined(BROOK_ARP_PARITY_TEST)
    // LOCK CONTEXT: host fixture serializes calls. The live output allocation is separate from
    // this table. The canonical snapshot never reads Rust padding or exposes a Rust reference.
    bool SnapshotForTests(uint8_t* output, size_t capacity) const {
        return brook_rust_networking_arp_table_snapshot(StateView(), ShapeSelector, {output, capacity});
    }
#endif

#if defined(BROOK_ARP_BOUNDARY_TEST)
    // Host control feeds a returned mutation value through the real mirror-update path.
    template<class Mutation> void ObserveMutationForTests(const Mutation& mutation) {
        UpdateStats(mutation);
    }
#endif

private:
    BrookRustForeignStateBlock StateBlock() { return {state_.bytes, sizeof(state_.bytes)}; }
    BrookRustForeignStateView StateView() const { return {state_.bytes, sizeof(state_.bytes)}; }
    BrookRustArpNeighborTiming Timing() const { return {timing_.retryMs, timing_.maxProbes, timing_.refreshMs}; }

    // LOCK CONTEXT: caller holds g_arpLock (SpinLock): no sleep, other lock or allocation in Rust.
    // The const state block is live and not written while counted, even before first mutation.
    BrookRustArpCounts ReadCounts() const {
        return brook_rust_networking_arp_table_counts(StateView(), ShapeSelector);
    }
    static Lookup FromRust(const BrookRustArpLookup& value) {
        Lookup result{static_cast<Result>(value.result), value.send_request, {}};
        for (unsigned i = 0; i < sizeof(result.mac); ++i) result.mac[i] = value.mac[i];
        return result;
    }
    template<class Mutation> void UpdateStats(const Mutation& mutation) {
        RequireArpMutationAccepted(mutation.accepted);
        const auto& s = mutation.stats;
        stats_ = {s.requests, s.refresh_probes, s.resolved, s.created, s.updated, s.mac_changes,
            s.failures, s.refresh_failures, s.evictions, s.queued, s.queue_drops, s.fail_drops, s.released};
    }

    ArpNeighborTiming timing_;
    StateStorage state_{};
    ArpNeighborStats stats_{};
};

} // namespace brook::rust_facade
