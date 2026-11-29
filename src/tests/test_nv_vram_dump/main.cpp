// Read-only scanout / VRAM dump helpers (nv_vram_dump.h): argument parsing, row and range
// checks, the header line, FNV-1a, row packing from a pitched surface and the JSON writer.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "nv_vram_dump.h"

using namespace brook::nvdump;

static const char* Scan(const char* s, ScanoutArgs* a) { *a = ScanoutArgs{}; return ParseScanoutArgs(s, a); }
static const char* Vram(const char* s, VramArgs* a) { *a = VramArgs{}; return ParseVramArgs(s, a); }

static void TestHash() {
    assert(Fnv1a("", 0) == 0xcbf29ce484222325ull);
    assert(Fnv1a("a", 1) == 0xaf63dc4c8601ec8cull);
    assert(Fnv1a("foobar", 6) == 0x85944171f73967e8ull);
    Fnv1a64 f; f.Add("foo", 3); f.Add("bar", 3); assert(f.h == 0x85944171f73967e8ull);
}

static void TestNumbers() {
    uint64_t v;
    assert(ParseU64("0", &v) && v == 0);
    assert(ParseU64("2200000", &v) && v == 2200000);
    assert(ParseU64("0x2200000", &v) && v == 0x2200000);
    assert(ParseU64("0XaBc", &v) && v == 0xabc);
    assert(ParseU64("18446744073709551615", &v) && v == ~0ull);
    assert(!ParseU64("18446744073709551616", &v));
    assert(!ParseU64("0x", &v) && !ParseU64("", &v) && !ParseU64("12a", &v) && !ParseU64("-1", &v));
    uint32_t u; assert(!ParseU32("4294967296", &u) && ParseU32("4294967295", &u) && u == 0xffffffffu);
}

static void TestScanoutArgs() {
    ScanoutArgs a;
    assert(!Scan(" 0 /tmp/f", &a) && a.head == 0 && a.front && !a.rows && !strcmp(a.path, "/tmp/f"));
    assert(!Scan("1 front /data/home/x.bin", &a) && a.head == 1 && a.front);
    assert(!Scan("1 slot 2 /tmp/f", &a) && !a.front && a.slot == 2);
    assert(!Scan("0 rows 100 200 slot 0 /tmp/f", &a) && a.rows && a.y0 == 100 && a.y1 == 200 && !a.front && a.slot == 0);
    assert(!Scan("0 front rows 0x10 0x20 /tmp/f", &a) && a.y0 == 16 && a.y1 == 32);
    assert(Scan("", &a) && Scan("x /tmp/f", &a));
    assert(!strcmp(Scan("2 /tmp/f", &a), "head out of range (0..1)"));
    assert(!strcmp(Scan("0 slot 3 /tmp/f", &a), "slot out of range (0..2)"));
    assert(Scan("0 slot /tmp/f", &a));
    assert(Scan("0 front slot 1 /tmp/f", &a));
    assert(Scan("0 rows 1 /tmp/f", &a));
    assert(Scan("0 rows 1 2 rows 3 4 /tmp/f", &a));
    assert(!strcmp(Scan("0 front", &a), "expected <path>"));
    assert(!strcmp(Scan("0 /tmp/f front", &a), "the path must be the last argument"));
    assert(!strcmp(Scan("0 bogus /tmp/f", &a), "unexpected argument"));
    assert(Scan("0 /tmp/a\"b", &a) && Scan("0 /tmp/a\\b", &a) && Scan("0 /", &a));
    std::string longPath = "0 /" + std::string(300, 'a');
    assert(!strcmp(Scan(longPath.c_str(), &a), "argument too long"));
    std::string okPath = "0 /" + std::string(190, 'a');
    assert(!Scan(okPath.c_str(), &a) && strlen(a.path) == 191);
}

static void TestRows() {
    ScanoutArgs a; uint32_t y0 = 9, y1 = 9;
    assert(!Scan("0 /tmp/f", &a) && !ResolveRows(a, 2160, &y0, &y1) && y0 == 0 && y1 == 2160);
    assert(ResolveRows(a, 0, &y0, &y1));
    assert(!Scan("0 rows 2159 2160 /tmp/f", &a) && !ResolveRows(a, 2160, &y0, &y1) && y0 == 2159 && y1 == 2160);
    assert(!Scan("0 rows 0 2161 /tmp/f", &a) && ResolveRows(a, 2160, &y0, &y1));
    assert(!Scan("0 rows 5 5 /tmp/f", &a) && ResolveRows(a, 2160, &y0, &y1));
    assert(!Scan("0 rows 6 5 /tmp/f", &a) && ResolveRows(a, 2160, &y0, &y1));
}

static void TestVramArgs() {
    VramArgs a;
    assert(!Vram(" 0x2200000 0x1000 /tmp/v", &a) && a.offset == 0x2200000 && a.bytes == 0x1000 && !strcmp(a.path, "/tmp/v"));
    assert(!Vram("0 67108864 /tmp/v", &a));
    assert(!strcmp(Vram("0 67108868 /tmp/v", &a), "at most 64 MiB per call"));
    assert(!strcmp(Vram("2 4 /tmp/v", &a), "offset and bytes must be 4-byte aligned"));
    assert(!strcmp(Vram("4 6 /tmp/v", &a), "offset and bytes must be 4-byte aligned"));
    assert(!strcmp(Vram("0 0 /tmp/v", &a), "bytes must be non-zero"));
    assert(Vram("0 4", &a) && Vram("0", &a) && Vram("", &a) && Vram("0 4 tmp", &a));
    assert(!strcmp(Vram("0 4 /tmp/v extra", &a), "the path must be the last argument"));
    const uint64_t vram = 8ull << 30;
    assert(!CheckVramRange(0, 4, vram) && !CheckVramRange(vram - 4, 4, vram) && !CheckVramRange(vram - (64ull << 20), 64ull << 20, vram));
    assert(CheckVramRange(vram - 4, 8, vram) && CheckVramRange(vram, 4, vram) && CheckVramRange(~0ull - 3, 4, vram));
    assert(CheckVramRange(0, 4, 0));
}

static void TestHeader() {
    ScanoutHeader h; h.head = 0; h.slot = 1; h.vram = 0x2200000; h.width = 3840; h.height = 2160; h.pitch = 15360;
    h.y0 = 0; h.y1 = 2160; h.ns = 123456789; h.front = 1; h.armed = -1; h.retired = 0;
    char b[kHeaderMax];
    const uint32_t n = FormatHeader(b, sizeof(b), h);
    const char* want = "BROOKSCANOUT1 head=0 slot=1 vram=0x2200000 width=3840 height=2160 pitch=15360 y0=0 y1=2160 "
                       "format=XRGB8888 ns=123456789 front=1 armed=-1 retired=0 torn=0 data=33177600\n";
    assert(n == strlen(want) && !strcmp(b, want));
    // worst case fits
    h.head = 1; h.slot = 2; h.vram = ~0ull; h.width = h.height = h.pitch = h.y1 = 0xffffffffu; h.y0 = 0; h.ns = ~0ull;
    h.front = h.armed = h.retired = -128; h.torn = true;
    assert(FormatHeader(b, sizeof(b), h) && strstr(b, " torn=1 ") && strstr(b, "armed=-128"));
    char tiny[40]; assert(FormatHeader(tiny, sizeof(tiny), h) == 0);
}

static void TestPack() {
    // pitched surface: pitch 7 px, width 5 (odd: head, 64-bit body, tail), rows offset by one
    // word so both 8-byte alignments of the row start are exercised.
    alignas(8) uint32_t surf[1 + 7 * 6];
    for (uint32_t i = 0; i < sizeof(surf) / 4; ++i) surf[i] = 0xff000000u | i;
    std::vector<uint32_t> copy(surf, surf + sizeof(surf) / 4);
    for (uint32_t shift = 0; shift < 2; ++shift) {
        const volatile uint32_t* base = surf + shift;
        uint32_t out[5 * 4];
        memset(out, 0xee, sizeof(out));
        PackRows(out, base, 7, 5, 1, 5);
        for (uint32_t y = 1; y < 5; ++y) for (uint32_t x = 0; x < 5; ++x) assert(out[(y - 1) * 5 + x] == surf[shift + y * 7 + x]);
        for (uint32_t w = 1; w <= 7; ++w) {   // every width, both alignments, nothing past the row
            uint32_t row[8]; memset(row, 0xee, sizeof(row));
            PackRow(row, base + 7, w);
            for (uint32_t x = 0; x < w; ++x) assert(row[x] == surf[shift + 7 + x]);
            assert(row[w] == 0xeeeeeeeeu);
        }
    }
    assert(std::vector<uint32_t>(surf, surf + sizeof(surf) / 4) == copy);   // source untouched
}

static void TestJson() {
    char b[256];
    Json j(b, sizeof(b), "nv_disp", "dump");
    j.kb("ok", true); j.kd("bytes", 33177600); j.ki("armed", -1); j.kh("fnv1a64", 0xabcdef); j.ks("path", "/tmp/f"); j.End();
    assert(!strcmp(b, "{\"nv_disp\":\"dump\",\"ok\":true,\"bytes\":33177600,\"armed\":-1,\"fnv1a64\":\"0xabcdef\",\"path\":\"/tmp/f\"}\n"));
    assert(!j.over);
    char s[16]; Json t(s, sizeof(s), "nv_gsp", "vram dump"); t.End();
    assert(t.over && strlen(s) == 15);
    char z[24]; Text x(z, sizeof(z)); x.sdec(INT64_MIN); assert(!strcmp(z, "-9223372036854775808"));
}

int main() {
    TestHash(); TestNumbers(); TestScanoutArgs(); TestRows(); TestVramArgs(); TestHeader(); TestPack(); TestJson();
    std::printf("test_nv_vram_dump: ok\n");
    return 0;
}
