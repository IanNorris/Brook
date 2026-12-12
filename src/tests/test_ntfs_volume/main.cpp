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

struct FileDisk {
    int fd;
    static int Read(void* context, uint64_t offset, void* out, uint64_t length) {
        auto* disk = static_cast<FileDisk*>(context);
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
        BrookSha256 hash;
        BrookShaInit(&hash);
        uint64_t offset = 0;
        int readError = 0;
        static const uint64_t chunks[] = {1000, 65536, 333333, 4096, 1 << 20};
        for (unsigned i = 0;; ++i) {
            const int n = volume.ReadStream(&stream, offset, buffer.data(), chunks[i % 5]);
            if (n < 0) { readError = n; break; }
            if (!n) break;
            BrookShaAdd(&hash, buffer.data(), uint64_t(n));
            offset += uint64_t(n);
        }
        uint8_t digest[32];
        BrookShaFinish(&hash, digest);
        std::printf(",\"kind\":\"file\",\"open\":0,\"read\":%d,\"bytes\":%llu,\"runs\":%u,\"resident\":%d,"
                    "\"stream_compressed\":%d,\"sha256\":\"%s\"}\n",
                    readError, (unsigned long long)offset, stream.runCount, stream.resident ? 1 : 0,
                    stream.compressed ? 1 : 0, Hex(digest).c_str());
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
    std::printf("{\"kind\":\"stats\",\"reads\":%llu,\"bytes\":%llu,\"record_reads\":%llu,\"record_hits\":%llu}\n",
                (unsigned long long)stats.deviceReads, (unsigned long long)stats.deviceBytes,
                (unsigned long long)stats.recordReads, (unsigned long long)stats.recordCacheHits);
    close(fd);
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--dump") == 0) return Dump(argv[2]);
    TestUtf();
    TestLznt1();
    TestProbeAndRefusal();
    if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    std::puts("test_ntfs_volume: PASS");
    return 0;
}
