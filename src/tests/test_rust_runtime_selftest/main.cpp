// Host test for the runtime exports (brook_rust_runtime_*), called through the generated C header and
// the real Rust library, as the kernel calls them. Each export has a positive check here and a
// negative control: the same program built with one expectation deliberately wrong must fail, so a
// check that cannot fail is caught (see add_host_test_rust registration in src/tests/host/CMakeLists.txt).
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "brook_rust.h"

// Selftest outcome codes, mirroring SelftestOutcome in rust/kernel/src/runtime/Selftest.rs.
[[maybe_unused]] constexpr int32_t SelftestPassed = 0;
constexpr int32_t SelftestAllocationFailed = 1;
constexpr int32_t SelftestContentMismatch = 2;
// The kernel calls the self test once at boot; a few hundred calls shake out a leak or a heap state
// that only the first call tolerates.
constexpr unsigned SelftestRepeatCount = 300;

#if defined(BROOK_CONTROL_STALE_HEADER)
// Control: the header claims a different ABI version than the Rust library returns, as after a
// version bump without regenerating src/rust_interface/generated/brook_rust.h.
constexpr uint32_t HeaderAbiVersion = BrookRustAbiVersion + 1;
#else
constexpr uint32_t HeaderAbiVersion = BrookRustAbiVersion;
#endif

static int failures = 0;

#define CHECK(condition, message)                                                      \
    do {                                                                               \
        if (!(condition)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message);     \
            failures++;                                                                \
        }                                                                              \
    } while (0)

static void CheckAbiVersion() {
    const uint32_t first = brook_rust_runtime_abi_version();
    CHECK(first == HeaderAbiVersion, "Rust abi version differs from the generated header; regenerate it");
    CHECK(brook_rust_runtime_abi_version() == first, "abi version changed between calls");
    CHECK(first != 0, "abi version 0 is reserved for 'no Rust linked'");
}

static void CheckSelftest() {
#if defined(BROOK_CONTROL_WRONG_SELFTEST_OUTCOME)
    // Control: expect a failure code from a self test that passes.
    const int32_t expected = SelftestContentMismatch;
#else
    const int32_t expected = SelftestPassed;
#endif
    for (unsigned call = 0; call < SelftestRepeatCount; ++call) {
        const int32_t outcome = brook_rust_runtime_selftest();
        CHECK(outcome == expected, "selftest outcome is not the expected one");
        if (outcome != expected) {
            std::fprintf(stderr, "  call %u returned %d (allocation failed=%d, mismatch=%d)\n", call, outcome,
                         SelftestAllocationFailed, SelftestContentMismatch);
            return;
        }
    }
}

int main() {
    CheckAbiVersion();
    CheckSelftest();
    if (failures != 0) return EXIT_FAILURE;
    std::puts("rust runtime exports ok");
    return EXIT_SUCCESS;
}
