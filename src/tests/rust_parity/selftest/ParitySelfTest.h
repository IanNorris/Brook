#pragma once
// The parity harness's own C++/Rust twin pair (the Rust twin is rust/src/lib.rs
// in this directory). Not kernel code: it exists so the harness can prove,
// before any real module is ported, that a matching pair passes, a wrong twin
// fails with a readable first difference, and Rust can be replayed against a
// golden captured from C++ (src/tests/goldens/capture/parity_selftest.cpp).
#include <cstdint>

namespace brook::parity_selftest {

// Largest shift ScaleAndShift accepts: the product is 64 bits wide.
constexpr uint32_t MaximumShift = 63;

// (value * multiplier) >> shift in 64 bits. Fails, leaving result untouched,
// when shift is over MaximumShift, so the "failure keeps outputs" behaviour is
// part of what parity compares.
inline bool ScaleAndShift(uint32_t value, uint32_t multiplier, uint32_t shift, uint64_t& result) {
    if (shift > MaximumShift) return false;
    result = (static_cast<uint64_t>(value) * multiplier) >> shift;
    return true;
}

}  // namespace brook::parity_selftest
