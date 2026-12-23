// Focused tests for the helpers split out of Ext2TrimValidateGroup,
// Ext2TrimScanClean and TrimVisitPayloads (task #15). The behaviour of the
// composed functions stays covered by test_ssd_trim_plan and golden_ext2_trim_plan.
#include "reference/ext2_trim_plan.h"

#include <cassert>
#include <cstring>

using namespace brook;
// The scan helpers run on the test-only C++ reference copy (decision 23 Dec, task #60).
using namespace brook::cpp_reference;

static void Write32(uint8_t* at, uint32_t value)
{
    for (uint32_t byte = 0; byte < 4; ++byte)
        at[byte] = uint8_t(value >> (8 * byte));
}

static void TestBlocksAllocatedInBoth()
{
    uint8_t disk[8]{0xff, 0x0f};
    uint8_t cached[8]{0xff, 0xff};
    assert(Ext2TrimBlocksAllocatedInBoth(disk, cached, 0, 12));
    assert(!Ext2TrimBlocksAllocatedInBoth(disk, cached, 0, 13));   // disk clear at bit 12
    assert(Ext2TrimBlocksAllocatedInBoth(disk, cached, 3, 0));     // empty extent
    cached[0] = 0xfe;
    assert(!Ext2TrimBlocksAllocatedInBoth(disk, cached, 0, 1));    // cache clear at bit 0
    assert(Ext2TrimBlocksAllocatedInBoth(disk, cached, 1, 11));
}

static void TestReserveExtent()
{
    const TrimRange partition{2048, 0};
    uint8_t disk[4096]{0x07};
    uint8_t cached[4096]{0x07};
    Ext2TrimGroup group{};
    assert(Ext2TrimReserveExtent(group, partition, 100, 101, 2, disk, cached));
    assert(group.reservedCount == 1);
    assert(group.reserved[0].lba == 2048 + 101 * Ext2TrimSectorsPerBlock);
    assert(group.reserved[0].sectors == 2 * Ext2TrimSectorsPerBlock);
    assert(!Ext2TrimReserveExtent(group, partition, 100, 103, 1, disk, cached));
    assert(group.reservedCount == 1);   // a refused extent is not recorded
}

static void TestGroupInputsValid()
{
    LargeExt2Geometry geometry{};
    assert(LargeExt2GeometryMake(3 * 32768 + 16, geometry));
    const TrimRange partition{2048, uint64_t(geometry.blocks) * Ext2TrimSectorsPerBlock};
    uint8_t descriptor[Ext2TrimDescriptorBytes]{};
    const uint32_t base = 3 * 32768;
    Write32(descriptor, base + 2);
    Write32(descriptor + 4, base + 3);
    Write32(descriptor + 8, base + 4);
    uint8_t disk[Ext2TrimBitmapBytes]{};
    uint8_t cached[Ext2TrimBitmapBytes]{};
    assert(Ext2TrimGroupInputsValid(geometry, partition, 3, 32, descriptor, disk, cached,
                                    Ext2TrimBitmapBytes));
    assert(!Ext2TrimGroupInputsValid(geometry, partition, 3, 32, descriptor, nullptr, cached,
                                     Ext2TrimBitmapBytes));
    assert(!Ext2TrimGroupInputsValid(geometry, partition, 3, 32, descriptor, disk, cached, 2048));
    assert(!Ext2TrimGroupInputsValid(geometry, {2048, partition.sectors - 8}, 3, 32,
                                     descriptor, disk, cached, Ext2TrimBitmapBytes));
}

static void TestReserveGroupMetadata()
{
    const TrimRange partition{0, 0};
    uint8_t descriptor[Ext2TrimDescriptorBytes]{};
    Write32(descriptor, 12);
    Write32(descriptor + 4, 13);
    Write32(descriptor + 8, 14);
    uint8_t disk[Ext2TrimBitmapBytes]{0xff, 0xff};
    uint8_t cached[Ext2TrimBitmapBytes]{0xff, 0xff};
    Ext2TrimGroup group{};
    // Blocks 10-11 are leading backup copies, then bitmaps 12/13 and a 1-block table.
    assert(Ext2TrimReserveGroupMetadata(group, partition, 10, 12, 32, descriptor, disk, cached));
    assert(group.reservedCount == 4);
    assert(group.reserved[0].lba == 10 * Ext2TrimSectorsPerBlock &&
           group.reserved[0].sectors == 2 * Ext2TrimSectorsPerBlock);
    assert(group.reserved[3].lba == 14 * Ext2TrimSectorsPerBlock);
    Ext2TrimGroup noBackup{};
    assert(Ext2TrimReserveGroupMetadata(noBackup, partition, 12, 12, 32, descriptor, disk, cached));
    assert(noBackup.reservedCount == 3);
    disk[0] = 0xf7;   // inode bitmap block (bit 3) free on disk: refused
    Ext2TrimGroup refused{};
    assert(!Ext2TrimReserveGroupMetadata(refused, partition, 10, 12, 32, descriptor, disk, cached));
}

static void TestFreeCountsAgree()
{
    uint8_t descriptor[Ext2TrimDescriptorBytes]{};
    descriptor[Ext2TrimDescriptorFreeBlocksOffset] = 3;
    uint8_t disk[Ext2TrimBitmapBytes]{0x1f};
    uint8_t cached[Ext2TrimBitmapBytes]{0x1f};
    uint32_t freeBlocks = 0;
    assert(Ext2TrimFreeCountsAgree(descriptor, disk, cached, 8, freeBlocks) && freeBlocks == 3);
    cached[0] = 0x3f;
    assert(!Ext2TrimFreeCountsAgree(descriptor, disk, cached, 8, freeBlocks));
    // Padding bits beyond the group's real length are ignored.
    cached[0] = 0x1f;
    cached[1] = 0x00;
    assert(Ext2TrimFreeCountsAgree(descriptor, disk, cached, 8, freeBlocks));
}

static void TestBlocksInGroupAndRunToRange()
{
    LargeExt2Geometry geometry{};
    assert(LargeExt2GeometryMake(3 * 32768 + 16, geometry));
    assert(Ext2TrimBlocksInGroup(geometry, 0) == Ext2TrimBlocksPerGroup);
    assert(Ext2TrimBlocksInGroup(geometry, 3) == 16);
    const TrimRange range = Ext2TrimRunToRange({2048, 0}, 2, 5, 7);
    assert(range.lba == 2048 + (2ull * Ext2TrimBlocksPerGroup + 5) * Ext2TrimSectorsPerBlock);
    assert(range.sectors == 7 * Ext2TrimSectorsPerBlock);
}

static void TestEmitGroupRuns()
{
    const TrimRange partition{0, 4 * Ext2TrimBlocksPerGroup * Ext2TrimSectorsPerBlock};
    uint8_t bitmap[Ext2TrimBitmapBytes]{0x03};   // blocks 0-1 used, rest free
    Ext2TrimGroup plan{};
    plan.reserved[0] = {0, 2 * Ext2TrimSectorsPerBlock};
    plan.reservedCount = 1;
    uint32_t emitted = 0;
    auto count = [&](TrimRange) { ++emitted; return true; };
    assert(Ext2TrimEmitGroupRuns(partition, plan, 0, 64, 4, bitmap, count) == Ext2TrimScanResult::Ok);
    assert(emitted == 1);
    auto refuse = [](TrimRange) { return false; };
    assert(Ext2TrimEmitGroupRuns(partition, plan, 0, 64, 4, bitmap, refuse) == Ext2TrimScanResult::Cancelled);
    // A free run overlapping a reserved extent must be reported Invalid, not emitted.
    bitmap[0] = 0;
    emitted = 0;
    assert(Ext2TrimEmitGroupRuns(partition, plan, 0, 64, 4, bitmap, count) == Ext2TrimScanResult::Invalid);
    assert(emitted == 0);
}

static void TestPayloadHelpers()
{
    const TrimRange partition{0, 1 << 20};
    const TrimRange ranges[] = {{16, 8}, {32, 8}};
    assert(TrimPlanOrderedAndAllowed(ranges, 2, partition, nullptr, 0));
    const TrimRange overlapping[] = {{16, 24}, {32, 8}};
    assert(!TrimPlanOrderedAndAllowed(overlapping, 2, partition, nullptr, 0));
    const TrimRange reserved[] = {{36, 1}};
    assert(!TrimPlanOrderedAndAllowed(ranges, 2, partition, reserved, 1));
    assert(TrimPlanOrderedAndAllowed(nullptr, 0, partition, nullptr, 0));

    uint8_t scratch[2 * TrimPayloadBlockBytes];
    memset(scratch, 0xaa, sizeof(scratch));
    TrimPadPayload(scratch, 3, 1);
    assert(scratch[3 * TrimEntryBytes - 1] == 0xaa);
    assert(scratch[3 * TrimEntryBytes] == 0 && scratch[TrimPayloadBlockBytes - 1] == 0);
    assert(scratch[TrimPayloadBlockBytes] == 0xaa);   // later blocks untouched
}

int main()
{
    TestBlocksAllocatedInBoth();
    TestReserveExtent();
    TestGroupInputsValid();
    TestReserveGroupMetadata();
    TestFreeCountsAgree();
    TestBlocksInGroupAndRunToRange();
    TestEmitGroupRuns();
    TestPayloadHelpers();
    return 0;
}
