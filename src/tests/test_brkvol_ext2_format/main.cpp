// Formats sparse files with BrkvolExt2Format, then requires the classifier to
// admit them and (when available) `e2fsck -fn` to find no problems.
#include "brkvol_ext2_format.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace brook;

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

int main()
{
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
