// Removable-volume probe rules (volume_probe.h).
//   test_volume_probe               unit checks (names, allowlist, seal plan, BPBs)
//   test_volume_probe IMAGE...      print "IMAGE<TAB>fs<TAB>label<TAB>uuid<TAB>unsupported"
//                                   for run.py, which compares with blkid.
#include "volume_probe.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace brook;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

static std::string Name(const char* label, const char* fallback) {
    char out[48];
    VolumeMediaName(label, fallback, out, sizeof(out));
    return out;
}

static void Names() {
    CHECK(Name("MY STICK", "usb1p1") == "MY STICK");
    CHECK(Name("", "usb1p1") == "usb1p1");
    CHECK(Name(nullptr, "usb0p3") == "usb0p3");
    CHECK(Name("   ", "usb2") == "usb2");
    CHECK(Name("a/b\\c", "x") == "a_b_c");
    CHECK(Name(".hidden", "x") == "_hidden");          // GIO hides "/." paths
    CHECK(Name("..", "x") == "_.");
    CHECK(Name("  padded  ", "x") == "padded");
    CHECK(Name("tab\there", "x") == "tab_here");
    CHECK(Name("caf\xc3\xa9", "x") == "caf__");
    std::string longLabel(100, 'L');
    CHECK(Name(longLabel.c_str(), "x").size() == 40);
}

static void Unique() {
    std::vector<std::string> taken = {"STICK", "STICK-2"};
    auto isTaken = [&](const char* n) { for (auto& t : taken) if (t == n) return true; return false; };
    char name[48] = "STICK";
    CHECK(VolumeUniqueName(name, sizeof(name), isTaken) && std::string(name) == "STICK-3");
    char free[48] = "OTHER";
    CHECK(VolumeUniqueName(free, sizeof(free), isTaken) && std::string(free) == "OTHER");
    char tight[8] = "ABCDEFG"; // capacity 8: suffix replaces the tail
    taken = {"ABCDEFG"};
    CHECK(VolumeUniqueName(tight, sizeof(tight), isTaken) && std::string(tight) == "ABCDE-2");
    char never[48] = "X";
    CHECK(!VolumeUniqueName(never, sizeof(never), [](const char*) { return true; }));
}

static void Allowlist() {
    const char list[] = "# comment\n  1234-ABCD  \r\n0f0e0d0c-0b0a-0908-0706-050403020100 # ext\n\nlabel:STICK\n";
    const uint32_t n = sizeof(list) - 1;
    CHECK(VolumeAllowlisted(list, n, "1234-ABCD"));
    CHECK(VolumeAllowlisted(list, n, "1234-abcd"));
    CHECK(VolumeAllowlisted(list, n, "0F0E0D0C-0B0A-0908-0706-050403020100"));
    CHECK(!VolumeAllowlisted(list, n, "1234-ABC"));
    CHECK(!VolumeAllowlisted(list, n, "1234-ABCDE"));
    CHECK(!VolumeAllowlisted(list, n, "STICK"));
    CHECK(!VolumeAllowlisted(list, n, ""));
    CHECK(!VolumeAllowlisted(list, n, "comment"));
    CHECK(!VolumeAllowlisted(nullptr, 0, "1234-ABCD"));
}

static void SealPlan() {
    const uint64_t disk = 1000;
    auto none = VolumePlanDiskSeal(disk, nullptr, 0);
    CHECK(none.valid && none.count == 1 && none.ranges[0].start == 0 && none.ranges[0].length == disk);
    VolumeExtent one[] = {{100, 200}};
    auto p1 = VolumePlanDiskSeal(disk, one, 1);
    CHECK(p1.valid && p1.count == 2 && p1.ranges[0].start == 0 && p1.ranges[0].length == 100 &&
          p1.ranges[1].start == 300 && p1.ranges[1].length == 700);
    VolumeExtent whole[] = {{0, disk}};
    auto p2 = VolumePlanDiskSeal(disk, whole, 1);
    CHECK(p2.valid && p2.count == 0);
    VolumeExtent adjacent[] = {{0, 10}, {10, 10}, {500, 500}};
    auto p3 = VolumePlanDiskSeal(disk, adjacent, 3);
    CHECK(p3.valid && p3.count == 1 && p3.ranges[0].start == 20 && p3.ranges[0].length == 480);
    VolumeExtent overlap[] = {{0, 20}, {10, 10}};
    CHECK(!VolumePlanDiskSeal(disk, overlap, 2).valid);
    VolumeExtent unsorted[] = {{500, 10}, {100, 10}};
    CHECK(!VolumePlanDiskSeal(disk, unsorted, 2).valid);
    VolumeExtent outside[] = {{990, 20}};
    CHECK(!VolumePlanDiskSeal(disk, outside, 1).valid);
    VolumeExtent empty[] = {{10, 0}};
    CHECK(!VolumePlanDiskSeal(disk, empty, 1).valid);
    CHECK(!VolumePlanDiskSeal(0, nullptr, 0).valid);
    // 16 gaps fit, a 17th does not (fail closed: caller seals everything).
    VolumeExtent many[16];
    for (unsigned i = 0; i < 16; ++i) many[i] = {10 + i * 20ull, 10};
    auto p4 = VolumePlanDiskSeal(disk, many, 15);
    CHECK(p4.valid && p4.count == 16);
    CHECK(!VolumePlanDiskSeal(disk, many, 16).valid);
}

static void Signatures() {
    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Unknown);
    CHECK(VolumeProbe(head.data(), 1024).fs == VolumeFs::Unknown);
    std::memcpy(head.data(), "BRKVOL1\0", 8);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Brkvol);
    std::fill(head.begin(), head.end(), 0);
    std::memcpy(head.data(), "LUKS\xba\xbe", 6);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Luks);
    std::fill(head.begin(), head.end(), 0);
    std::memcpy(head.data() + 3, "-FVE-FS-", 8);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::BitLocker);
    std::fill(head.begin(), head.end(), 0);
    std::memcpy(head.data() + 3, "EXFAT   ", 8);
    auto exfat = VolumeProbe(head.data(), 4096);
    CHECK(exfat.fs == VolumeFs::ExFat && exfat.unsupported);
    // An MBR (boot code, no BPB) is not FAT.
    std::fill(head.begin(), head.end(), 0);
    head[0] = 0x33; head[1] = 0xc0; head[510] = 0x55; head[511] = 0xaa;
    head[446 + 4] = 0x0c;
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Unknown);
    // A FAT root directory with an LFN entry, a deleted label and the label.
    std::vector<uint8_t> dir(128, 0);
    dir[0] = 0x41; dir[11] = 0x0f;
    dir[32] = 0xe5; dir[32 + 11] = 0x08;
    std::memcpy(dir.data() + 64, "ROOT LABEL ", 11); dir[64 + 11] = 0x08;
    char label[48];
    CHECK(VolumeFatRootLabel(dir.data(), 128, label, sizeof(label)) && std::string(label) == "ROOT LABEL");
    CHECK(!VolumeFatRootIsBrookBoot(dir.data(), 128));
    std::memcpy(dir.data() + 96, "BROOK   CFG", 11); dir[96 + 11] = 0x20;
    CHECK(VolumeFatRootIsBrookBoot(dir.data(), 128));
    dir[96] = 0xe5; // deleted BROOK.CFG does not count
    CHECK(!VolumeFatRootIsBrookBoot(dir.data(), 128));
    std::memcpy(dir.data() + 96, "KERNEL     ", 11); dir[96 + 11] = 0x10;
    CHECK(VolumeFatRootIsBrookBoot(dir.data(), 128));
    dir[64] = 0;
    CHECK(!VolumeFatRootLabel(dir.data(), 128, label, sizeof(label)));
    CHECK(!VolumeFatRootIsBrookBoot(dir.data(), 128)); // after end-of-directory
}

static void Put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
static void Put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }

static void ProbeEncryptedFamily() {
    using volume_probe::VolumeProbeEncrypted;
    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbeEncrypted(head.data()).fs == VolumeFs::Unknown);
    std::memcpy(head.data(), "BRKVOL1\0", 8);
    auto id = VolumeProbeEncrypted(head.data());
    CHECK(id.fs == VolumeFs::Brkvol && id.unsupported && std::strcmp(id.unsupported, "encrypted (BRKVOL1)") == 0);
    std::fill(head.begin(), head.end(), 0);
    std::memcpy(head.data(), "LUKS\xba\xbe", 6);
    id = VolumeProbeEncrypted(head.data());
    CHECK(id.fs == VolumeFs::Luks && id.unsupported && std::strcmp(id.unsupported, "encrypted (LUKS)") == 0);
    std::fill(head.begin(), head.end(), 0);
    std::memcpy(head.data() + 3, "-FVE-FS-", 8);
    id = VolumeProbeEncrypted(head.data());
    CHECK(id.fs == VolumeFs::BitLocker && id.unsupported && std::strcmp(id.unsupported, "encrypted (BitLocker)") == 0);
    head[3] = 0;
    CHECK(VolumeProbeEncrypted(head.data()).fs == VolumeFs::Unknown);
}

static void ProbeNtfsFamily() {
    using volume_probe::VolumeProbeNtfs;
    std::vector<uint8_t> head(4096, 0);
    std::memcpy(head.data() + 3, "NTFS    ", 8);
    CHECK(VolumeProbeNtfs(head.data()).fs == VolumeFs::Unknown);
    head[510] = 0x55; head[511] = 0xaa;
    Put32(head.data() + 0x48, 0x89abcdef);
    Put32(head.data() + 0x4c, 0x01234567);
    const auto id = VolumeProbeNtfs(head.data());
    CHECK(id.fs == VolumeFs::Ntfs && std::string(id.uuid) == "0123456789ABCDEF");
    CHECK(!id.label[0] && !id.unsupported && !id.writeBlocked);
    head[3] = 'X';
    CHECK(VolumeProbeNtfs(head.data()).fs == VolumeFs::Unknown);
}

static void ProbeExFatFamily() {
    using volume_probe::VolumeProbeExFat;
    using volume_probe::VolumeProbeFormatFatSerial;
    char uuid[40]{};
    VolumeProbeFormatFatSerial(uuid, 0);
    CHECK(std::string(uuid) == "0000-0000");
    VolumeProbeFormatFatSerial(uuid, 0x0123abcd);
    CHECK(std::string(uuid) == "0123-ABCD");

    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbeExFat(head.data()).fs == VolumeFs::Unknown);
    std::memcpy(head.data() + 3, "EXFAT   ", 8);
    Put32(head.data() + 100, 0x0123abcd);
    const auto id = VolumeProbeExFat(head.data());
    CHECK(id.fs == VolumeFs::ExFat && std::string(id.uuid) == "0123-ABCD");
    CHECK(id.unsupported && std::strcmp(id.unsupported, "exFAT is not enabled in the FAT driver") == 0);
    CHECK(!id.fatRootSector && !id.fatRootBytes);
}

static void ProbeSwapFamily() {
    using volume_probe::VolumeProbeSwap;
    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbeSwap(head.data(), 4096).fs == VolumeFs::Unknown);
    std::memcpy(head.data() + 4086, "SWAPSPACE2", 10);
    CHECK(VolumeProbeSwap(head.data(), 4095).fs == VolumeFs::Unknown);
    const auto id = VolumeProbeSwap(head.data(), 4096);
    CHECK(id.fs == VolumeFs::Swap && id.unsupported && std::strcmp(id.unsupported, "swap") == 0);
    std::memcpy(head.data() + 4086, "SWAP-SPACE", 10);
    CHECK(VolumeProbeSwap(head.data(), 4096).fs == VolumeFs::Swap);
}

static void ProbeExtFamily() {
    using volume_probe::VolumeProbeExt;
    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbeExt(head.data()).fs == VolumeFs::Unknown);
    uint8_t* sb = head.data() + 1024;
    Put16(sb + 56, 0xef53); Put16(sb + 58, 1);
    Put32(sb + 76, 1); Put32(sb + 96, 2); Put32(sb + 100, 3);
    for (unsigned i = 0; i < 16; ++i) sb[104 + i] = uint8_t(i);
    std::memcpy(sb + 120, "ext test  ", 10);
    auto id = VolumeProbeExt(head.data());
    CHECK(id.fs == VolumeFs::Ext2 && !id.unsupported && !id.writeBlocked);
    CHECK(std::string(id.label) == "ext test");
    CHECK(std::string(id.uuid) == "00010203-0405-0607-0809-0a0b0c0d0e0f");
    Put32(sb + 92, 4);
    CHECK(VolumeProbeExt(head.data()).fs == VolumeFs::Ext3);
    Put32(sb + 96, 6); // recovery blocks mounting but keeps the ext3 classification
    id = VolumeProbeExt(head.data());
    CHECK(id.fs == VolumeFs::Ext3 && id.unsupported &&
          std::strcmp(id.unsupported, "journal needs recovery (replay it on Linux first)") == 0);
    Put32(sb + 96, 0xa);
    id = VolumeProbeExt(head.data());
    CHECK(id.fs == VolumeFs::Ext4 && id.unsupported && std::strcmp(id.unsupported, "external journal device") == 0);
    Put32(sb + 96, 0x42);
    CHECK(VolumeProbeExt(head.data()).fs == VolumeFs::Ext4);
    Put32(sb + 100, 0x403);
    CHECK(VolumeProbeExt(head.data()).writeBlocked);
    Put16(sb + 58, 3);
    id = VolumeProbeExt(head.data());
    CHECK(id.writeBlocked && std::strcmp(id.writeBlocked, "not cleanly unmounted (check it on Linux)") == 0);
    Put32(sb + 76, 0);
    id = VolumeProbeExt(head.data());
    CHECK(!id.label[0] && !id.uuid[0]);
}

static void ProbeFatFamily() {
    using volume_probe::VolumeProbeFat;
    std::vector<uint8_t> head(4096, 0);
    CHECK(VolumeProbeFat(head.data()).fs == VolumeFs::Unknown);
    head[0] = 0xeb; head[510] = 0x55; head[511] = 0xaa;
    Put16(head.data() + 11, 512); head[13] = 1;
    Put16(head.data() + 14, 1); head[16] = 2;
    Put16(head.data() + 17, 224); Put16(head.data() + 19, 4096);
    head[21] = 0xf8; Put16(head.data() + 22, 9);
    head[38] = 0x29; Put32(head.data() + 39, 0x89abcdef);
    std::memcpy(head.data() + 43, "FAT LABEL  ", 11);
    auto id = VolumeProbeFat(head.data());
    CHECK(id.fs == VolumeFs::Fat12 && std::string(id.uuid) == "89AB-CDEF");
    CHECK(std::string(id.label) == "FAT LABEL" && id.fatRootSector == 19 && id.fatRootBytes == 4096);
    Put16(head.data() + 19, 10000);
    CHECK(VolumeProbeFat(head.data()).fs == VolumeFs::Fat16);
    Put16(head.data() + 14, 32); Put16(head.data() + 17, 0);
    Put16(head.data() + 19, 0); Put16(head.data() + 22, 0);
    Put32(head.data() + 32, 100000); Put32(head.data() + 36, 100);
    Put32(head.data() + 44, 2);
    head[66] = 0x29; Put32(head.data() + 67, 0x01234567);
    std::memcpy(head.data() + 71, "NO NAME    ", 11);
    id = VolumeProbeFat(head.data());
    CHECK(id.fs == VolumeFs::Fat32 && std::string(id.uuid) == "0123-4567" && !id.label[0]);
    CHECK(id.fatRootSector == 232 && id.fatRootBytes == 512);
    Put16(head.data() + 11, 4096);
    id = VolumeProbeFat(head.data());
    CHECK(id.fatRootSector == 1856 && id.fatRootBytes == 4096);
    Put32(head.data() + 44, 1);
    id = VolumeProbeFat(head.data());
    CHECK(id.fs == VolumeFs::Fat32 && !id.fatRootSector && !id.fatRootBytes);
    head[13] = 3;
    CHECK(VolumeProbeFat(head.data()).fs == VolumeFs::Unknown);
}

static void ProbePriority() {
    std::vector<uint8_t> head(4096, 0);
    Put16(head.data() + 1024 + 56, 0xef53);
    std::memcpy(head.data() + 4086, "SWAPSPACE2", 10);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Swap);
    CHECK(VolumeProbe(head.data(), 4095).fs == VolumeFs::Ext2);
    std::memcpy(head.data() + 3, "EXFAT   ", 8);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::ExFat);
    std::memcpy(head.data() + 3, "NTFS    ", 8);
    head[510] = 0x55; head[511] = 0xaa;
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::Ntfs);
    std::memcpy(head.data() + 3, "-FVE-FS-", 8);
    CHECK(VolumeProbe(head.data(), 4096).fs == VolumeFs::BitLocker);
    CHECK(VolumeProbe(head.data(), 2047).fs == VolumeFs::Unknown);
    CHECK(VolumeProbe(nullptr, 4096).fs == VolumeFs::Unknown);
}

static void WritePolicy() {
    // Multi-boot markers in a FAT root and in labels.
    std::vector<uint8_t> dir(128, 0);
    std::memcpy(dir.data(), "DATA       ", 11); dir[11] = 0x20;
    CHECK(!VolumeFatRootIsMultiboot(dir.data(), 128));
    std::memcpy(dir.data() + 32, "_ISO       ", 11); dir[32 + 11] = 0x10;  // E2B
    CHECK(VolumeFatRootIsMultiboot(dir.data(), 128));
    std::memcpy(dir.data() + 32, "VENTOY     ", 11);
    CHECK(VolumeFatRootIsMultiboot(dir.data(), 128));
    std::memcpy(dir.data() + 32, "GRLDR      ", 11); dir[32 + 11] = 0x20;
    CHECK(VolumeFatRootIsMultiboot(dir.data(), 128));
    dir[32] = 0xe5;
    CHECK(!VolumeFatRootIsMultiboot(dir.data(), 128));
    CHECK(VolumeLabelIsMultiboot("Ventoy") && VolumeLabelIsMultiboot("VTOYEFI") && VolumeLabelIsMultiboot("e2b"));
    CHECK(!VolumeLabelIsMultiboot("Ventoy2") && !VolumeLabelIsMultiboot("") && !VolumeLabelIsMultiboot("STICK"));

    // Microsoft GPT types: basic data (EBD0A0A2-...) in the second entry.
    std::vector<uint8_t> header(512, 0), entries(4 * 128, 0);
    std::memcpy(header.data(), "EFI PART", 8);
    Put32(header.data() + 80, 4); Put32(header.data() + 84, 128);
    const uint8_t linuxType[16] = {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};
    const uint8_t basic[16] = {0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
    std::memcpy(entries.data(), linuxType, 16);
    CHECK(!VolumeGptHasMicrosoftType(header.data(), entries.data(), uint32_t(entries.size())));
    std::memcpy(entries.data() + 128, basic, 16);
    CHECK(VolumeGptHasMicrosoftType(header.data(), entries.data(), uint32_t(entries.size())));
    CHECK(!VolumeGptHasMicrosoftType(header.data(), entries.data(), 128)); // outside the bytes read
    Put32(header.data() + 80, 1);
    CHECK(!VolumeGptHasMicrosoftType(header.data(), entries.data(), uint32_t(entries.size()))); // outside the count
    header[0] = 'X';
    CHECK(!VolumeGptHasMicrosoftType(header.data(), entries.data(), uint32_t(entries.size())));

    // ext write blocks: state and ro_compat features.
    std::vector<uint8_t> head(4096, 0);
    uint8_t* sb = head.data() + 1024;
    Put16(sb + 56, 0xef53); Put32(sb + 76, 1); Put32(sb + 96, 0x2); Put16(sb + 58, 1);
    Put32(sb + 100, 0x3);
    auto ext = VolumeProbe(head.data(), 4096);
    CHECK(ext.fs == VolumeFs::Ext2 && !ext.unsupported && !ext.writeBlocked);
    Put16(sb + 58, 0);
    CHECK(VolumeProbe(head.data(), 4096).writeBlocked);              // not clean
    Put16(sb + 58, 3);
    CHECK(VolumeProbe(head.data(), 4096).writeBlocked);              // errors
    Put16(sb + 58, 1); Put32(sb + 100, 0x3 | 0x400);
    CHECK(VolumeProbe(head.data(), 4096).writeBlocked);              // metadata_csum

    // Decisions.
    VolumeWriteInput in{};
    in.fs = VolumeFs::Fat32;
    CHECK(VolumeDecideWrite(in).readWrite);                          // removable FAT default
    in.optedOut = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in.allowlisted = true;                                           // opt-out wins
    CHECK(!VolumeDecideWrite(in).readWrite);
    in = {}; in.fs = VolumeFs::Fat16; in.multibootDisk = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in.allowlisted = true;
    CHECK(VolumeDecideWrite(in).readWrite);                          // explicit allowlist
    in.windowsDisk = true;
    CHECK(!VolumeDecideWrite(in).readWrite);                         // never on a Windows disk
    in = {}; in.fs = VolumeFs::Ntfs;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in.allowlisted = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in = {}; in.fs = VolumeFs::ExFat; in.unsupported = "x"; in.allowlisted = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in = {}; in.fs = VolumeFs::Ext4; in.allowlisted = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in = {}; in.fs = VolumeFs::Ext2;
    CHECK(VolumeDecideWrite(in).readWrite);
    in.writeBlocked = "unclean"; in.allowlisted = true;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in = {}; in.fs = VolumeFs::Ext3;
    CHECK(!VolumeDecideWrite(in).readWrite);
    in.allowlisted = true;
    CHECK(VolumeDecideWrite(in).readWrite);
    const char list[] = "# all\n*\n";
    CHECK(VolumeOptedOut(list, sizeof(list) - 1, "ABCD-1234"));
    const char one[] = "ABCD-1234\n";
    CHECK(VolumeOptedOut(one, sizeof(one) - 1, "abcd-1234") && !VolumeOptedOut(one, sizeof(one) - 1, "1111-2222"));
}

static int Images(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        FILE* f = std::fopen(argv[i], "rb");
        if (!f) { std::printf("%s\tERROR\n", argv[i]); continue; }
        std::vector<uint8_t> head(4096, 0);
        const size_t got = std::fread(head.data(), 1, head.size(), f);
        VolumeIdentity id = VolumeProbe(head.data(), uint32_t(got));
        if (VolumeFsIsFat(id.fs) && id.fatRootBytes) {
            std::vector<uint8_t> dir(id.fatRootBytes);
            if (!std::fseek(f, long(id.fatRootSector * 512), SEEK_SET) &&
                std::fread(dir.data(), 1, dir.size(), f) == dir.size()) {
                char root[48];
                if (VolumeFatRootLabel(dir.data(), uint32_t(dir.size()), root, sizeof(root)) &&
                    std::strcmp(root, "NO NAME") != 0)
                    std::snprintf(id.label, sizeof(id.label), "%s", root);
            }
        }
        std::fclose(f);
        std::printf("%s\t%s\t%s\t%s\t%s\n", argv[i], VolumeFsName(id.fs), id.label, id.uuid,
                    id.unsupported ? id.unsupported : "");
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1) return Images(argc, argv);
    Names();
    Unique();
    Allowlist();
    SealPlan();
    Signatures();
    ProbeEncryptedFamily();
    ProbeNtfsFamily();
    ProbeExFatFamily();
    ProbeSwapFamily();
    ProbeExtFamily();
    ProbeFatFamily();
    ProbePriority();
    WritePolicy();
    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::printf("test_volume_probe: ok\n");
    return 0;
}
