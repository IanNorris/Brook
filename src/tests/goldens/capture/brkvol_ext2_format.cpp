// golden-source: src/kernel/src/brkvol_ext2_format.h
// golden-source: src/kernel/src/large_ext2_geometry.h
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

#include "GoldenWriter.h"
#include "brkvol_ext2_format.h"

using namespace brook;
using namespace brook::golden;

namespace {
constexpr uint64_t CorpusSeed = 0x42524b564f4c4558ULL;
constexpr uint64_t BlocksPerGroup = 32768;
constexpr uint32_t FormatScratchBlocks = 48;
constexpr uint32_t PlanCases = 20000;
constexpr uint32_t FormatCases = 128;
constexpr uint8_t PlanRecord = 0, BeginRecord = 1, WriteRecord = 2, ResultRecord = 3;

bool CapturePlan(GoldenWriter& out, uint64_t bytes, uint32_t ipg, BrkvolExt2Layout& layout)
{
    const bool ok = BrkvolExt2Plan(bytes, ipg, layout);
    out.Add(Record().U8(PlanRecord).U64(bytes).U32(ipg).Bool(ok)
            .U32(layout.blocks).U32(layout.groups).U32(layout.inodesPerGroup)
            .U32(layout.inodeTableBlocks).U32(layout.descriptorBlocks));
    return ok;
}

// Encode the entire sparse image losslessly as ordered block writes. Within
// each extent, keep every byte as (run length, value) pairs. Untouched blocks
// retain the backing image's original bytes, and failed requests remain in
// the transcript without being applied.
void CaptureWrite(GoldenWriter& out, uint64_t block, uint32_t count,
                  const uint8_t* data, bool success)
{
    Record row;
    row.U8(WriteRecord).U64(block).U32(count).Bool(success);
    const uint32_t size = count * BrkvolExt2Block;
    for (uint32_t start = 0; start < size;) {
        uint32_t end = start + 1;
        while (end < size && data[end] == data[start]) ++end;
        row.U32(end - start).U8(data[start]);
        start = end;
    }
    out.Add(row);
}

uint32_t CaptureFormat(GoldenWriter& out, const BrkvolExt2Layout& layout,
                       uint64_t seed, uint32_t failAt, uint32_t scratchBlocks, bool nullScratch)
{
    SplitMix64 random(seed);
    uint8_t uuid[16];
    const uint32_t now = random.NextU32();
    Record begin;
    begin.U8(BeginRecord).U32(failAt).U32(scratchBlocks).Bool(nullScratch).U32(now);
    for (uint8_t& value : uuid) {
        value = static_cast<uint8_t>(random.NextU32());
        begin.U8(value);
    }
    out.Add(begin);
    std::vector<uint8_t> scratch(FormatScratchBlocks * BrkvolExt2Block, 0xa5);
    uint32_t calls = 0;
    const int result = BrkvolExt2Format(layout, uuid, now, nullScratch ? nullptr : scratch.data(),
        scratchBlocks, [&](uint64_t block, uint32_t count, const uint8_t* data) {
            assert(count && count <= FormatScratchBlocks && block + count <= layout.blocks);
            const bool success = ++calls != failAt;
            CaptureWrite(out, block, count, data, success);
            return success;
        });
    out.Add(Record().U8(ResultRecord).I64(result).U32(calls));
    return calls;
}

void EdgeCases(GoldenWriter& out)
{
    BrkvolExt2Layout layout;
    for (uint64_t blocks : std::array<uint64_t, 11>{
             0, 63, 64, 16384, BlocksPerGroup - 1, BlocksPerGroup + 100, BlocksPerGroup + 300,
             24 * BlocksPerGroup + 255, 24 * BlocksPerGroup + 256, 129 * BlocksPerGroup,
             4096 * BlocksPerGroup + 1}) {
        if (CapturePlan(out, blocks * BrkvolExt2Block, 32, layout))
            CaptureFormat(out, layout, blocks, 0, FormatScratchBlocks, false);
    }
    assert(CapturePlan(out, (3 * BlocksPerGroup + 300) * BrkvolExt2Block, 1024, layout));
    const uint32_t writes = CaptureFormat(out, layout, 0, 0, FormatScratchBlocks, false);
    for (uint32_t fail = 1; fail <= writes; ++fail)
        CaptureFormat(out, layout, 0, fail, FormatScratchBlocks, false);
    CaptureFormat(out, layout, 0, 0, 16, false);
    CaptureFormat(out, layout, 0, 0, FormatScratchBlocks, true);
    CaptureFormat(out, {}, 0, 0, FormatScratchBlocks, false);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    GoldenWriter out(argv[1], CorpusSeed);
    SplitMix64 random(CorpusSeed);
    EdgeCases(out);
    BrkvolExt2Layout layout;
    for (uint32_t i = 0; i < PlanCases; ++i) {
        const uint64_t bytes = random.NextBelow(2ULL * 4096 * BlocksPerGroup * BrkvolExt2Block);
        const uint32_t ipg = static_cast<uint32_t>(random.NextBelow(260)) * 32 + (i % 2);
        CapturePlan(out, bytes, ipg, layout);
    }
    for (uint32_t i = 0; i < FormatCases; ++i) {
        const uint64_t blocks = random.NextBelow(6 * BlocksPerGroup) + 64;
        const uint32_t ipg = (static_cast<uint32_t>(random.NextBelow(256)) + 1) * 32;
        if (CapturePlan(out, blocks * BrkvolExt2Block, ipg, layout))
            CaptureFormat(out, layout, random.Next(), 0, FormatScratchBlocks, false);
    }
    out.WriteTo(argv[2]);
}
