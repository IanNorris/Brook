// SMBIOS entry-point and structure parsing (platform/smbios_dmi.h, ported from
// work/dell-ostp-quirk).
#include "platform/smbios_dmi.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace brook;

static void Struct(std::vector<uint8_t>& t, std::vector<uint8_t> formatted, std::vector<const char*> strings) {
    t.insert(t.end(), formatted.begin(), formatted.end());
    for (auto* s : strings) { t.insert(t.end(), s, s + strlen(s)); t.push_back(0); }
    if (strings.empty()) t.push_back(0);
    t.push_back(0);
}

// A table shaped like the XPS 13 9343's: BIOS (type 0), system (1), board (2),
// a string-less structure, end (127). Dell pads strings with blanks.
static std::vector<uint8_t> DellTable(const char* product = "XPS 13 9343", const char* bios = "A15") {
    std::vector<uint8_t> t;
    Struct(t, {0, 0x18, 0, 0, 1, 2, 0, 0xf0, 3, 0x7f, 0x80, 0x98, 0x8b, 0x7f, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x0f, 0xff, 0xff},
           {"Dell Inc.", bios, "01/23/2018"});
    Struct(t, {1, 0x1b, 1, 0, 1, 2, 3, 4, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 6, 5, 6}, {"Dell Inc.   ", product, "  ", "SERIAL", "SKU", "Laptop"});
    Struct(t, {2, 0x0f, 2, 0, 1, 2, 3, 4, 5, 0, 0, 0, 0, 0, 0}, {"Dell Inc.", "0310JH", "A00", "BOARDSN", "asset"});
    Struct(t, {32, 0x0b, 3, 0, 0, 0, 0, 0, 0, 0, 0}, {});
    Struct(t, {127, 4, 4, 0}, {});
    return t;
}

static void Sum(uint8_t* p, size_t n, size_t at) { uint8_t s = 0; p[at] = 0; for (size_t i = 0; i < n; ++i) s = uint8_t(s + p[i]); p[at] = uint8_t(-s); }

static void TestEntryPoints() {
    uint8_t ep2[0x1f]{};
    memcpy(ep2, "_SM_", 4); ep2[5] = 0x1f; ep2[6] = 2; ep2[7] = 8;
    memcpy(ep2 + 0x10, "_DMI_", 5); ep2[0x16] = 0x34; ep2[0x17] = 0x12; // length 0x1234
    ep2[0x18] = 0x00; ep2[0x19] = 0xf0; ep2[0x1a] = 0x0e; ep2[0x1b] = 0x00; // 0x000ef000
    ep2[0x1c] = 5;
    Sum(ep2 + 0x10, 0x0f, 5); Sum(ep2, 0x1f, 4);
    SmbiosEntry e{};
    assert(SmbiosParseEntry(ep2, sizeof(ep2), e));
    assert(!e.is64 && e.major == 2 && e.minor == 8 && e.tableAddress == 0xef000 && e.tableBytes == 0x1234 && e.structureCount == 5);
    uint8_t bad[sizeof(ep2)]; memcpy(bad, ep2, sizeof(ep2)); bad[0x18] ^= 1;
    assert(!SmbiosParseEntry(bad, sizeof(bad), e)); // intermediate checksum
    memcpy(bad, ep2, sizeof(ep2)); bad[6] ^= 1;
    assert(!SmbiosParseEntry(bad, sizeof(bad), e)); // outer checksum
    assert(!SmbiosParseEntry(ep2, 0x10, e));        // truncated copy

    uint8_t ep3[0x18]{};
    memcpy(ep3, "_SM3_", 5); ep3[6] = 0x18; ep3[7] = 3; ep3[8] = 0; ep3[0x0c] = 0x00; ep3[0x0d] = 0x10; // 4096 bytes
    const uint64_t addr = 0x1234567000ull; memcpy(ep3 + 0x10, &addr, 8);
    Sum(ep3, 0x18, 5);
    assert(SmbiosParseEntry(ep3, sizeof(ep3), e));
    assert(e.is64 && e.major == 3 && e.tableAddress == addr && e.tableBytes == 4096 && !e.structureCount);
    ep3[0x11] ^= 0xff;
    assert(!SmbiosParseEntry(ep3, sizeof(ep3), e));
}

static void TestTable() {
    auto t = DellTable();
    DmiInfo d{};
    assert(SmbiosParseTable(t.data(), t.size(), 0, d) && d.valid);
    assert(!strcmp(d.sysVendor, "Dell Inc.") && !strcmp(d.productName, "XPS 13 9343"));
    assert(!strcmp(d.biosVendor, "Dell Inc.") && !strcmp(d.biosVersion, "A15") && !strcmp(d.biosDate, "01/23/2018"));
    assert(!strcmp(d.boardName, "0310JH") && !d.productVersion[0]); // "  " trims to empty
    // A declared count that stops before type 1 finds no system information.
    assert(!SmbiosParseTable(t.data(), t.size(), 1, d) && !d.valid);
    // Truncation inside the system structure's strings stops the walk safely.
    for (size_t cut = 4; cut < t.size(); ++cut) { DmiInfo x{}; (void)SmbiosParseTable(t.data(), cut, 0, x); }
    // A string index beyond the set yields an empty field, not a neighbour's.
    std::vector<uint8_t> u;
    Struct(u, {1, 0x08, 1, 0, 1, 7, 0, 0}, {"Vendor"});
    assert(SmbiosParseTable(u.data(), u.size(), 0, d) && !strcmp(d.sysVendor, "Vendor") && !d.productName[0]);
    // Non-printable bytes are replaced.
    std::vector<uint8_t> v;
    Struct(v, {1, 0x08, 1, 0, 1, 0, 0, 0}, {"Bad\x01Name"});
    assert(SmbiosParseTable(v.data(), v.size(), 0, d) && !strcmp(d.sysVendor, "Bad?Name"));
    // Length below the header size is malformed.
    std::vector<uint8_t> w = {1, 2, 0, 0, 0, 0};
    assert(!SmbiosParseTable(w.data(), w.size(), 0, d));
}

static void TestFieldMatch() {
    DmiInfo d{};
    auto t = DellTable("XPS 13 9343 ");             // trailing blank trims to the same product
    assert(SmbiosParseTable(t.data(), t.size(), 0, d) && DmiFieldIs(d.productName, "XPS 13 9343"));
    t = DellTable("XPS 13 93430");
    assert(SmbiosParseTable(t.data(), t.size(), 0, d) && !DmiFieldIs(d.productName, "XPS 13 9343"));
    assert(DmiFieldIs(d.productName, nullptr));        // null pattern: any
    uint32_t r = 0;
    assert(DmiDellBiosRevision("A09", r) && r == 9);
    assert(!DmiDellBiosRevision("A", r) && !DmiDellBiosRevision("B15", r) && !DmiDellBiosRevision("A1x", r));
}

int main() {
    TestEntryPoints();
    TestTable();
    TestFieldMatch();
    puts("test_smbios_dmi: ok");
}
