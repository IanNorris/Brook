// The PCI formatter's register read (hw_inventory_ecam_read.h): legacy space, the mapped ECAM page,
// and the page edge. A read past the page must give all ones, never the dword that follows the page.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "hw_inventory_ecam_read.h"

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "CHECK failed %s:%d %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

using namespace brook;

int main() {
    constexpr uint32_t PageDwords = HwEcamPageBytes / 4;
    // Dword i holds 0x1000 + i, so a read from the wrong index shows. The guard dword after the page
    // is what an unchecked read past the page would return.
    static uint32_t page[PageDwords + 1];
    for (uint32_t i = 0; i < PageDwords; ++i) page[i] = 0x1000 + i;
    page[PageDwords] = 0x12345678u;
    const volatile uint32_t* window = page;

    unsigned legacyCalls = 0;
    const auto legacy = [&](uint16_t offset) { ++legacyCalls; return 0x40000000u + offset; };

    // Legacy space reads the configuration port, whatever the function's extended flag says.
    CHECK(HwReadConfigDword(0x04, false, window, legacy) == 0x40000004u);
    CHECK(HwReadConfigDword(0x04, true, window, legacy) == 0x40000004u);
    CHECK(legacyCalls == 2);

    // Extended space of an extended function comes from the mapped page.
    CHECK(HwReadConfigDword(0x100, true, window, legacy) == 0x1000 + 0x40);
    CHECK(HwReadConfigDword(0xffc, true, window, legacy) == 0x1000 + 0x3ff);
    CHECK(legacyCalls == 2);

    // The page edge: a capability at 0xff8 asks for the dword at 0x1000, which does not exist.
    CHECK(HwReadConfigDword(0x1000, true, window, legacy) == HwUnreadableRegister);
    CHECK(HwReadConfigDword(0xfff8, true, window, legacy) == HwUnreadableRegister);
    CHECK(legacyCalls == 2);

    // A function without extended space reads all ones there, and never the page.
    CHECK(HwReadConfigDword(0x100, false, window, legacy) == HwUnreadableRegister);
    CHECK(HwReadConfigDword(0xffc, false, window, legacy) == HwUnreadableRegister);
    CHECK(legacyCalls == 2);

    std::puts("test_hw_inventory_ecam_read: ok");
    return 0;
}
