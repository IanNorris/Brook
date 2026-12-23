// The boot disk among hostile, broken, slow and cloned USB disks.
#include "boot_volume_scan.h"
#include "strict_gpt_inventory.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <vector>

using namespace brook;

namespace {
constexpr uint64_t kBootDiskSectors = 1 << 20;
constexpr uint64_t kStickSectors = 1 << 15;
constexpr uint64_t kRequiredSectors = 900000;
constexpr uint32_t kDriverTimeoutMs = 5000;
constexpr uint8_t kBootGuid[16] = {2, 7, 1, 8}, kOtherGuid[16] = {3, 1, 4, 1};

uint64_t clockMs = 1000;
uint64_t Now() { return clockMs; }
unsigned failingAllocation = 0; // which kmalloc from now on fails; 0 for none

void Put(uint8_t* p, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(value >> (8 * i));
}

struct Disk {
    uint64_t sectors;
    uint32_t blockSize = 512;
    std::map<uint64_t, std::vector<uint8_t>> data{}; // absent sectors read as zero
    uint64_t failFrom = ~uint64_t{0};                // reads touching this LBA or later fail
    uint32_t answerMs = 0;
    unsigned reads = 0, largestRead = 0;
    Device device{};

    uint8_t* Sector(uint64_t lba) {
        auto& sector = data[lba];
        sector.resize(512);
        return sector.data();
    }
};

const BlockDeviceOps ops{
    .read = [](Device* d, uint64_t offset, void* out, uint64_t bytes) -> int {
        auto& disk = *static_cast<Disk*>(d->priv);
        assert(bytes && offset % 512 == 0 && offset + bytes <= disk.sectors * 512);
        ++disk.reads;
        if (bytes > disk.largestRead) disk.largestRead = unsigned(bytes);
        clockMs += disk.answerMs;
        if ((offset + bytes - 1) / 512 >= disk.failFrom) { clockMs += kDriverTimeoutMs; return -5; }
        for (uint64_t done = 0; done < bytes; done += 512) {
            const uint64_t part = bytes - done < 512 ? bytes - done : 512;
            const auto found = disk.data.find((offset + done) / 512);
            if (found == disk.data.end()) std::memset(static_cast<uint8_t*>(out) + done, 0, part);
            else std::memcpy(static_cast<uint8_t*>(out) + done, found->second.data(), part);
        }
        return int(bytes);
    },
    .write = [](Device*, uint64_t, const void*, uint64_t) -> int { assert(!"the scan wrote to a disk"); return -30; },
    .ioctl = [](Device*, uint32_t, void*) -> int { assert(!"the scan sent a control request"); return -95; },
    .close = nullptr,
    .block_count = [](Device* d) -> uint64_t { return static_cast<Disk*>(d->priv)->sectors; },
    .block_size = [](Device* d) -> uint32_t { return static_cast<Disk*>(d->priv)->blockSize; },
};

struct Table {
    const uint8_t* guid = kBootGuid;
    uint32_t entry = 1, count = 128, entrySize = 128;
    uint64_t first = 2048, sectors = 1024;
    uint64_t imageSectors = 0; // backup position; 0 means the end of the disk
    bool used = true;          // false leaves the GUID behind in an unused slot
};

void WriteGpt(Disk& disk, const Table& table) {
    const uint64_t end = table.imageSectors ? table.imageSectors : disk.sectors;
    auto* mbr = disk.Sector(0);
    mbr[510] = 0x55; mbr[511] = 0xaa; mbr[446 + 4] = 0xee;
    Put(mbr + 446 + 8, 1, 4); Put(mbr + 446 + 12, end - 1, 4);
    std::vector<uint8_t> entries(table.count * table.entrySize);
    auto* entry = entries.data() + (table.entry - 1) * table.entrySize;
    if (table.used) entry[0] = 1;
    std::memcpy(entry + 16, table.guid, 16);
    Put(entry + 32, table.first, 8); Put(entry + 40, table.first + table.sectors - 1, 8);
    const uint64_t arraySectors = (entries.size() + 511) / 512;
    for (bool backup : {false, true}) {
        const uint64_t arrayLba = backup ? end - 1 - arraySectors : 2;
        for (uint64_t i = 0; i < arraySectors; ++i)
            std::memcpy(disk.Sector(arrayLba + i), entries.data() + i * 512,
                        entries.size() - i * 512 < 512 ? entries.size() - i * 512 : 512);
        auto* h = disk.Sector(backup ? end - 1 : 1);
        std::memcpy(h, "EFI PART", 8);
        Put(h + 8, 0x10000, 4); Put(h + 12, 92, 4);
        Put(h + 24, backup ? end - 1 : 1, 8); Put(h + 32, backup ? 1 : end - 1, 8);
        Put(h + 40, 2 + arraySectors > 34 ? 2 + arraySectors : 34, 8); Put(h + 48, end - 2 - arraySectors, 8);
        h[56] = 9;
        Put(h + 72, arrayLba, 8); Put(h + 80, table.count, 4); Put(h + 84, table.entrySize, 4);
        Put(h + 88, StrictCrc32(entries.data(), uint32_t(entries.size())), 4);
        Put(h + 16, 0, 4); Put(h + 16, StrictCrc32(h, 92, true), 4);
    }
}

Disk BootDisk() { Disk disk{kBootDiskSectors}; WriteGpt(disk, {}); return disk; }
Disk ForeignStick() {
    Disk disk{kStickSectors};
    Table table{};
    table.guid = kOtherGuid;
    WriteGpt(disk, table);
    return disk;
}

using Result = BootVolumeResult;
using Verdict = BootDiskVerdict;

BootVolumeIdentity Identity() {
    BootVolumeIdentity identity{};
    std::memcpy(identity.guid, kBootGuid, 16);
    identity.entry = 1; identity.firstLba = 2048; identity.sectors = 1024;
    identity.requiredSectors = kRequiredSectors;
    return identity;
}

// Scans the disks in this order and checks what must hold for every result.
Result Scan(std::initializer_list<Disk*> disks, std::vector<Verdict>& verdicts, Device** selected = nullptr,
            const BootVolumeIdentity& identity = Identity()) {
    std::vector<Device*> devices;
    for (auto* disk : disks) {
        disk->device = {reinterpret_cast<const DeviceOps*>(&ops), "usbX", DeviceType::Block, disk};
        disk->reads = 0;
        devices.push_back(&disk->device);
    }
    verdicts.assign(devices.size(), Verdict::Unrelated);
    BootVolumeMatch match;
    std::memset(&match, 0xa5, sizeof(match)); // stale caller memory must not survive a refusal
    const auto result = BootVolumeScan(identity, devices.data(), uint32_t(devices.size()), Now, verdicts.data(), match);
    if (result == Result::Match) assert(match.disk && !std::memcmp(match.entry + 16, kBootGuid, 16));
    else assert(!match.disk && StrictAllZero(match.entry, sizeof(match.entry)));
    if (selected) *selected = match.disk;
    return result;
}

// An unrelated stick, before or after the boot disk, must not change the choice.
void ExpectHarmless(Disk& stick, Verdict expected) {
    for (bool stickFirst : {true, false}) {
        Disk boot = BootDisk();
        std::vector<Verdict> verdicts;
        Device* selected = nullptr;
        const auto result = stickFirst ? Scan({&stick, &boot}, verdicts, &selected) :
                                         Scan({&boot, &stick}, verdicts, &selected);
        assert(result == Result::Match && selected == &boot.device);
        assert(verdicts[stickFirst ? 0 : 1] == expected && verdicts[stickFirst ? 1 : 0] == Verdict::Match);
    }
}
void ExpectRefused(Disk& other, Result expected, Verdict verdict) {
    for (bool otherFirst : {true, false}) {
        Disk boot = BootDisk();
        std::vector<Verdict> verdicts;
        const auto result = otherFirst ? Scan({&other, &boot}, verdicts) : Scan({&boot, &other}, verdicts);
        assert(result == expected && verdicts[otherFirst ? 0 : 1] == verdict);
    }
}

void CheckUnrelatedSticks() {
    Disk valid = ForeignStick(); ExpectHarmless(valid, Verdict::Unrelated);
    Disk blank{kStickSectors}; ExpectHarmless(blank, Verdict::Unrelated);
    Disk tiny{8}; ExpectHarmless(tiny, Verdict::Unrelated);
    Disk empty{0}; ExpectHarmless(empty, Verdict::Unrelated);
    // Even with the right bytes: firmware read the boot disk in 512-byte sectors.
    Disk large = BootDisk(); large.blockSize = 4096; ExpectHarmless(large, Verdict::Unrelated);

    Disk noise{kStickSectors};
    for (uint64_t lba : {uint64_t(0), uint64_t(1), uint64_t(2), kStickSectors - 33, kStickSectors - 1})
        for (unsigned i = 0; i < 512; ++i) noise.Sector(lba)[i] = uint8_t(i * 37 + lba);
    ExpectHarmless(noise, Verdict::Unrelated);

    for (uint64_t header : {uint64_t(1), kStickSectors - 1}) // checksum damage in either copy
        for (unsigned offset : {16u, 40u, 80u}) {
            Disk damaged = ForeignStick(); damaged.Sector(header)[offset] ^= 0xff;
            ExpectHarmless(damaged, Verdict::Unrelated);
        }
    Disk noBackup = ForeignStick(); noBackup.data.erase(kStickSectors - 1);
    ExpectHarmless(noBackup, Verdict::Unrelated);

    // A hybrid installer image written to a larger stick: the backup GPT is not at the end.
    Disk hybrid{kStickSectors};
    Table image{}; image.guid = kOtherGuid; image.imageSectors = kStickSectors / 2;
    WriteGpt(hybrid, image);
    hybrid.Sector(0)[446 + 16 + 4] = 0xef; Put(hybrid.Sector(0) + 446 + 16 + 8, 64, 4); Put(hybrid.Sector(0) + 446 + 16 + 12, 8, 4);
    ExpectHarmless(hybrid, Verdict::Unrelated);

    // A former clone whose valid new table left the old GUID in an unused slot.
    Disk reused{kStickSectors}; Table stale{}; stale.used = false;
    WriteGpt(reused, stale);
    ExpectHarmless(reused, Verdict::Unrelated);
}

// Header fields chosen by an attacker: no read past the disk, no huge read.
void CheckHostileHeaders() {
    const uint64_t extreme[] = {0, 1, 2, kStickSectors - 1, kStickSectors, ~uint64_t{0} / 512, ~uint64_t{0}};
    const uint32_t sizes[] = {0, 1, 127, 128, 8192, 0x80000000u, 0xffffffffu};
    for (uint64_t lba : extreme) for (uint32_t count : sizes) for (uint32_t size : sizes) {
        Disk stick = ForeignStick();
        for (uint64_t header : {uint64_t(1), kStickSectors - 1}) {
            auto* h = stick.Sector(header);
            Put(h + 72, lba, 8); Put(h + 80, count, 4); Put(h + 84, size, 4);
        }
        ExpectHarmless(stick, Verdict::Unrelated);
        assert(stick.largestRead <= 16384 && stick.reads <= 2 * (1 + 64 + 1));
    }
}

void CheckClones() {
    Disk clone = BootDisk(); ExpectRefused(clone, Result::Ambiguous, Verdict::Match);
    // Every way to damage a clone still leaves it recognizable from the other copy.
    for (uint64_t lba : {uint64_t(0), uint64_t(1), kBootDiskSectors - 1}) {
        Disk damaged = BootDisk(); damaged.Sector(lba)[lba ? 16 : 510] ^= 0xff;
        ExpectRefused(damaged, Result::Ambiguous, Verdict::Damaged);
        damaged.data.erase(lba);
        ExpectRefused(damaged, Result::Ambiguous, Verdict::Damaged);
    }
    Disk lostArray = BootDisk(); lostArray.data.erase(2);
    ExpectRefused(lostArray, Result::Ambiguous, Verdict::Damaged);
    Disk misdirected = BootDisk(); Put(misdirected.Sector(1) + 72, 5000, 8); misdirected.data.erase(kBootDiskSectors - 1);
    ExpectRefused(misdirected, Result::Ambiguous, Verdict::Damaged);

    // The start of the boot disk copied to a smaller stick.
    Disk partial{kStickSectors};
    for (uint64_t lba = 0; lba < 34; ++lba) { Disk boot = BootDisk(); std::memcpy(partial.Sector(lba), boot.Sector(lba), 512); }
    ExpectRefused(partial, Result::Ambiguous, Verdict::Damaged);
    // The clone fails right after showing the GUID.
    Disk dying = BootDisk(); dying.failFrom = kBootDiskSectors - 1;
    ExpectRefused(dying, Result::Ambiguous, Verdict::Damaged);

    Table moved{}; moved.entry = 2;
    Disk otherEntry{kStickSectors}; WriteGpt(otherEntry, moved);
    ExpectRefused(otherEntry, Result::Ambiguous, Verdict::Moved);
    moved = {}; moved.first = 4096;
    Disk otherExtent{kStickSectors}; WriteGpt(otherExtent, moved);
    ExpectRefused(otherExtent, Result::Ambiguous, Verdict::Moved);
    moved = {}; moved.first = 2040; moved.sectors = 1032; // only the start differs
    Disk otherStart{kStickSectors}; WriteGpt(otherStart, moved);
    ExpectRefused(otherStart, Result::Ambiguous, Verdict::Moved);
    // Beyond the first 16 KiB of an unusually large but valid entry array.
    moved = {}; moved.entry = 100; moved.entrySize = 1024;
    Disk farEntry{kStickSectors}; WriteGpt(farEntry, moved);
    ExpectRefused(farEntry, Result::Ambiguous, Verdict::Moved);
}

void CheckSilentAndSlowDisks() {
    Disk silent{kStickSectors}; silent.failFrom = 0;
    clockMs = 1000;
    ExpectHarmless(silent, Verdict::Unanswered);
    assert(silent.reads == 1 && clockMs == 1000 + 2 * kDriverTimeoutMs); // two boots, one timeout each
    Disk arrayLost = ForeignStick(); arrayLost.failFrom = 2;
    ExpectHarmless(arrayLost, Verdict::Unanswered);

    // The same silence from a disk that could be the original is not ignored.
    Disk large{kRequiredSectors}; large.failFrom = 0;
    ExpectRefused(large, Result::Unanswered, Verdict::Unanswered);
    Disk justTooSmall{kRequiredSectors - 1}; justTooSmall.failFrom = 0;
    ExpectHarmless(justTooSmall, Verdict::Unanswered);
    // Only the far end is unreadable: the primary table already ruled it out.
    Disk falseCapacity{kBootDiskSectors}; falseCapacity.failFrom = kStickSectors;
    ExpectHarmless(falseCapacity, Verdict::Unrelated);

    // A stick that trickles answers cannot hold the boot for its whole table.
    Disk slow = ForeignStick(); slow.answerMs = 4900;
    Put(slow.Sector(1) + 80, 128, 4); Put(slow.Sector(1) + 84, 8192, 4);
    clockMs = 0;
    ExpectHarmless(slow, Verdict::TooSlow);
    assert(slow.reads == 2 && clockMs == 2 * 2 * 4900);
    // Slow, but intact and foreign as far as it was read: no reason to stop.
    Disk slowForeign{kBootDiskSectors}; slowForeign.answerMs = 4000;
    Table other{}; other.guid = kOtherGuid; WriteGpt(slowForeign, other);
    ExpectHarmless(slowForeign, Verdict::Unrelated);

    // The time limit is never reported as damage. 1.5 s per read runs out
    // while validating, 4.9 s before the entry array was seen completely.
    std::vector<Verdict> verdicts;
    Disk boot = BootDisk(); boot.answerMs = 1500;
    assert(Scan({&boot}, verdicts) == Result::TooSlow && verdicts[0] == Verdict::CarrierTooSlow);
    Disk clone = BootDisk();
    assert(Scan({&boot, &clone}, verdicts) == Result::Ambiguous);
    boot.answerMs = 900;
    assert(Scan({&boot}, verdicts) == Result::Match);
    boot.answerMs = 1500; boot.Sector(1)[16] ^= 1; // damaged as well: found out in time, so say that
    assert(Scan({&boot}, verdicts) == Result::Damaged);
    Disk slowLarge{kRequiredSectors}; WriteGpt(slowLarge, other); slowLarge.answerMs = 4900;
    Put(slowLarge.Sector(1) + 80, 128, 4); Put(slowLarge.Sector(1) + 84, 8192, 4);
    ExpectRefused(slowLarge, Result::Unanswered, Verdict::TooSlow);
}

// Gives the entry array and header at headerLba valid checksums again.
void Reseal(Disk& disk, uint64_t headerLba) {
    auto* h = disk.Sector(headerLba);
    const uint64_t arrayLba = StrictLe64(h + 72);
    const uint32_t bytes = StrictLe32(h + 80) * StrictLe32(h + 84);
    std::vector<uint8_t> entries(bytes);
    for (uint32_t at = 0; at < bytes; at += 512)
        std::memcpy(entries.data() + at, disk.Sector(arrayLba + at / 512), bytes - at < 512 ? bytes - at : 512);
    Put(h + 88, StrictCrc32(entries.data(), bytes), 4);
    Put(h + 16, StrictCrc32(h, 92, true), 4);
}

// A former clone keeps its old backup GPT at the end of the disk.
void CheckReformattedClones() {
    constexpr uint64_t imageSectors = 9056;
    constexpr uint32_t imageEntries = 248; // what xorriso writes; more than Brook accepts on a boot disk
    const auto formerClone = [] {
        Disk disk = BootDisk();
        for (uint64_t lba = 0; lba < 34; ++lba) disk.data.erase(lba);
        return disk;
    };
    const auto withImage = [&](uint8_t diskGuid) {
        Disk disk = formerClone();
        Disk image{imageSectors};
        Table table{}; table.guid = kOtherGuid; table.count = imageEntries;
        WriteGpt(image, table);
        image.Sector(1)[56] = diskGuid; Reseal(image, 1);
        for (auto& [lba, bytes] : image.data) disk.data[lba] = bytes;
        return disk;
    };
    constexpr uint8_t imageDiskGuid = 7, bootDiskGuid = 9; // first byte; WriteGpt uses 9

    Disk zeroed = formerClone(); ExpectHarmless(zeroed, Verdict::Unrelated);
    Disk mbr = formerClone();
    auto* sector = mbr.Sector(0);
    sector[446 + 4] = 0x0c; Put(sector + 446 + 8, 2048, 4); Put(sector + 446 + 12, 4096, 4); sector[510] = 0x55; sector[511] = 0xaa;
    ExpectHarmless(mbr, Verdict::Unrelated);
    assert(mbr.reads == 1); // decided without touching the end of the disk
    Disk iso = withImage(imageDiskGuid); ExpectHarmless(iso, Verdict::Unrelated);
    // Its unreadable end changes nothing.
    iso.failFrom = kBootDiskSectors - 1; ExpectHarmless(iso, Verdict::Unrelated);

    // An image whose own table is broken proves nothing, so the old backup counts.
    for (unsigned headerByte : {0u, 17u, 57u, 88u}) {
        Disk broken = withImage(imageDiskGuid); broken.Sector(1)[headerByte] ^= 1;
        ExpectRefused(broken, Result::Ambiguous, Verdict::Damaged);
    }
    Disk brokenArray = withImage(imageDiskGuid); brokenArray.Sector(2 + imageEntries * 128 / 512 - 1)[100] ^= 1;
    ExpectRefused(brokenArray, Result::Ambiguous, Verdict::Damaged);
    Disk misplaced = withImage(imageDiskGuid); Put(misplaced.Sector(1) + 24, 2, 8); Reseal(misplaced, 1);
    ExpectRefused(misplaced, Result::Ambiguous, Verdict::Damaged);
    // Both tables name the same disk: its own backup, not a leftover.
    Disk sameDisk = withImage(bootDiskGuid);
    ExpectRefused(sameDisk, Result::Ambiguous, Verdict::Damaged);

    // The real boot disk with a damaged primary is still found, and a clone
    // beside it is still not chosen, also when its backup cannot be read.
    std::vector<Verdict> verdicts;
    Disk boot = BootDisk(); boot.data.erase(1); boot.data.erase(2);
    assert(Scan({&boot}, verdicts) == Result::Damaged);
    for (unsigned slot : {1u, 2u, 3u}) { // a hybrid MBR may list the protective entry later
        Disk hybrid = boot;
        hybrid.Sector(0)[446 + 4] = 0x0c; hybrid.Sector(0)[446 + slot * 16 + 4] = 0xee;
        assert(Scan({&hybrid}, verdicts) == Result::Damaged);
    }
    boot.failFrom = kBootDiskSectors - 1;
    ExpectRefused(boot, Result::Unanswered, Verdict::Unanswered);
}

void CheckMissingAndDamagedBootDisk() {
    std::vector<Verdict> verdicts;
    Disk stick = ForeignStick(), blank{kStickSectors};
    assert(Scan({}, verdicts) == Result::Missing);
    assert(Scan({&stick, &blank}, verdicts) == Result::Missing); // never the first or only disk
    for (uint64_t lba : {uint64_t(0), uint64_t(1), uint64_t(2), kBootDiskSectors - 33, kBootDiskSectors - 1}) {
        Disk boot = BootDisk(); boot.Sector(lba)[lba ? 17 : 511] ^= 1;
        assert(Scan({&stick, &boot}, verdicts) == Result::Damaged && verdicts[1] == Verdict::Damaged);
    }
    Table moved{}; moved.sectors = 1023;
    Disk resized{kBootDiskSectors}; WriteGpt(resized, moved);
    assert(Scan({&resized}, verdicts) == Result::Missing && verdicts[0] == Verdict::Moved);
    Disk boot = BootDisk(); boot.failFrom = 0;
    assert(Scan({&boot}, verdicts) == Result::Unanswered);
    boot = BootDisk();
    failingAllocation = 1;
    assert(Scan({&boot}, verdicts) == Result::Unavailable && verdicts[0] == Verdict::Unanswered);
    // No memory to validate the clone (third allocation): it still counts as one.
    Disk clone = BootDisk();
    failingAllocation = 3;
    assert(Scan({&boot, &clone}, verdicts) == Result::Ambiguous && verdicts[1] == Verdict::Damaged);
    assert(!failingAllocation);

    auto refused = [&](auto change) {
        auto identity = Identity(); change(identity);
        assert(Scan({&boot}, verdicts, nullptr, identity) == Result::Unavailable && !boot.reads);
    };
    refused([](auto& i) { i.entry = 2; });
    refused([](auto& i) { i.sectors = 0; });
    refused([](auto& i) { i.firstLba = ~uint64_t{0}; });
    refused([](auto& i) { i = {}; });
    assert(Scan({&boot}, verdicts) == Result::Match);
}

void CheckManySticks() {
    Disk valid = ForeignStick(), blank{kStickSectors}, silent{kStickSectors}, damaged = ForeignStick(), boot = BootDisk();
    silent.failFrom = 0; damaged.Sector(1)[16] ^= 1;
    std::vector<Verdict> verdicts;
    Device* selected = nullptr;
    assert(Scan({&blank, &silent, &boot, &damaged, &valid}, verdicts, &selected) == Result::Match && selected == &boot.device);
    Disk clone = BootDisk();
    assert(Scan({&blank, &silent, &boot, &damaged, &clone}, verdicts) == Result::Ambiguous);
}
}

extern "C" void* kmalloc(uint64_t bytes) { return failingAllocation && !--failingAllocation ? nullptr : std::malloc(bytes); }
extern "C" void kfree(void* memory) { std::free(memory); }
namespace brook { extern "C" void SerialPrintf(const char*, ...) {} }

int main() {
    CheckUnrelatedSticks();
    CheckHostileHeaders();
    CheckClones();
    CheckSilentAndSlowDisks();
    CheckReformattedClones();
    CheckMissingAndDamagedBootDisk();
    CheckManySticks();
    std::puts("boot volume scan: ok");
}
