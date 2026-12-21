// Ordinary by-value domain and facade controls over initialized values, no live files or mappings.
#include <cstdio>
#include "rust_facade/MemFdSeals.h"
#include "rust_facade/SeekPosition.h"

#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr,"check failed: %s\n",#condition); return 1; } } while (false)

int main() {
    const BrookRustMemFdSealState invalid{16,1};
    const auto add = brook_rust_memory_memfd_add_seals(invalid,0,1);
    CHECK(add.result == BrookRustMemFdInvalidArgument && add.state.bits == invalid.bits && add.state.mappings == invalid.mappings);
    CHECK(brook_rust_memory_memfd_sealed_write(invalid,0,0).result == BrookRustMemFdInvalidArgument);
    CHECK(brook_rust_memory_memfd_sealed_resize(invalid,0,0).result == BrookRustMemFdInvalidArgument);
    const auto map = brook_rust_memory_memfd_admit_mapping(invalid,0,1,7);
    CHECK(map.result == BrookRustMemFdInvalidArgument && map.state.mappings == 1 && map.maximum == 7);

    // Nonzero flag bytes carry true, and the return value must be stored back in the owner.
    const auto sealed = brook_rust_memory_memfd_add_seals({0,0},BrookRustMemFdSealWrite,2);
    CHECK(sealed.result == 0 && sealed.state.bits == BrookRustMemFdSealWrite);
    const auto shared = brook_rust_memory_memfd_admit_mapping(sealed.state,255,1,7);
    CHECK(shared.result == 0 && shared.state.mappings == 1 && shared.maximum == 5);

    brook::MemFdSealState state{0,0};
    CHECK(brook::rust_facade::MemFdAddSeals(state,BrookRustMemFdSealWrite,true) == 0);
    CHECK(state.bits == BrookRustMemFdSealWrite && state.mappings == 0);
    uint32_t maximum=7;
    CHECK(brook::rust_facade::MemFdAdmitMapping(state,true,1,&maximum) == 0);
    CHECK(state.mappings == 1 && maximum == 5);
    CHECK(brook::rust_facade::MemFdSealedResize(state,10,5) == -16);
    CHECK(brook::rust_facade::MemFdAdmitMapping(state,false,1,nullptr) == 0 && state.mappings == 2);

    uint64_t position=42;
    CHECK(!brook::rust_facade::SeekPosition(0,-1,position) && position == 42);
    CHECK(!brook::rust_facade::SeekPosition(uint64_t(INT64_MAX)+1,-1,position) && position == 42);
    CHECK(brook::rust_facade::SeekPosition(0,INT64_MAX,position) && position == uint64_t(INT64_MAX));
    std::puts("test_memfd_seek_boundary: ok");
    return 0;
}
