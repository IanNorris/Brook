// Round trip through the generated Rust interface header: C++17 calls a real Rust export, and the
// same header is also compiled as C11 (header_c11.c) and linked into this binary.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "brook_rust.h"

extern "C" uint32_t brook_c11_abi_version(void);
extern "C" int32_t brook_c11_callback_status(void);

static_assert(sizeof(BrookRustAbiProofRecord) == BrookRustAbiProofRecordBytes, "size constant");
static_assert(alignof(BrookRustAbiProofRecord) == BrookRustAbiProofRecordAlignment, "alignment constant");
static_assert(std::is_same_v<decltype(BrookRustExt2TrimScanCursor::phase), uint32_t>,
              "ext2 TRIM cursor phase must cross as a plain u32");
static_assert(std::is_same_v<decltype(BrookRustExt2TrimScanCursor::second_pass), uint8_t>,
              "ext2 TRIM cursor pass flag must cross as a plain u8");

static int32_t continue_until_three(void* context, uint32_t value) {
    ++*static_cast<uint32_t*>(context);
    return value >= 3 ? BrookRustCallbackStop : BrookRustCallbackContinue;
}

int main() {
    // The value comes from Rust code, not from the header: this is what makes it a round trip.
    assert(brook_rust_runtime_abi_version() == BrookRustAbiVersion);
    assert(brook_c11_abi_version() == BrookRustAbiVersion);
    assert(brook_c11_callback_status() == BrookRustCallbackStop);

    BrookRustAbiProofCallback callback = continue_until_three;
    uint32_t calls = 0;
    for (uint32_t value = 0; callback(&calls, value) == BrookRustCallbackContinue; ++value) {}
    assert(calls == 4);

    BrookRustAbiProofRecord record{};
    assert(sizeof(record) == 16 && record.identifier == 0 && record.flags == 0);
    std::puts("rust abi round trip ok");
    return 0;
}
