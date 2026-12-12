// Seal map for the USB system disk: on a Lexar-like GPT only P1 (boot), P2
// (BROOK_SYSTEM) and the exactly-identified P4 stay outside the seals.
#include "usb_disk_seal_map.h"
#include "block_read_only_seals.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace brook;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static constexpr uint64_t Sectors = 3907029168ull;          // 2 TB Lexar
static constexpr uint64_t P1First = 2048, P1Last = 2048 + 1343ull * 2048 - 1;
static constexpr uint64_t P2First = 1344ull * 2048, P2Last = 478ull * 2097152 - 2049;
static constexpr uint64_t P3First = 478ull * 2097152, P3Last = 1498652082176ull / 512 - 2049;
static constexpr uint64_t P4First = 1498652082176ull / 512, P4Last = Sectors - 34 - 2048;

static const uint8_t Esp[16] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
static const uint8_t Linux[16] = {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};

struct Layout {
    StrictGptHeader header{};
    std::vector<uint8_t> entries = std::vector<uint8_t>(128 * 128);
    void Set(unsigned index, const uint8_t* type, uint64_t first, uint64_t last) {
        uint8_t* e = entries.data() + index * 128;
        std::memcpy(e, type, 16);
        for (int i = 0; i < 16; ++i) e[16 + i] = uint8_t(index * 16 + i + 1);
        for (int i = 0; i < 8; ++i) { e[32 + i] = uint8_t(first >> (8 * i)); e[40 + i] = uint8_t(last >> (8 * i)); }
    }
    Layout() {
        header.count = 128; header.entrySize = 128; header.firstUsable = 34; header.lastUsable = Sectors - 34;
        header.entriesLba = 2; header.current = 1; header.alternate = Sectors - 1;
        Set(0, Esp, P1First, P1Last);
        Set(1, Linux, P2First, P2Last);
        Set(2, kGptBasicDataType, P3First, P3Last);      // NTFS "Backup"
        Set(3, kGptBasicDataType, P4First, P4Last);      // RAW encryption target
    }
    UsbDiskSealMap Plan() const { return UsbDiskPlanSeals(header, entries.data(), Sectors, kRtxEncryptionTargetStartByte); }
};

static bool Sealed(const UsbDiskSealMap& m, uint64_t lba, uint64_t count = 1) { return UsbDiskRangeSealed(m, lba * 512, count * 512); }

int main() {
    {   // The RTX layout: P4 found, writable ranges are exactly P1, P2, P4.
        Layout layout;
        const auto map = layout.Plan();
        CHECK(map.valid);
        CHECK(map.targetEntry == 4);
        CHECK(map.boot.start == P1First * 512 && map.system.start == P2First * 512 && map.target.start == 1498652082176ull);
        CHECK(Sealed(map, 0));                      // protective MBR
        CHECK(Sealed(map, 1));                      // primary header
        CHECK(Sealed(map, 2, 32));                  // primary entries
        CHECK(Sealed(map, P1First - 1));
        CHECK(!Sealed(map, P1First, P1Last - P1First + 1));
        CHECK(!Sealed(map, P2First, P2Last - P2First + 1));
        CHECK(Sealed(map, P2Last + 1));             // gap before P3
        CHECK(Sealed(map, P3First));
        CHECK(Sealed(map, P3First + 12345678, 8));
        CHECK(Sealed(map, P3Last));
        CHECK(Sealed(map, P3Last + 1));             // gap before P4
        CHECK(!Sealed(map, P4First, P4Last - P4First + 1));
        CHECK(Sealed(map, P4First - 1, 2));         // straddling into P4 is refused
        CHECK(Sealed(map, P4Last, 2));              // straddling out of P4 is refused
        CHECK(Sealed(map, Sectors - 33, 32));       // backup entries
        CHECK(Sealed(map, Sectors - 1));            // backup header
        CHECK(map.sealedCount == 3);          // before P1, P2 end..P4 (gap+P3+gap), after P4
        // Every byte is either open (P1, P2, P4) or sealed.
        uint64_t covered = map.boot.length + map.system.length + map.target.length;
        for (uint32_t i = 0; i < map.sealedCount; ++i) covered += map.sealed[i].length;
        CHECK(covered == Sectors * 512);

        // Installed into the block layer for a parent device, same answers.
        BlockReadOnlySeals seals;
        BlockReadOnlySeal requested[UsbDiskSealMap::MaxSealed];
        for (uint32_t i = 0; i < map.sealedCount; ++i) requested[i] = {0x1000, map.sealed[i].start, map.sealed[i].length};
        CHECK(seals.Install(requested, map.sealedCount));
        CHECK(seals.AllowWrite(0x1000, P4First * 512, 1 << 20));
        CHECK(seals.AllowWrite(0x1000, P2First * 512 + 4096, 4096));
        CHECK(seals.AllowWrite(0x1000, P1First * 512, 4096));
        CHECK(!seals.AllowWrite(0x1000, P3First * 512 + 4096, 4096));
        CHECK(!seals.AllowWrite(0x1000, 512, 512));
        CHECK(!seals.AllowWrite(0x1000, (Sectors - 1) * 512, 512));
        CHECK(seals.AllowWrite(0x2000, P3First * 512, 4096));   // other devices unaffected
        // The NTFS mount of P3 adds a contained seal for free.
        BlockReadOnlySeal p3{0x1000, P3First * 512, (P3Last - P3First + 1) * 512};
        const uint32_t before = seals.Count();
        CHECK(seals.Install(&p3, 1) && seals.Count() == before);
    }
    {   // P4 with another type (e.g. Linux data after a re-partition): sealed.
        Layout layout;
        layout.Set(3, Linux, P4First, P4Last);
        const auto map = layout.Plan();
        CHECK(map.valid && map.targetEntry == 0);
        CHECK(Sealed(map, P4First) && Sealed(map, P4Last));
        CHECK(!Sealed(map, P2First) && !Sealed(map, P1First));
    }
    {   // P4 one sector off the agreed offset: sealed.
        Layout layout;
        layout.Set(3, kGptBasicDataType, P4First + 1, P4Last);
        const auto map = layout.Plan();
        CHECK(map.valid && map.targetEntry == 0 && Sealed(map, P4First + 1));
    }
    {   // P4 missing entirely: everything outside P1/P2 sealed.
        Layout layout;
        std::memset(layout.entries.data() + 3 * 128, 0, 128);
        const auto map = layout.Plan();
        CHECK(map.valid && map.targetEntry == 0 && Sealed(map, P4First) && Sealed(map, P3First));
    }
    {   // P4 identified in another slot number (entry 7) still works.
        Layout layout;
        std::memset(layout.entries.data() + 3 * 128, 0, 128);
        layout.Set(6, kGptBasicDataType, P4First, P4Last);
        const auto map = layout.Plan();
        CHECK(map.valid && map.targetEntry == 7 && !Sealed(map, P4First));
    }
    {   // A disk without a system entry is not planned (caller exposes nothing).
        Layout layout;
        std::memset(layout.entries.data() + 128, 0, 128);
        CHECK(!layout.Plan().valid);
    }
    std::printf(failures ? "test_usb_disk_seal_map: %d failure(s)\n" : "test_usb_disk_seal_map: PASS\n", failures);
    return failures ? 1 : 0;
}
