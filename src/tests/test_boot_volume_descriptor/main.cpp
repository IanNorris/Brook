#include "../../bootloader/src/volume_key_descriptor.h"
#include "../../kernel/src/boot_volume_key.h"

#include <cassert>

using namespace brook;
using namespace brook::bootloader;

int main()
{
    constexpr uint64_t Page = 4096, Start = 0x700000;
    MemoryDescriptor map[6]{
        {0x400000, 2, MemoryType::BootloaderCode, 0},
        {Start, 3, MemoryType::BootData, 0},
        {0x800000, 2, MemoryType::Free, 0},
    };
    uint32_t count = 3;
    assert(!MarkVolumeKeyDescriptor(map, count, 4, Start + Page));
    assert(count == 3 && map[1].pageCount == 3);
    assert(MarkVolumeKeyDescriptor(map, count, 6, Start + Page));
    assert(count == 5 && map[1].physicalStart == Start && map[1].pageCount == 1);
    assert(map[2].type == MemoryType::Reserved && map[2]._reserved == BootMemoryVolumeKey);
    assert(map[3].physicalStart == Start + 2 * Page && map[3].pageCount == 1);
    assert(map[4].physicalStart == 0x800000 && map[4].type == MemoryType::Free);

    auto boot = BootProtocol{};
    boot.magic = BootProtocolMagic;
    boot.version = BootProtocolVersion;
    boot.memoryMap = map;
    boot.memoryMapCount = count;
    assert(BootVolumeReservedPage(&boot) == Start + Page);
    assert(!MarkVolumeKeyDescriptor(map, count, 6, Start));

    MemoryDescriptor conflict[4]{
        {Start, 3, MemoryType::BootData, 0}, {Start + Page, 1, MemoryType::Free, 0},
    };
    count = 2;
    assert(!MarkVolumeKeyDescriptor(conflict, count, 4, Start + Page));
    assert(!MarkVolumeKeyDescriptor(conflict, count, 4, Start + 1));
    conflict[0]._reserved = BootMemoryEfiRuntime;
    assert(!MarkVolumeKeyDescriptor(conflict, count, 4, Start));
    conflict[0]._reserved = 0;
    conflict[1].physicalStart = 0x800000;
    assert(MarkVolumeKeyDescriptor(conflict, count, 4, Start + 2 * Page));
    assert(count == 3 && conflict[0].pageCount == 2 && conflict[1].type == MemoryType::Reserved);
    assert(conflict[2].physicalStart == 0x800000);
}
