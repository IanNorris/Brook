#include "../../kernel/src/generic_storage_boot.h"
#include "../../kernel/src/generic_data_check.h"
#include "../../kernel/src/generic_fsck_stall_test.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace brook;
using namespace brook::install_boot;
constexpr uint64_t Sectors = 512;
constexpr uintptr_t Parent = 3;
uint8_t disk[Sectors][512]{};

void Put32(uint8_t* target, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) target[i] = uint8_t(value >> (i * 8));
}

void Header(uint8_t* header, bool backup, uint32_t entriesCrc) {
    memcpy(header, "EFI PART", 8);
    Put32(header + 8, 0x10000);
    Put32(header + 12, 92);
    Put32(header + 24, backup ? Sectors - 1 : 1);
    Put32(header + 32, backup ? 1 : Sectors - 1);
    Put32(header + 40, 34);
    Put32(header + 48, Sectors - 34);
    header[56] = 1;
    Put32(header + 72, backup ? Sectors - 33 : 2);
    Put32(header + 80, 128);
    Put32(header + 84, 128);
    Put32(header + 88, entriesCrc);
    Put32(header + 16, StrictCrc32(header, 92, true));
}

void Setup() {
    auto* mbr = disk[0];
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    mbr[450] = 0xee;
    Put32(mbr + 454, 1);
    Put32(mbr + 458, Sectors - 1);
    auto* esp = disk[2];
    memcpy(esp, EfiSystemType.bytes, 16);
    esp[16] = 1;
    Put32(esp + 32, 40);
    Put32(esp + 40, 79);
    auto* data = esp + 128;
    data[0] = 0xa3;
    data[16] = 2;
    Put32(data + 32, 100);
    Put32(data + 40, 159);
    memcpy(disk[Sectors - 33], esp, GenericSataInventory::TableBytes);
    const auto crc = StrictCrc32(esp, GenericSataInventory::TableBytes);
    Header(disk[1], false, crc);
    Header(disk[Sectors - 1], true, crc);
    auto* bpb = disk[40];
    bpb[0] = 0xeb;
    bpb[12] = 2;
    bpb[13] = 1;
    bpb[14] = 1;
    bpb[16] = 2;
    bpb[19] = 40;
    bpb[21] = 0xf8;
    bpb[510] = 0x55;
    bpb[511] = 0xaa;
    auto* sb = disk[102];
    Put32(sb + 4, 30);
    sb[56] = 0x53;
    sb[57] = 0xef;
    memcpy(sb + 120, "BROOK_DATA", 10);
}

void CheckGenericDataPreflight() {
    uint8_t sb[1024]{};
    constexpr uint32_t blocks = 8192;
    constexpr uint64_t bytes = uint64_t(blocks) * 4096;
    Put32(sb, 4096); // inodes
    Put32(sb + 4, blocks);
    Put32(sb + 24, 2);
    Put32(sb + 28, 2);
    Put32(sb + 32, 32768);
    Put32(sb + 36, 32768);
    Put32(sb + 40, 4096);
    sb[56] = 0x53;
    sb[57] = 0xef;
    sb[58] = 1; // clean
    Put32(sb + 76, 1);
    Put32(sb + 84, 11);
    sb[88] = 128;
    Put32(sb + 96, 2);
    Put32(sb + 100, 3);
    sb[104] = 1;
    LargeExt2Geometry geometry{};
    assert(GenericDataCheckPreflight(sb, bytes, geometry) && geometry.blocks == blocks);
    sb[58] = 0; // dirty can still reach the read-only checker
    assert(GenericDataCheckPreflight(sb, bytes, geometry));
    assert(!GenericDataCheckPreflight(sb, bytes - 4096, geometry));
    sb[56] = 0;
    assert(!GenericDataCheckPreflight(sb, bytes, geometry));
}

static void CheckStallFixtureOptions() {
    assert(GenericFsckStallSeconds(nullptr, 0) == 0);
    assert(GenericFsckStallSeconds("1", 1) == 1);
    assert(GenericFsckStallSeconds("30", sizeof("30")) == 30);
    assert(GenericFsckStallSeconds("120", sizeof("120")) == 120);
    assert(GenericFsckStallSeconds("121", 3) == 0);
    assert(GenericFsckStallSeconds("0", 1) == 0);
    assert(GenericFsckStallSeconds("003", 3) == 0);
    assert(GenericFsckStallSeconds("-10", 3) == 0);
    assert(GenericFsckStallSeconds("30\n", 3) == 0);
    assert(GenericFsckStallSeconds("3\0x", 3) == 0);
    assert(GenericFsckStallSeconds("120\0x", 5) == 0);
}

int main() {
    CheckStallFixtureOptions();
    CheckGenericDataPreflight();
    assert(GenericDataCheckSucceeded(true, true, true, 1, 0));
    assert(!GenericDataCheckSucceeded(false, true, true, 1, 0));
    assert(!GenericDataCheckSucceeded(true, false, true, 1, 0));
    assert(!GenericDataCheckSucceeded(true, true, false, 1, 0));
    assert(!GenericDataCheckSucceeded(true, true, true, 2, 0));
    assert(!GenericDataCheckSucceeded(true, true, true, 1, 4 << 8));
    Setup();
    BootInstallStorage storage{BootInstallStorageVersion, sizeof(BootInstallStorage),
        BootInstallStorageSata, 40, 40, {1}, 512, 1, 0, 0, 31, 2, 0, {}};
    assert(GenericSataAnchorMatches(storage, 0, 0, 31, 2, 0));
    assert(!GenericSataAnchorMatches(storage, 1, 0, 31, 2, 0));
    assert(!GenericSataAnchorMatches(storage, 0, 0, 31, 1, 0));
    assert(!GenericSataAnchorMatches(storage, 0, 0, 31, 2, 1));
    BootInstallVolumes volumes{};
    volumes.version = BootInstallVolumesVersion;
    volumes.size = sizeof(volumes);
    volumes.flags = BootInstallVolumesEspAnchor;
    volumes.espStartLba = 40;
    volumes.espSectors = 40;
    volumes.espBlockSize = 512;
    volumes.espPartitionNumber = 1;
    volumes.espPartUuid[0] = 1;
    volumes.dataPartUuid[0] = 2;
    volumes.dataMatch = BootInstallDataMatch::PartUuid;
    BootInstallAccess access{};
    access.version = BootInstallAccessVersion;
    access.size = sizeof(access);
    assert(GenericSataVolumeHandoffMatches(storage, volumes, access));
    ++volumes.espSectors;
    assert(!GenericSataVolumeHandoffMatches(storage, volumes, access));
    --volumes.espSectors;

    static GenericSataInventory inventory;
    uint64_t failOffset = 0;
    const auto read = [&](uint64_t offset, void* out, uint32_t bytes) {
        assert(bytes && bytes <= GenericSataInventory::TableBytes);
        if (offset > sizeof(disk) || bytes > sizeof(disk) - offset || (failOffset && offset == failOffset))
            return false;
        memcpy(out, &disk[0][0] + offset, bytes);
        return true;
    };
    assert(inventory.Scan(Parent, Sectors, 512, read) && inventory.count == 2);
    assert(inventory.parts[0].filesystem == VolumeFilesystem::Fat);
    assert(inventory.parts[1].filesystem == VolumeFilesystem::Ext2);
    assert(!strcmp(inventory.parts[1].label, "BROOK_DATA"));
    VolumeResolution normal;
    RecoveryVolumeAdmission repair;
    assert(PrepareGenericInitialStorage(inventory, storage, false, 7, &volumes, &access, normal, repair)
           == ResolveError::None);
    assert(PrepareGenericInitialStorage(inventory, storage, false, 7, &volumes, nullptr, normal, repair)
           == ResolveError::BadConfig);
    assert(normal.CheckSpan({7, Parent, 2}, 0, 512, SpanOperation::Read) == SpanResult::Eligible);
    assert(normal.CheckSpan({7, Parent, 2}, 0, 512, SpanOperation::Write) == SpanResult::ReadOnly);
    assert(normal.Resolve(volumes, access.policy, 7, Parent + 1,
                          &inventory.disk, 1, inventory.parts, inventory.count) == ResolveError::BadEspAnchor);
    assert(PrepareGenericInitialStorage(inventory, storage, true, 8, nullptr, nullptr, normal, repair)
           == ResolveError::None);
    assert(repair.PartitionCount() == 1);
    assert(repair.CheckRead({8, Parent, 1}, 0, 512) == SpanResult::Eligible);
    assert(repair.CheckRead({8, Parent, 2}, 0, 512) != SpanResult::Eligible);
    ++storage.espSectors;
    assert(PrepareGenericInitialStorage(inventory, storage, true, 8, nullptr, nullptr, normal, repair)
           == ResolveError::BadEspAnchor);
    --storage.espSectors;
    disk[102][56] = 0;
    assert(inventory.Scan(Parent, Sectors, 512, read));
    assert(normal.Resolve(volumes, access.policy, 7, Parent,
                          &inventory.disk, 1, inventory.parts, inventory.count) != ResolveError::None);
    disk[102][56] = 0x53;
    disk[102][96] = 0x40; // extents are not ext2
    assert(inventory.Scan(Parent, Sectors, 512, read));
    assert(inventory.parts[1].filesystem == VolumeFilesystem::Other);
    disk[102][96] = 0;
    failOffset = 102 * 512;
    assert(!inventory.Scan(Parent, Sectors, 512, read) && inventory.count == 0);
    failOffset = 0;
    disk[Sectors - 33][128] ^= 1;
    assert(!inventory.Scan(Parent, Sectors, 512, read) && inventory.count == 0);
    assert(!inventory.Scan(Parent, Sectors, 4096, read));
    std::puts("firmware SATA storage bootstrap: ok");
}
