#include <cassert>
#include <cstdlib>
#include <cstring>
#include <string>
#include "boot_stick_inventory.h"
#include "../../../tools/rtx_stick_browse.h"

static void TestInventory()
{
    brook::StrictGptHeader table{};
    table.firstUsable = 34;
    table.lastUsable = 9999;
    const uint8_t type[] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                            0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
    uint8_t entry[128]{};
    brook::BootStickGptEntry row{};
    assert(!brook::BootStickDecodeGptEntry(table, entry, 1, true, row));
    std::memcpy(entry, type, sizeof(type));
    assert(!brook::BootStickDecodeGptEntry(table, entry, 1, true, row));
    entry[33] = 8;                 // 2048
    entry[41] = 16;                // 4096
    unsigned i = 56;
    for (char c : std::string("BROOK_RTX")) {
        entry[i] = uint8_t(c);
        i += 2;
    }
    assert(brook::BootStickDecodeGptEntry(table, entry, 1, true, row));
    assert(row.loaderVolume && row.number == 1 && row.first == 2048 && row.last == 4096);
    assert(!std::strcmp(row.type, "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"));
    assert(!std::strcmp(row.name, "BROOK_RTX"));
    entry[57] = 1;
    assert(brook::BootStickDecodeGptEntry(table, entry, 8, false, row) && row.name[0] == '?');
}

static std::string Output(int fd)
{
    char buffer[256];
    assert(lseek(fd, 0, SEEK_SET) == 0);
    const auto count = read(fd, buffer, sizeof(buffer));
    assert(count >= 0);
    return {buffer, size_t(count)};
}

static void TestBrowse()
{
    char tmp[] = "/tmp/brook-browse-XXXXXX";
    assert(mkdtemp(tmp));
    const int root = open(tmp, O_RDONLY | O_DIRECTORY);
    assert(root >= 0 && mkdirat(root, "BG3", 0700) == 0);
    assert(symlinkat("BG3", root, "alias") == 0);
    assert(symlinkat("/etc/passwd", root, "BG3/link") == 0);
    const int file = openat(root, "BG3/Saved data", O_CREAT | O_WRONLY, 0600);
    const char data[] = {0, 'a', '\n', char(255)};
    assert(file >= 0 && write(file, data, sizeof(data)) == sizeof(data));
    close(file);
    const int output = openat(root, "out", O_CREAT | O_RDWR, 0600);
    assert(output >= 0);

    volatile sig_atomic_t interrupted = 0;
    assert(RtxBrowseFile(RtxBrowseOpen(root, "/BG3/Saved data", 0), output, &interrupted) == 0);
    assert(Output(output) == std::string(data, sizeof(data)));
    assert(lseek(output, 0, SEEK_SET) == 0 && ftruncate(output, 0) == 0);
    assert(RtxBrowseDirectory(RtxBrowseOpen(root, "/BG3/", 1), output, &interrupted) == 0);
    const auto listing = Output(output);
    assert(listing.find("Saved data\n") != std::string::npos && listing.find("link\n") != std::string::npos);
    assert(RtxBrowseFile(RtxBrowseOpen(root, "/BG3", 0), output, &interrupted) < 0);
    for (const char* path : {"../out", "/BG3/../out", "BG3//Saved data", "BG3/./Saved data",
                             "alias/Saved data", "BG3/link", "BG3/back\\slash", "BG3/bad\nname"}) {
        assert(RtxBrowseOpen(root, path, 0) < 0);
    }
    interrupted = 1;
    assert(RtxBrowseFile(RtxBrowseOpen(root, "/BG3/Saved data", 0), output, &interrupted) < 0 && errno == EINTR);
    close(output);
    for (const char* path : {"out", "BG3/Saved data", "BG3/link", "alias"}) assert(unlinkat(root, path, 0) == 0);
    assert(unlinkat(root, "BG3", AT_REMOVEDIR) == 0);
    close(root);
    assert(rmdir(tmp) == 0);
}

int main()
{
    TestInventory();
    TestBrowse();
}
