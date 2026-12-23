// Formats sparse files with BrkvolExt2Format, then requires the classifier to
// admit them and (when available) `e2fsck -fn` to find no problems.
#include "brkvol_ext2_format.h"
#include "reference/brkvol_ext2_format.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace brook;

// The C++ original, for the helper tests of inner functions the facade does not export.
namespace ref = brook::cpp_reference;

static void FormatOne(uint64_t bytes, uint32_t ipg, bool fsck)
{
    BrkvolExt2Layout layout{};
    assert(BrkvolExt2Plan(bytes, ipg, layout));
    assert(uint64_t(layout.blocks) * 4096 <= bytes);
    char path[] = "/tmp/brkvol-ext2-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    assert(ftruncate(fd, off_t(uint64_t(layout.blocks) * 4096)) == 0);
    // Pre-fill a stretch with noise: formatting must not rely on zeroed media.
    std::vector<uint8_t> noise(1 << 20);
    for (size_t i = 0; i < noise.size(); ++i) noise[i] = uint8_t(i * 2654435761u >> 13);
    assert(pwrite(fd, noise.data(), noise.size(), 0) == ssize_t(noise.size()));
    std::vector<uint8_t> scratch(48 * 4096);
    const uint8_t uuid[16] = {0x11, 0x22, 0x33, 0x44, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    uint64_t writes = 0;
    const int r = BrkvolExt2Format(layout, uuid, 1765500000u, scratch.data(), 48,
        [&](uint64_t block, uint32_t count, const uint8_t* data) {
            assert(block + count <= layout.blocks);
            ++writes;
            return pwrite(fd, data, size_t(count) * 4096, off_t(block * 4096)) == ssize_t(count) * 4096;
        });
    assert(r == 0 && writes);
    uint8_t sb[1024];
    assert(pread(fd, sb, sizeof sb, 1024) == 1024);
    LargeExt2Geometry g{};
    assert(LargeExt2ClassifyHeader(sb, sizeof sb, uint64_t(layout.blocks) * 4096, uuid, g) ==
           LargeExt2HeaderState::Clean);
    assert(g.groups == layout.groups);
    close(fd);
    if (fsck) {
        const std::string cmd = std::string("e2fsck -fn ") + path + " >/dev/null 2>&1";
        const int status = std::system(cmd.c_str());
        if (status != 0) {
            std::fprintf(stderr, "e2fsck failed for %llu bytes ipg %u: %s\n",
                         (unsigned long long)bytes, ipg, path);
            (void)!std::system((std::string("e2fsck -fn ") + path).c_str());
            assert(false);
        }
    }
    unlink(path);
}

static void TestLayoutAndStructures()
{
    using namespace ref::brkvol_ext2_detail;
    ref::BrkvolExt2Layout layout{};
    assert(ref::BrkvolExt2Plan(64 * ref::BrkvolExt2Block, 64, layout));
    std::vector<uint8_t> descriptor(ref::BrkvolExt2Block, 0xff);
    const uint32_t scratchBlocks = ScratchWorkingBlocks + layout.descriptorBlocks;
    assert(ValidateBrkvolLayout(layout, descriptor.data(), scratchBlocks));
    assert(!ValidateBrkvolLayout(layout, descriptor.data(), scratchBlocks - 1));
    assert(!ValidateBrkvolLayout(layout, nullptr, scratchBlocks));
    assert(!ValidateBrkvolLayout({64, 1, 10, 1, 1}, descriptor.data(), scratchBlocks));
    assert(!ValidateBrkvolLayout({64, 2, UINT32_MAX, 1, 1}, descriptor.data(), scratchBlocks));

    // Superblock + GDT, two bitmaps, two inode-table blocks and two directories.
    assert(BuildGroupDescriptorTable(layout, descriptor.data()) == 56);
    assert(LargeExt2Read32(descriptor.data()) == 2);
    assert(LargeExt2Read32(descriptor.data() + 4) == 3);
    assert(LargeExt2Read32(descriptor.data() + 8) == 4);
    assert(LargeExt2Read16(descriptor.data() + 12) == 56);
    assert(LargeExt2Read16(descriptor.data() + 14) == 53);
    assert(LargeExt2Read16(descriptor.data() + 16) == 2 && descriptor.back() == 0);
    uint8_t sb[SuperblockBytes];
    const uint8_t uuid[16] = {1};
    BuildSuperblock(layout, uuid, 1234, 56, sb);
    LargeExt2Geometry geometry{};
    assert(LargeExt2ClassifyHeader(sb, sizeof sb, 64 * ref::BrkvolExt2Block, uuid, geometry) ==
           LargeExt2HeaderState::Clean);
    assert(LargeExt2Read32(sb + 12) == 56 && LargeExt2Read32(sb + 64) == 1234);

    std::vector<uint8_t> scratch(ScratchWorkingBlocks * ref::BrkvolExt2Block);
    ref::BrkvolExt2Layout multi{};
    assert(ref::BrkvolExt2Plan((3 * BlocksPerGroup + 300) * uint64_t(ref::BrkvolExt2Block), 64, multi));
    uint32_t backupWrites = 0;
    auto backup = [&](uint64_t block, uint32_t count, const uint8_t* data) {
        assert(count == 1 && block == BlocksPerGroup + backupWrites);
        if (backupWrites++ == 0) assert(LargeExt2Read16(data + 90) == 1);
        else assert(data == descriptor.data());
        return true;
    };
    assert(WriteGroupSuperblock(multi, 1, Group(multi, 1), sb, descriptor.data(), scratch.data(), backup));
    assert(WriteGroupSuperblock(multi, 2, Group(multi, 2), sb, descriptor.data(), scratch.data(), backup));
    assert(backupWrites == 2);

    uint32_t bitmapWrites = 0;
    const GroupPlan group = Group(multi, 3);
    auto bitmap = [&](uint64_t block, uint32_t count, const uint8_t* data) {
        assert(count == 1);
        if (bitmapWrites++ == 0) {
            assert(block == group.blockBitmap && data[0] == 0x3f);
            assert(data[37] == 0xf0 && data[38] == 0xff); // tail ends at bit 300
        } else {
            assert(block == group.inodeBitmap && data[0] == 0 && data[7] == 0 && data[8] == 0xff);
        }
        return true;
    };
    assert(WriteGroupBitmaps(multi, 3, group, scratch.data(), bitmap));
    assert(bitmapWrites == 2);
}

static void TestDirectoryStructures()
{
    using namespace ref::brkvol_ext2_detail;
    ref::BrkvolExt2Layout layout{};
    assert(ref::BrkvolExt2Plan(64 * ref::BrkvolExt2Block, 1024, layout));
    std::vector<uint8_t> scratch(ScratchWorkingBlocks * ref::BrkvolExt2Block, 0xff);
    const DirectoryBlocks directories{36, 37};
    InitializeDirectoryInode(scratch.data(), 040700, 2, 1234, directories.lostFound);
    assert(LargeExt2Read16(scratch.data()) == 040700);
    assert(LargeExt2Read32(scratch.data() + 12) == 1234);
    assert(LargeExt2Read32(scratch.data() + 40) == directories.lostFound);

    uint32_t chunks = 0;
    auto inodeTable = [&](uint64_t block, uint32_t count, const uint8_t* data) {
        assert(count == ScratchWorkingBlocks && block == 4 + chunks * ScratchWorkingBlocks);
        if (chunks++ == 0) {
            assert(LargeExt2Read32(data + InodeBytes + 40) == directories.root);
            assert(LargeExt2Read32(data + 10 * InodeBytes + 40) == directories.lostFound);
        } else {
            assert(std::all_of(data, data + count * ref::BrkvolExt2Block, [](uint8_t byte) { return byte == 0; }));
        }
        return true;
    };
    assert(WriteGroupInodeTable(layout, 0, Group(layout, 0), directories, 1234, scratch.data(), inodeTable));
    assert(chunks == 2);

    uint32_t dirWrites = 0;
    auto dir = [&](uint64_t block, uint32_t count, const uint8_t* data) {
        assert(count == 1 && block == directories.root + dirWrites);
        assert(LargeExt2Read32(data) == (dirWrites++ == 0 ? RootInode : LostFoundInode));
        assert(LargeExt2Read32(data + ShortDirentBytes) == RootInode);
        return true;
    };
    assert(WriteRootDirectories(directories, scratch.data(), dir));
    assert(dirWrites == 2);
}

static void TestMutableFormatterWriter()
{
    using ref::brkvol_ext2_detail::ScratchWorkingBlocks;
    BrkvolExt2Layout layout{};
    assert(BrkvolExt2Plan(64 * BrkvolExt2Block, 32, layout));
    const uint32_t scratchBlocks = ScratchWorkingBlocks + layout.descriptorBlocks;
    std::vector<uint8_t> scratch(scratchBlocks * BrkvolExt2Block);
    const uint8_t uuid[16] = {1};
    uint32_t writes = 0;
    auto write = [&](uint64_t block, uint32_t count, uint8_t* bytes) {
        assert(bytes && count && block + count <= layout.blocks);
        ++writes;
        return true;
    };
    assert(BrkvolExt2Format(layout, uuid, 0, scratch.data(), scratchBlocks, write) == 0);
    assert(writes == 7);
}

int main()
{
    TestLayoutAndStructures();
    TestDirectoryStructures();
    TestMutableFormatterWriter();
    const bool fsck = std::system("command -v e2fsck >/dev/null 2>&1") == 0;
    BrkvolExt2Layout l{};
    assert(!BrkvolExt2Plan(4096 * 10, 256, l));
    assert(!BrkvolExt2Plan(64ull << 20, 100, l)); // ipg not a multiple of 32
    FormatOne(64ull << 20, 256, fsck);              // one partial group (QEMU payload size)
    FormatOne((128ull << 20) + 4096 * 300, 256, fsck); // tail group kept
    FormatOne((128ull << 20) + 4096 * 100, 256, fsck); // tiny tail dropped
    FormatOne(3ull << 30, 512, fsck);               // 24 groups, backups at 1,3,5,7,9
    // Lexar P4 data area: ~511 GB less the 16 MiB header area, all 4096
    // groups' worth of planning (formatting it would write ~130 MB; plan only).
    assert(BrkvolExt2Plan(548687904768ull - (16ull << 20), 256, l));
    assert(l.groups <= 4096 && l.descriptorBlocks <= 32);
    std::printf("test_brkvol_ext2_format: ok (e2fsck %s)\n", fsck ? "used" : "absent");
}
