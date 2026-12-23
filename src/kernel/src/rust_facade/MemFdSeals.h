#pragma once
// The owning memfd lock remains with the C++ callers. Rust receives and returns the seal state
// by value; the maximum mapping permission mask is also a value result.
#include "brook_rust.h"
#include "memfd_seals.h"

namespace brook::rust_facade {

static_assert(sizeof(MemFdSealState) == sizeof(BrookRustMemfdSealState));
static_assert(alignof(MemFdSealState) == alignof(BrookRustMemfdSealState));
static_assert(offsetof(MemFdSealState, bits) == offsetof(BrookRustMemfdSealState, bits));
static_assert(offsetof(MemFdSealState, mappings) == offsetof(BrookRustMemfdSealState, mappings));

inline int MemFdAddSeals(MemFdSealState& state, uint64_t additions, bool writable) {
    const auto outcome = brook_rust_memory_memfd_add_seals({state.bits, state.mappings}, additions, uint8_t(writable));
    state = {outcome.state.bits, outcome.state.mappings};
    return outcome.result;
}

inline int MemFdSealedWrite(const MemFdSealState& state, uint64_t size, uint64_t end) {
    return brook_rust_memory_memfd_sealed_write({state.bits, state.mappings}, size, end).result;
}

inline int MemFdSealedResize(const MemFdSealState& state, uint64_t oldSize, uint64_t newSize) {
    return brook_rust_memory_memfd_sealed_resize({state.bits, state.mappings}, oldSize, newSize).result;
}

// A non-null *maximum must be initialized: unlike the C++, it is read on every call and rewritten on every success.
inline int MemFdAdmitMapping(MemFdSealState& state, bool shared, uint32_t protection, uint32_t* maximum) {
    const auto outcome = brook_rust_memory_memfd_admit_mapping({state.bits, state.mappings}, uint8_t(shared), protection,
                                                               maximum ? *maximum : 0);
    if (outcome.result) return outcome.result;
    // A shared mapping of a write-sealed file requires a maximum mask to publish.
    if (!maximum && shared && (state.bits & BrookRustMemfdSealWrite)) return BrookRustMemfdInvalidArgument;
    state = {outcome.state.bits, outcome.state.mappings};
    if (maximum) *maximum = outcome.maximum;
    return outcome.result;
}

} // namespace brook::rust_facade
