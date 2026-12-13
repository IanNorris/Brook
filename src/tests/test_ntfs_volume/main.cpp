// Host tests for the read-only NTFS parser (src/kernel/src/fs/ntfs_volume.cpp).
//
//   test_ntfs_volume                 self-contained unit checks
//   test_ntfs_volume --dump IMAGE    mount IMAGE (opened O_RDONLY) and print
//                                    every entry with size and SHA-256; run.py
//                                    compares that with the ntfs-3g oracle.
#include "../../kernel/src/fs/ntfs_volume.h"
#include "../../shared/update/payload.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace brook;

void* brook::NtfsAllocate(uint64_t bytes) { return std::malloc(bytes); }
void brook::NtfsFree(void* memory) { std::free(memory); }

static int failures;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

// ---------------------------------------------------------------- unit tests

struct MemoryDisk {
    std::vector<uint8_t> bytes;
    uint64_t reads = 0;
    static int Read(void* context, uint64_t offset, void* out, uint64_t length) {
        auto* disk = static_cast<MemoryDisk*>(context);
        ++disk->reads;
        if (offset % 512 || length % 512 || offset + length > disk->bytes.size()) return -5;
        std::memcpy(out, disk->bytes.data() + offset, length);
        return int(length);
    }
};

static void TestUtf() {
    const char* samples[] = {"plain", "Ünïcödé", "日本語", "emoji-😀", "Ελληνικά"};
    for (const char* sample : samples) {
        char16_t wide[64];
        const int units = NtfsUtf8ToUtf16(sample, uint32_t(std::strlen(sample)), wide, 64);
        CHECK(units > 0);
        char back[256];
        const int bytes = NtfsUtf16ToUtf8(wide, uint32_t(units), back, sizeof(back));
        CHECK(bytes == int(std::strlen(sample)) && std::strcmp(back, sample) == 0);
    }
    char16_t pair[4];
    CHECK(NtfsUtf8ToUtf16("😀", 4, pair, 4) == 2 && pair[0] == 0xD83D && pair[1] == 0xDE00);
    CHECK(NtfsUtf8ToUtf16("\xC0\x80", 2, pair, 4) == -22);  // overlong
    CHECK(NtfsUtf8ToUtf16("\xE2\x82", 2, pair, 4) == -22);  // truncated
    const char16_t lone[1] = {0xD800};
    char out[8];
    CHECK(NtfsUtf16ToUtf8(lone, 1, out, sizeof(out)) == 3);
    char tiny[3];
    CHECK(NtfsUtf16ToUtf8(u"abc", 3, tiny, sizeof(tiny)) == -36);
}

static void TestLznt1() {
    // Uncompressed chunk: header 0x3FFF (4096 bytes follow, bit 15 clear).
    std::vector<uint8_t> in(2 + 4096), out(8192, 0xEE);
    in[0] = 0xFF; in[1] = 0x3F;
    for (int i = 0; i < 4096; ++i) in[2 + i] = uint8_t(i * 7);
    CHECK(NtfsLznt1Decompress(in.data(), in.size(), out.data(), out.size()) == 4096);
    CHECK(std::memcmp(out.data(), in.data() + 2, 4096) == 0);
    // Compressed chunk "abcabcabcabc": literals a,b,c then a back reference of
    // offset 3, length 9. At position 3, 12 - 0 length bits: token = ((3-1)<<12) | (9-3).
    const uint8_t compressed[] = {0x05, 0xB0, 0x08, 'a', 'b', 'c', 0x06, 0x20};
    std::vector<uint8_t> decoded(4096, 0xEE);
    const int n = NtfsLznt1Decompress(compressed, sizeof(compressed), decoded.data(), decoded.size());
    CHECK(n == 4096);  // a short compressed chunk is zero padded to 4 KiB
    CHECK(std::memcmp(decoded.data(), "abcabcabcabc", 12) == 0 && decoded[12] == 0 && decoded[4095] == 0);
    // A back reference before the chunk start is corrupt.
    const uint8_t bad[] = {0x03, 0xB0, 0x01, 0x00, 0x10};
    CHECK(NtfsLznt1Decompress(bad, sizeof(bad), decoded.data(), decoded.size()) == -5);
}

static void TestProbeAndRefusal() {
    MemoryDisk disk;
    disk.bytes.assign(1 << 20, 0);
    uint8_t* boot = disk.bytes.data();
    boot[510] = 0x55; boot[511] = 0xAA;
    std::memcpy(boot + 3, "-FVE-FS-", 8);
    CHECK(NtfsProbeBootSector(boot) == NtfsProbeResult::BitLocker);
    NtfsVolume volume;
    CHECK(volume.Mount({&disk, MemoryDisk::Read}, disk.bytes.size()) == -95);
    std::memcpy(boot + 3, "MSDOS5.0", 8);
    CHECK(NtfsProbeBootSector(boot) == NtfsProbeResult::None);
    CHECK(volume.Mount({&disk, MemoryDisk::Read}, disk.bytes.size()) == -22);
    std::memcpy(boot + 3, "NTFS    ", 8);
    CHECK(NtfsProbeBootSector(boot) == NtfsProbeResult::Ntfs);
    // Valid signature but an impossible BPB (sector size 0).
    CHECK(volume.Mount({&disk, MemoryDisk::Read}, disk.bytes.size()) == -22);
    // Sector size 512, 8 sectors/cluster, total sectors larger than the device.
    boot[0x0B] = 0x00; boot[0x0C] = 0x02; boot[0x0D] = 8;
    const uint64_t huge = 1ull << 40;
    std::memcpy(boot + 0x28, &huge, 8);
    CHECK(volume.Mount({&disk, MemoryDisk::Read}, disk.bytes.size()) == -22);
}

// ---------------------------------------------------------------- dump mode

// Caller memory that must never reach NtfsIo::read (a stand-in for a user
// buffer in the kernel, 13 Dec): device reads into it are counted.
static const uint8_t* g_guardBegin;
static const uint8_t* g_guardEnd;
static uint64_t g_guardViolations;

struct FileDisk {
    int fd;
    static int Read(void* context, uint64_t offset, void* out, uint64_t length) {
        auto* disk = static_cast<FileDisk*>(context);
        const auto* at = static_cast<const uint8_t*>(out);
        if (g_guardBegin && at < g_guardEnd && at + length > g_guardBegin) ++g_guardViolations;
        if (offset % 512 || length % 512) return -22;
        uint64_t done = 0;
        while (done < length) {
            const ssize_t n = pread(disk->fd, static_cast<uint8_t*>(out) + done, length - done, off_t(offset + done));
            if (n <= 0) return -5;
            done += uint64_t(n);
        }
        return int(length);
    }
};

static std::string Hex(const uint8_t* digest) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 32; ++i) { out += digits[digest[i] >> 4]; out += digits[digest[i] & 15]; }
    return out;
}

static std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
        else out += char(c);
    }
    return out + "\"";
}

struct Child { std::string name; uint64_t record; bool isDir; uint64_t size; };

static bool Collect(void* context, const NtfsDirEntry& entry) {
    static_cast<std::vector<Child>*>(context)->push_back({entry.name, entry.record, entry.isDir, entry.size});
    return true;
}

static int DumpTree(NtfsVolume& volume, uint64_t directory, const std::string& prefix, std::vector<uint8_t>& buffer) {
    std::vector<Child> children;
    if (int e = volume.ReadDirectory(directory, Collect, &children)) {
        std::printf("{\"kind\":\"error\",\"path\":%s,\"error\":%d}\n", Quote(prefix).c_str(), e);
        return e;
    }
    for (const Child& child : children) {
        const std::string path = prefix.empty() ? child.name : prefix + "/" + child.name;
        uint64_t looked = 0;
        const int lookup = volume.Lookup(directory, child.name.data(), uint32_t(child.name.size()), &looked);
        NtfsStat st{};
        const int statError = volume.Stat(child.record, &st);
        std::printf("{\"path\":%s,\"ino\":%llu,\"lookup\":%d,\"lookup_ino\":%llu,\"stat\":%d,\"dir\":%d,"
                    "\"size\":%llu,\"links\":%u,\"mtime\":%lld,\"mtime_nsec\":%d,\"reparse\":%d,\"encrypted\":%d,"
                    "\"compressed\":%d,\"sparse\":%d",
                    Quote(path).c_str(), (unsigned long long)child.record, lookup, (unsigned long long)looked,
                    statError, st.isDir ? 1 : 0, (unsigned long long)st.size, st.links, (long long)st.modified.sec,
                    st.modified.nsec, st.reparse, st.encrypted, st.compressed, st.sparse);
        if (!statError && st.isDir) {
            std::printf(",\"kind\":\"dir\"}\n");
            DumpTree(volume, child.record, path, buffer);
            continue;
        }
        NtfsStream stream{};
        const int open = volume.OpenData(child.record, &stream);
        if (open) { std::printf(",\"kind\":\"file\",\"open\":%d}\n", open); continue; }
        // Read twice: as the kernel reads for a user buffer (the parser must
        // stage, never handing `buffer` to the device), then direct.
        uint64_t offset = 0;
        int readError = 0;
        uint8_t digest[32], direct[32];
        for (int pass = 0; pass < 2; ++pass) {
            const bool deviceSafe = pass == 1;
            if (!deviceSafe) { g_guardBegin = buffer.data(); g_guardEnd = buffer.data() + buffer.size(); }
            BrookSha256 hash;
            BrookShaInit(&hash);
            offset = 0;
            readError = 0;
            static const uint64_t chunks[] = {1000, 65536, 333333, 4096, 1 << 20};
            for (unsigned i = 0;; ++i) {
                const int n = volume.ReadStream(&stream, offset, buffer.data(), chunks[i % 5], deviceSafe);
                if (n < 0) { readError = n; break; }
                if (!n) break;
                BrookShaAdd(&hash, buffer.data(), uint64_t(n));
                offset += uint64_t(n);
            }
            g_guardBegin = g_guardEnd = nullptr;
            BrookShaFinish(&hash, deviceSafe ? direct : digest);
            if (readError) break;
        }
        std::printf(",\"kind\":\"file\",\"open\":0,\"read\":%d,\"bytes\":%llu,\"runs\":%u,\"resident\":%d,"
                    "\"stream_compressed\":%d,\"sha256\":\"%s\",\"sha256_direct\":\"%s\"}\n",
                    readError, (unsigned long long)offset, stream.runCount, stream.resident ? 1 : 0,
                    stream.compressed ? 1 : 0, Hex(digest).c_str(), readError ? "" : Hex(direct).c_str());
        volume.CloseStream(&stream);
    }
    return 0;
}

static int Dump(const char* image) {
    const int fd = open(image, O_RDONLY | O_CLOEXEC);  // no write capability at all
    if (fd < 0) { std::perror(image); return 2; }
    struct stat st{};
    fstat(fd, &st);
    FileDisk disk{fd};
    NtfsVolume volume;
    const int mount = volume.Mount({&disk, FileDisk::Read}, uint64_t(st.st_size));
    if (mount) { std::printf("{\"kind\":\"mount\",\"error\":%d}\n", mount); close(fd); return 0; }
    const NtfsVolumeInfo& info = volume.Info();
    uint64_t freeClusters = 0;
    const int freeError = volume.FreeClusters(&freeClusters);
    std::printf("{\"kind\":\"volume\",\"label\":%s,\"version\":\"%u.%u\",\"cluster\":%u,\"record\":%u,\"index\":%u,"
                "\"clusters\":%llu,\"free\":%llu,\"free_error\":%d,\"flags\":%u,\"dirty\":%d,\"hibernated\":%d}\n",
                Quote(info.label).c_str(), info.majorVersion, info.minorVersion, info.clusterSize, info.recordSize,
                info.indexBlockSize, (unsigned long long)info.totalClusters, (unsigned long long)freeClusters,
                freeError, info.volumeFlags, info.dirty, info.hibernated);
    std::vector<uint8_t> buffer(1 << 20);
    DumpTree(volume, NtfsVolume::RootRecord, "", buffer);
    // Path lookups, including "..", "." and missing names.
    const char* paths[] = {"/deep/level00/level01/../level01/./level02", "/missing", "/small/one/x", "",
                           "/case/README.txt", "/case/readme.txt"};
    for (const char* path : paths) {
        uint64_t record = 0;
        const int e = volume.LookupPath(path, &record);
        std::printf("{\"kind\":\"lookup\",\"path\":%s,\"error\":%d,\"ino\":%llu}\n", Quote(path).c_str(), e,
                    (unsigned long long)record);
    }
    const auto stats = volume.GetStats();
    std::printf("{\"kind\":\"stats\",\"reads\":%llu,\"bytes\":%llu,\"record_reads\":%llu,\"record_hits\":%llu,"
                "\"guard_violations\":%llu}\n",
                (unsigned long long)stats.deviceReads, (unsigned long long)stats.deviceBytes,
                (unsigned long long)stats.recordReads, (unsigned long long)stats.recordCacheHits,
                (unsigned long long)g_guardViolations);
    close(fd);
    return 0;
}

// ---------------------------------------------------------------- fuzz mode
// Corrupt a deterministic subset of sectors as they are read (the image file
// itself is opened read-only) and walk the whole volume. Run under
// ASan/UBSan: any crash, sanitizer report or hang is a parser bug.
struct FuzzDisk {
    int fd;
    uint64_t seed;
    static uint64_t Mix(uint64_t x) {
        x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; return x ^ (x >> 33);
    }
    static int Read(void* context, uint64_t offset, void* out, uint64_t length) {
        auto* disk = static_cast<FuzzDisk*>(context);
        const int n = FileDisk::Read(&disk->fd, offset, out, length);
        if (n < 0) return n;
        for (uint64_t sector = 0; sector < length / 512; ++sector) {
            const uint64_t h = Mix(disk->seed ^ Mix(offset / 512 + sector));
            if (h % (24ull << (disk->seed % 5))) continue; // 1/24 .. 1/384 of sectors
            uint8_t* bytes = static_cast<uint8_t*>(out) + sector * 512;
            const unsigned flips = 1 + (h >> 8) % 4;
            for (unsigned i = 0; i < flips; ++i) {
                const uint64_t r = Mix(h + i);
                bytes[r % 512] = (r >> 16) & 1 ? uint8_t(r >> 24) : uint8_t(bytes[r % 512] ^ (1u << ((r >> 9) % 8)));
            }
        }
        return n;
    }
};

static void FuzzWalk(NtfsVolume& volume, uint64_t directory, unsigned depth, std::vector<uint8_t>& buffer, unsigned& budget) {
    if (depth > 48 || !budget) return;
    std::vector<Child> children;
    if (volume.ReadDirectory(directory, Collect, &children)) return;
    for (const Child& child : children) {
        if (!budget) return;
        --budget;
        uint64_t looked;
        volume.Lookup(directory, child.name.data(), uint32_t(child.name.size()), &looked);
        NtfsStat st{};
        if (volume.Stat(child.record, &st)) continue;
        if (st.isDir) { FuzzWalk(volume, child.record, depth + 1, buffer, budget); continue; }
        NtfsStream stream{};
        if (volume.OpenData(child.record, &stream)) continue;
        for (uint64_t offset = 0; offset < (64ull << 20);) {
            const int n = volume.ReadStream(&stream, offset, buffer.data(), buffer.size());
            if (n <= 0) break;
            offset += uint64_t(n);
        }
        volume.CloseStream(&stream);
    }
}

static int Fuzz(const char* image, uint64_t first, uint64_t count) {
    const int fd = open(image, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { std::perror(image); return 2; }
    struct stat st{};
    fstat(fd, &st);
    std::vector<uint8_t> buffer(1 << 20);
    unsigned mounted = 0;
    uint64_t visited = 0;
    for (uint64_t seed = first; seed < first + count; ++seed) {
        FuzzDisk disk{fd, seed};
        NtfsVolume volume;
        if (volume.Mount({&disk, FuzzDisk::Read}, uint64_t(st.st_size)) == 0) {
            ++mounted;
            unsigned budget = 4000;
            FuzzWalk(volume, NtfsVolume::RootRecord, 0, buffer, budget);
            visited += 4000 - budget;
            uint64_t freeClusters;
            volume.FreeClusters(&freeClusters);
            uint64_t record;
            volume.LookupPath("/deep/level00/level01/../level01", &record);
        }
    }
    std::printf("fuzz: %llu seeds, %u mounted, %llu entries visited\n", (unsigned long long)count, mounted,
                (unsigned long long)visited);
    close(fd);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--dump") == 0) return Dump(argv[2]);
    if (argc == 5 && std::strcmp(argv[1], "--fuzz") == 0)
        return Fuzz(argv[2], std::strtoull(argv[3], nullptr, 0), std::strtoull(argv[4], nullptr, 0));
    TestUtf();
    TestLznt1();
    TestProbeAndRefusal();
    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::puts("test_ntfs_volume: PASS");
    return 0;
}
