// SPDX-License-Identifier: MIT
#include "proc_auxv.h"

#include <assert.h>
#include <stdint.h>

using namespace brook;

int main()
{
    // Kernel-owned native ELF64 words: original order, native little-endian
    // values including an address above 4 GiB, and the AT_NULL pair.
    uint64_t aux[] = {3, 0x100002040, 5, 12, 25, 0x7ff009345670, 0, 0};
    uint32_t size = 99;
    assert(ProcAuxvByteCount(aux, 8, 8, size) && size == 64);
    const auto* bytes = reinterpret_cast<const uint8_t*>(aux);
    assert(bytes[0] == 3 && bytes[8] == 0x40 && bytes[9] == 0x20 && bytes[12] == 1);
    assert(bytes[24] == 12 && bytes[40] == 0x70 && bytes[45] == 0x7f);
    for (uint32_t i = 48; i < size; ++i) assert(bytes[i] == 0);

    // Arbitrary short reads and seeks advance according to the actual byte
    // span, never the pair width, and report EOF outside the saved vector.
    assert(ProcAuxvReadLength(size, 0, 3) == 3);
    assert(ProcAuxvReadLength(size, 3, 1) == 1);
    assert(ProcAuxvReadLength(size, 61, 99) == 3);
    assert(ProcAuxvReadLength(size, 63, UINT64_MAX) == 1);
    assert(ProcAuxvReadLength(size, 64, 99) == 0);
    assert(ProcAuxvReadLength(size, UINT64_MAX, 99) == 0);
    assert(ProcAuxvReadLength(size, 3, 0) == 0);

    // No image, truncated or overbound data, absent/early AT_NULL and a
    // malformed AT_NULL value.
    assert(ProcAuxvByteCount(nullptr, 0, 0, size) && size == 0);
    assert(!ProcAuxvByteCount(aux, 9, 8, size) && size == 0);
    assert(!ProcAuxvByteCount(aux, 7, 8, size) && size == 0);
    assert(!ProcAuxvByteCount(aux, 6, 8, size) && size == 0);
    aux[4] = 0; aux[5] = 0;
    assert(!ProcAuxvByteCount(aux, 8, 8, size) && size == 0);
    aux[4] = 25; aux[7] = 1;
    assert(!ProcAuxvByteCount(aux, 8, 8, size) && size == 0);
}
