#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../../kernel/src/stall_record_model.h"

using namespace brook::stallrec;

int main()
{
    constexpr uint64_t GiB = 1ull << 30, Limit = 128 * GiB;
    // RTX-like map: low RAM, a hole, 64 GiB above 4 GiB, all free at the top.
    {
        std::vector<Range> m{{0x100000, (2 * GiB) / Page, TypeFree}, {0xc0000000, (1 * GiB) / Page, TypeMmio},
                             {4 * GiB, (64 * GiB) / Page, TypeFree}};
        const uint64_t base = ChooseRegion(m, uint32_t(m.size()), Limit);
        assert(base == 68 * GiB - TopGap - RegionBytes);
        assert(base % Page == 0);
    }
    // A loader allocation over the region: unusable this boot (anchor unchanged).
    {
        std::vector<Range> m{{4 * GiB, (60 * GiB) / Page, TypeFree}, {64 * GiB, (4 * GiB) / Page, 8 /*BootData*/}};
        assert(ChooseRegion(m, uint32_t(m.size()), Limit) == 0);
    }
    // MMIO/reserved above RAM does not move the anchor.
    {
        std::vector<Range> m{{4 * GiB, (4 * GiB) / Page, TypeFree}, {256 * GiB, 1024, TypeMmio},
                             {8 * GiB, 16, TypeReserved}};
        assert(ChooseRegion(m, uint32_t(m.size()), Limit) == 8 * GiB - TopGap - RegionBytes);
    }
    // RAM beyond the direct-map limit is clipped to the limit.
    {
        std::vector<Range> m{{4 * GiB, (200 * GiB) / Page, TypeFree}};
        assert(ChooseRegion(m, uint32_t(m.size()), Limit) == Limit - TopGap - RegionBytes);
    }
    // Too little memory: no region in the low 1 GiB.
    {
        std::vector<Range> m{{0x100000, (512ull << 20) / Page, TypeFree}};
        assert(ChooseRegion(m, uint32_t(m.size()), Limit) == 0);
    }
    // Slot validation and selection.
    std::vector<uint64_t> payload(1024);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = i * 0x1234567ull;
    Header h{};
    h.magic = Magic; h.version = Version; h.reason = uint32_t(Reason::HardStall); h.sequence = 7;
    h.physBase = 0x1000000000ull; h.writtenNs = 5; h.payloadBytes = 8 * 1024; h.bootTag = 99;
    h.checksum = SlotChecksum(h, payload.data());
    assert(SlotValid(h, payload.data(), 0x1000000000ull));
    assert(!SlotValid(h, payload.data(), 0x2000000000ull));       // other region
    payload[100] ^= 1;
    assert(!SlotValid(h, payload.data(), 0x1000000000ull));       // torn payload
    payload[100] ^= 1;
    Header bad = h; bad.payloadBytes = uint32_t(PayloadMax) + 8;
    assert(!SlotValid(bad, payload.data(), 0x1000000000ull));     // oversize, never read
    bad = h; bad.magic = 0;
    assert(!SlotValid(bad, payload.data(), 0x1000000000ull));     // invalidated slot
    bad = h; bad.reason = 0;
    assert(!SlotValid(bad, payload.data(), 0x1000000000ull));
    std::vector<uint64_t> zeros(PayloadMax / 8);
    Header blank{};
    assert(!SlotValid(blank, zeros.data(), 0));
    assert(NewestSlot(true, 3, true, 4) == 1 && NewestSlot(true, 5, true, 4) == 0);
    assert(NewestSlot(true, 4, true, 4) == -1 && NewestSlot(false, 0, true, 1) == 1 && NewestSlot(false, 0, false, 0) == -1);
    assert(SlotFor(1) == 1 && SlotFor(2) == 0);
    // Hard threshold and refresh pacing.
    constexpr uint64_t ms = 1000000ull;
    assert(!IsHardStall(20000 * ms, 10000 * ms, true, 0));          // disabled
    assert(!IsHardStall(20000 * ms, 10000 * ms, false, 5000));      // no open event
    assert(!IsHardStall(14999 * ms, 10000 * ms, true, 5000));
    assert(IsHardStall(15000 * ms, 10000 * ms, true, 5000));
    assert(!IsHardStall(15000 * ms, 0, true, 5000));
    assert(RefreshDue(5, 0) && !RefreshDue(500 * ms, 1) && RefreshDue(1001 * ms, 1 * ms) && !RefreshDue(1, 2));
    std::puts("test_stall_record_model: ok");
    return 0;
}
