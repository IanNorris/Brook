#include <assert.h>
#include <initializer_list>
#include <stdint.h>
#include <stdio.h>
#include "nv_vram_heap.h"

using brook::nvdrm::VramHeap;

static constexpr uint64_t G = VramHeap::kGranule;
static constexpr uint64_t M2 = 32 * G;

static void AdmissionAndPlacement()
{
    VramHeap heap;
    const uint64_t low = 4 * M2;
    const uint64_t high = 32 * M2;
    // Admit out of physical order. Bitmap offsets need not be word aligned.
    assert(heap.AddRange(high + 1, high + 71 * G + 5));
    assert(heap.AddRange(low, low + 50 * G));
    assert(!heap.AddRange(low + 12 * G, low + 52 * G));
    assert(!heap.AddRange(high + 2, high + 4));
    assert(heap.Lo() == low && heap.Hi() == high + 71 * G);
    assert(heap.Total() == 120 * G && heap.Free() == heap.Total());
    assert(heap.Extents() == 2);
    assert(heap.Contains(low, low + 50 * G));
    assert(!heap.Contains(low + 49 * G, high + 2 * G));
    assert(heap.LargestFree() == 70 * G);
    assert(heap.LargestFree(M2) == 50 * G);
    assert(heap.LargestFree(M2, high, high + 72 * G) == 39 * G);

    assert(heap.Take(low + 3 * G, 14 * G));
    assert(!heap.Take(low + 2 * G, 2 * G));
    assert(!heap.Take(low + 2 * G, 1));
    assert(!heap.Take(low + 1, G));
    assert(!heap.Take(low + 50 * G, G));
    assert(!heap.Release(low + 2 * G, G));
    assert(!heap.Release(low + 50 * G, G));
    assert(heap.Used() == 14 * G);
    assert(heap.LargestFree(M2, low, low + 50 * G) == 18 * G);

    uint64_t base = UINT64_MAX;
    assert(!heap.AllocInRange(M2, M2, low, low + 50 * G, &base));
    assert(base == UINT64_MAX && heap.Used() == 14 * G);
    assert(heap.AllocInRange(M2, M2, high + 2 * G + 1, high + 64 * G + 1, &base));
    assert(base == high + M2);
    assert(heap.AllocHigh(3 * G, 8 * G, &base) && base == high + 64 * G);
    assert(heap.Alloc(1, 0, &base) && base == low);
    assert(heap.Used() == 50 * G && heap.Free() == 70 * G);

    assert(heap.Release(low + 3 * G, 7 * G));
    assert(!heap.Release(low + 3 * G, 14 * G));
    assert(heap.Release(low + 10 * G, 7 * G));
    assert(heap.Release(low, 1));
    assert(heap.Release(high + M2, M2));
    assert(heap.Release(high + 64 * G, 3 * G));
    assert(heap.Used() == 0 && heap.Extents() == 2);
}

static void Fragmentation()
{
    VramHeap heap;
    constexpr uint64_t n = 8193;
    heap.Init(G, (n + 1) * G);
    uint64_t base = 0;
    assert(heap.Alloc(n * G, G, &base) && base == G);
    assert(heap.Extents() == 0 && heap.LargestFree() == 0);
    for (uint64_t i = 0; i < n; i += 2) assert(heap.Release(base + i * G, G));
    assert(heap.Extents() == 4097 && heap.LargestFree() == G);
    assert(heap.Used() == 4096 * G && heap.Free() == 4097 * G);
    uint64_t near;
    assert(!heap.Alloc(2 * G, G, &near));
    assert(!heap.Alloc(G, 3 * G, &near));
    assert(heap.AllocHigh(G, G, &near) && near == n * G);
    assert(heap.Release(near, G));
    for (uint64_t i = 1; i < n; i += 2) assert(heap.Release(base + i * G, G));
    assert(heap.Used() == 0 && heap.Extents() == 1 && heap.LargestFree() == n * G);
}

static void OverflowAndCapacity()
{
    VramHeap heap;
    constexpr uint64_t top = UINT64_MAX & ~(G - 1);
    heap.Init(UINT64_MAX - 17, UINT64_MAX);
    assert(heap.Total() == 0 && heap.Free() == 0);
    assert(!heap.AddRange(top, UINT64_MAX));
    assert(heap.AddRange(top - 3 * G, UINT64_MAX));
    assert(heap.Total() == 3 * G && heap.Hi() == top && heap.Extents() == 1);

    uint64_t base = 1234;
    assert(!heap.Alloc(UINT64_MAX, G, &base));
    assert(!heap.Alloc(G, 1ull << 63, &base));
    assert(!heap.AllocInRange(G, G, top - G + 1, UINT64_MAX, &base));
    assert(!heap.Take(top - G, 2 * G));
    assert(!heap.Release(top - G, 2 * G));
    assert(base == 1234 && heap.Used() == 0);
    assert(heap.AllocHigh(1, G, &base) && base == top - G);
    assert(heap.Release(base, 1));
    assert(heap.LargestFree(G, top - 2 * G + 1, UINT64_MAX) == G);

    heap.Init(0, VramHeap::kMaxBytes);
    assert(heap.Total() == VramHeap::kMaxBytes);
    assert(!heap.AddRange(top - G, top));
    assert(heap.Take(VramHeap::kMaxBytes - G, G));
    assert(heap.Release(VramHeap::kMaxBytes - G, G));
    assert(heap.LargestFree(M2) == VramHeap::kMaxBytes);
    heap.Init(0, 0);
    assert(heap.AddRange(0, G) && heap.AddRange(G, 2 * G));
    assert(!heap.Take(0, 2 * G));
    assert(heap.Alloc(G, G, &base) && base == 0);
    assert(heap.AllocHigh(G, G, &base) && base == G);
    assert(heap.Free() == 0);
    heap.Init(0, 2 * G);
    assert(heap.Free() == 2 * G && heap.Alloc(2 * G, G, &base) && base == 0);
}

static void PlacementOracle()
{
    VramHeap heap;
    constexpr uint64_t first = 5, second = 231, span = 137;
    bool occupied[second + span] = {};
    assert(heap.AddRange(second * G, (second + span) * G));
    assert(heap.AddRange(first * G, (first + span) * G));

    uint32_t seed = 19;
    auto rnd = [&] { seed = seed * 1103515245u + 12345u; return seed >> 8; };
    for (uint32_t i = 0; i < 8000; ++i) {
        const uint64_t len = 1 + rnd() % 74;
        const uint64_t align = 1u << (rnd() % 7);
        const uint64_t from = rnd() % second;
        const uint64_t to = second + rnd() % (span + 1);
        const bool high = rnd() % 4 == 0;
        const bool release = rnd() % 3 == 0;
        const uint64_t lo = high || release ? 0 : from;
        const uint64_t hi = high || release ? second + span : to;
        uint64_t expect = UINT64_MAX, largest = 0;
        for (uint64_t begin : {first, second}) {
            const uint64_t end = begin + span;
            for (uint64_t at = begin; at < end; ++at) {
                if (at < lo || at >= hi || at % align) continue;
                uint64_t next = at;
                while (next < end && next < hi && occupied[next] == release) ++next;
                if (next - at > largest) largest = next - at;
                if (next - at >= len && (high || expect == UINT64_MAX)) expect = at;
            }
        }
        if (!release) assert(heap.LargestFree(align * G, lo * G, hi * G) == largest * G);
        uint64_t actual = UINT64_MAX;
        if (release) {
            if (expect == UINT64_MAX) continue;
            assert(heap.Release(expect * G, len * G));
            actual = expect * G;
        } else {
            const bool ok = high ? heap.AllocHigh(len * G, align * G, &actual)
                                 : heap.AllocInRange(len * G, align * G, lo * G, hi * G, &actual);
            assert(ok == (expect != UINT64_MAX));
        }
        if (expect == UINT64_MAX) {
            assert(actual == UINT64_MAX);
            continue;
        }
        assert(actual == expect * G);
        for (uint64_t bit = expect; bit < expect + len; ++bit) occupied[bit] = !release;
        uint64_t used = 0;
        for (bool bit : occupied) used += bit ? G : 0;
        assert(heap.Used() == used);
    }
}

int main()
{
    AdmissionAndPlacement();
    Fragmentation();
    OverflowAndCapacity();
    PlacementOracle();
    puts("test_nv_vram_heap: OK");
}
