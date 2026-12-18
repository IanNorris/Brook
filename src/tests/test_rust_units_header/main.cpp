// The unit types of brook_shared::units reach C++ as integer typedefs of the same width, so a facade
// can pass them through without conversion code. This checks widths and that the typedefs are usable.
#include <cstdint>
#include <cstdio>
#include <type_traits>

#include "brook_rust.h"

static_assert(std::is_same_v<BrookRustVirtualAddress, uint64_t>);
static_assert(std::is_same_v<BrookRustPhysicalAddress, uint64_t>);
static_assert(std::is_same_v<BrookRustVideoMemoryPhysicalAddress, uint64_t>);
static_assert(std::is_same_v<BrookRustPageCount, uint64_t>);
static_assert(std::is_same_v<BrookRustByteCount, uint64_t>);
static_assert(std::is_same_v<BrookRustLogicalBlockAddress, uint64_t>);
static_assert(std::is_same_v<BrookRustSectorCount, uint64_t>);
static_assert(std::is_same_v<BrookRustNanoseconds, uint64_t>);
static_assert(std::is_same_v<BrookRustMicroseconds, uint64_t>);
static_assert(std::is_same_v<BrookRustMilliseconds, uint64_t>);
static_assert(std::is_same_v<BrookRustTscTicks, uint64_t>);
// Signed: timestamps before 1970 are valid.
static_assert(std::is_same_v<BrookRustSecondsSinceEpoch, int64_t>);
// The ext2 on-disk block field is 32 bits, so its unit is too.
static_assert(std::is_same_v<BrookRustExt2BlockNumber, uint32_t>);
// Group numbers divide the 32-bit block count, so they are 32 bits as well.
static_assert(std::is_same_v<BrookRustExt2GroupNumber, uint32_t>);
// Counts of ext2 blocks and groups, 32 bits like the superblock fields they come from.
static_assert(std::is_same_v<BrookRustExt2BlockCount, uint32_t>);
static_assert(std::is_same_v<BrookRustExt2GroupCount, uint32_t>);

int main() {
    const BrookRustPageCount pages = 3;
    const BrookRustByteCount bytes = pages * 4096;
    const BrookRustExt2BlockNumber block = 0xffffffffu;
    const BrookRustExt2GroupNumber group = 4095u;
    if (bytes != 12288 || block != 0xffffffffu || group != 4095u) return 1;
    std::puts("rust unit typedefs ok");
    return 0;
}
