#include <cassert>
#include <cstdint>
#include <cstring>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "brook_rust.h"
#define BROOK_ARP_BOUNDARY_TEST 1
#include "rust_facade/ArpNeighbor.h"

int main() {
    alignas(BrookRustArpStateAlignment) uint8_t state[BrookRustArpStateBytes]{};
    BrookRustForeignStateBlock block{state, sizeof(state)};
    BrookRustForeignStateView view{state, sizeof(state)};
    const BrookRustArpNeighborTiming timing{};
    const uint8_t small = BrookRustArpSmallShapeSelector, large = BrookRustArpLargeShapeSelector;
    assert(brook_rust_networking_arp_table_counts(view, small).entries == 0);
    uint64_t tag = 1;
    memcpy(&tag, state, sizeof(tag));
    assert(tag == 0);
    assert(!brook_rust_networking_arp_table_resolve({nullptr, sizeof(state)}, small, 1, 0, 1, timing).accepted);
    assert(!brook_rust_networking_arp_table_resolve({state, sizeof(state)-1}, small, 1, 0, 1, timing).accepted);
    assert(!brook_rust_networking_arp_table_resolve({state+1, sizeof(state)}, small, 1, 0, 1, timing).accepted);
    assert(!brook_rust_networking_arp_table_resolve(block, 2, 1, 0, 1, timing).accepted);
    assert(!brook_rust_networking_arp_table_queue(block, small, 1, 0, {state, 6}, 0, timing).accepted);
    assert(!brook_rust_networking_arp_table_pop(block, small, {state, 6}).accepted);
    memcpy(&tag, state, sizeof(tag));
    assert(tag == 0);
    auto resolve = brook_rust_networking_arp_table_resolve(block, small, 1, 0, 1, timing);
    assert(resolve.accepted && resolve.lookup.send_request && resolve.stats.requests == 1);
    assert(brook_rust_networking_arp_table_counts(view, small).entries == 1);
    assert(!brook_rust_networking_arp_table_resolve(block, large, 1, 0, 1, timing).accepted);
    assert(brook_rust_networking_arp_table_counts(view, large).entries == 0);
    assert(brook_rust_networking_arp_table_counts(view, small).entries == 1);
    tag = UINT64_C(7);
    memcpy(state, &tag, sizeof(tag));
    const auto refused = brook_rust_networking_arp_table_flush(block, small);
    assert(!refused.accepted);
    // The facade uses this same check before publishing any mutating result.
    // Keep the valid control in the parent and expect the ordinary refusal to
    // abort a child process without generating a core file.
    using TestTable = brook::rust_facade::ArpNeighborTable<BrookRustArpSmallCapacity,
        BrookRustArpSmallQueueSlots, BrookRustArpSmallPerNeighbor, BrookRustArpSmallFrameMax>;
    TestTable owner;
    owner.ObserveMutationForTests(resolve);
    assert(owner.Stats().requests == resolve.stats.requests);
    const auto ordinaryRefused = brook_rust_networking_arp_table_flush({nullptr, 0}, small);
    assert(!ordinaryRefused.accepted);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        const rlimit noCore{0, 0};
        assert(setrlimit(RLIMIT_CORE, &noCore) == 0);
        owner.ObserveMutationForTests(ordinaryRefused);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    assert(brook_rust_networking_arp_table_counts(view, small).entries == 0);
}
