// Batched BRKVOL1 block adapter (cryptvol_io.h): equivalence with the
// per-unit XTS layout, request batching, read-modify-write of partial units
// and plaintext hygiene of the staging buffer on failures.
#include "cryptvol_io.h"
#include "cryptvol_parallel.h"
extern "C" {
#include "../../shared/crypt/crypt_prims.h"
}

#include <cassert>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

using namespace brook;

namespace {
constexpr uint64_t U = CryptVolUnitBytes;
constexpr uint64_t Units = 600; // > 2 staging buffers of 256 units

struct Disk {
    brook_xts xts{};
    std::vector<uint8_t> cipher = std::vector<uint8_t>(Units * U);
    std::vector<uint32_t> readSizes, writeSizes; // in units
    int failReadAt = -1, failWriteAt = -1;       // request index that fails
    Disk() {
        uint8_t key[64];
        for (int i = 0; i < 64; ++i) key[i] = uint8_t(i * 7 + 3);
        assert(brook_xts_init(&xts, key) == 1);
    }
    int read(uint64_t unit, uint32_t count, uint8_t* out) {
        assert(count && unit + count <= Units);
        const int index = int(readSizes.size());
        readSizes.push_back(count);
        if (index == failReadAt) return -5;
        memcpy(out, cipher.data() + unit * U, uint64_t(count) * U);
        return 0;
    }
    int write(uint64_t unit, uint32_t count, uint8_t* data) {
        assert(count && unit + count <= Units);
        const int index = int(writeSizes.size());
        writeSizes.push_back(count);
        if (index == failWriteAt) return -5;
        memcpy(cipher.data() + unit * U, data, uint64_t(count) * U);
        return 0;
    }
    void decrypt(uint64_t unit, uint8_t* data) { brook_xts_decrypt(&xts, unit, data, U); }
    void encrypt(uint64_t unit, uint8_t* data) { brook_xts_encrypt(&xts, unit, data, U); }
    void wipe(void* data, size_t bytes) { brook_crypt_wipe(data, bytes); }
    CryptVolParallel* parallel = nullptr;
    static void RunXts(void* ctx, uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) {
        auto* disk = static_cast<Disk*>(ctx);
        for (uint32_t i = 0; i < count; ++i) {
            if (encrypt) brook_xts_encrypt(&disk->xts, unit + i, data + uint64_t(i) * U, U);
            else brook_xts_decrypt(&disk->xts, unit + i, data + uint64_t(i) * U, U);
        }
    }
    void transform(uint64_t unit, uint32_t count, uint8_t* data, bool encrypt) {
        if (parallel) parallel->Run(RunXts, this, unit, count, data, encrypt);
        else RunXts(this, unit, count, data, encrypt);
    }

    // Reference: per-unit decrypt of the whole image.
    std::vector<uint8_t> Plain() {
        auto plain = cipher;
        for (uint64_t u = 0; u < Units; ++u) brook_xts_decrypt(&xts, u, plain.data() + u * U, U);
        return plain;
    }
    void Load(const std::vector<uint8_t>& plain) {
        cipher = plain;
        for (uint64_t u = 0; u < Units; ++u) brook_xts_encrypt(&xts, u, cipher.data() + u * U, U);
    }
    void Clear() { readSizes.clear(); writeSizes.clear(); failReadAt = failWriteAt = -1; }
};

constexpr uint32_t StagingUnits = 256;
std::vector<uint8_t> g_staging(StagingUnits * U);

bool Contains(const std::vector<uint8_t>& hay, const uint8_t* needle, size_t n) {
    for (size_t i = 0; i + n <= hay.size(); ++i)
        if (!memcmp(hay.data() + i, needle, n)) return true;
    return false;
}

void TestBatching() {
    Disk disk;
    std::vector<uint8_t> model(Units * U);
    for (size_t i = 0; i < model.size(); ++i) model[i] = uint8_t(i * 31 + (i >> 12));
    disk.Load(model);

    // A 64 KiB aligned read is one lower request (was 16).
    std::vector<uint8_t> out(1 << 20);
    CryptVolIoStats stats;
    assert(!CryptVolReadSpan(disk, 8 * U, out.data(), 16 * U, g_staging.data(), StagingUnits, &stats));
    assert(disk.readSizes.size() == 1 && disk.readSizes[0] == 16);
    assert(!memcmp(out.data(), model.data() + 8 * U, 16 * U));
    assert(stats.lowerReads == 1 && stats.lowerReadUnits == 16);

    // A 1 MiB aligned read is one request; 1 MiB + 4 KiB is two.
    disk.Clear();
    assert(!CryptVolReadSpan(disk, 0, out.data(), 256 * U, g_staging.data(), StagingUnits));
    assert(disk.readSizes.size() == 1 && disk.readSizes[0] == 256);
    std::vector<uint8_t> big(257 * U);
    disk.Clear();
    assert(!CryptVolReadSpan(disk, 0, big.data(), 257 * U, g_staging.data(), StagingUnits));
    assert(disk.readSizes.size() == 2 && disk.readSizes[0] == 256 && disk.readSizes[1] == 1);
    assert(!memcmp(big.data(), model.data(), 257 * U));

    // A 1 MiB aligned write is one lower write and no reads.
    disk.Clear();
    std::vector<uint8_t> data(256 * U);
    for (size_t i = 0; i < data.size(); ++i) data[i] = uint8_t(i ^ 0x5a);
    assert(!CryptVolWriteSpan(disk, 4 * U, data.data(), data.size(), g_staging.data(), StagingUnits, &stats));
    assert(disk.readSizes.empty() && disk.writeSizes.size() == 1 && disk.writeSizes[0] == 256);
    memcpy(model.data() + 4 * U, data.data(), data.size());
    assert(disk.Plain() == model);

    // An unaligned 2-unit-spanning write reads both edge units once and
    // writes all three units in one request.
    disk.Clear();
    assert(!CryptVolWriteSpan(disk, 10 * U + 100, data.data(), 2 * U, g_staging.data(), StagingUnits, &stats));
    assert(disk.readSizes.size() == 2 && disk.writeSizes.size() == 1 && disk.writeSizes[0] == 3);
    memcpy(model.data() + 10 * U + 100, data.data(), 2 * U);
    assert(disk.Plain() == model);

    // A sub-unit write (an inode) is one read-modify-write of one unit.
    disk.Clear();
    assert(!CryptVolWriteSpan(disk, 20 * U + 256, data.data(), 128, g_staging.data(), StagingUnits));
    assert(disk.readSizes.size() == 1 && disk.writeSizes.size() == 1 && disk.writeSizes[0] == 1);
    memcpy(model.data() + 20 * U + 256, data.data(), 128);
    assert(disk.Plain() == model);

    // One-unit staging (allocation fallback) still produces the same image.
    disk.Clear();
    assert(!CryptVolWriteSpan(disk, 30 * U + 7, data.data(), 5 * U, g_staging.data(), 1));
    memcpy(model.data() + 30 * U + 7, data.data(), 5 * U);
    assert(disk.Plain() == model);
    for (auto n : disk.writeSizes) assert(n == 1);
}

void TestEdgeCache() {
    Disk disk;
    std::vector<uint8_t> model(Units * U, 0x33);
    disk.Load(model);
    std::vector<uint8_t> plain(CryptVolEdgeCache::Slots * U);
    CryptVolEdgeCache edge{plain.data()};
    uint8_t inode[128];
    // An append loop rewrites one inode per chunk: one read, then hits.
    for (int i = 0; i < 20; ++i) {
        memset(inode, i, sizeof inode);
        assert(!CryptVolWriteSpan(disk, 40 * U + 512, inode, sizeof inode, g_staging.data(), StagingUnits,
                                  nullptr, &edge));
        memcpy(model.data() + 40 * U + 512, inode, sizeof inode);
    }
    assert(disk.readSizes.size() == 1 && disk.writeSizes.size() == 20 && edge.hits == 19);
    assert(disk.Plain() == model);
    // A full-unit write over the cached unit replaces the remembered image.
    std::vector<uint8_t> full(2 * U, 0x99);
    assert(!CryptVolWriteSpan(disk, 39 * U, full.data(), full.size(), g_staging.data(), StagingUnits, nullptr, &edge));
    memcpy(model.data() + 39 * U, full.data(), full.size());
    assert(!edge.Holds(40));
    disk.Clear();
    assert(!CryptVolWriteSpan(disk, 40 * U + 512, inode, sizeof inode, g_staging.data(), StagingUnits, nullptr, &edge));
    memcpy(model.data() + 40 * U + 512, inode, sizeof inode);
    assert(disk.readSizes.size() == 1);
    assert(disk.Plain() == model);
    // A failed lower write forgets the unit: the next merge reads the device.
    disk.Clear();
    disk.failWriteAt = 0;
    memset(inode, 0xee, sizeof inode);
    assert(CryptVolWriteSpan(disk, 40 * U + 512, inode, sizeof inode, g_staging.data(), StagingUnits, nullptr,
                             &edge) == -5);
    assert(!edge.Holds(40) && disk.readSizes.empty());
    disk.Clear();
    assert(!CryptVolWriteSpan(disk, 40 * U + 640, inode, 16, g_staging.data(), StagingUnits, nullptr, &edge));
    memcpy(model.data() + 40 * U + 640, inode, 16);
    assert(disk.readSizes.size() == 1);
    assert(disk.Plain() == model);
}

// Inode and superblock writes alternate between two units: both stay cached.
void TestEdgeAlternation() {
    Disk disk;
    std::vector<uint8_t> model(Units * U, 0x44);
    disk.Load(model);
    std::vector<uint8_t> plain(CryptVolEdgeCache::Slots * U);
    CryptVolEdgeCache edge{plain.data()};
    uint8_t small[64];
    for (int i = 0; i < 10; ++i) {
        memset(small, i, sizeof small);
        const uint64_t at = (i & 1) ? 1024 + 80 : 50 * U + 256; // superblock / inode
        assert(!CryptVolWriteSpan(disk, at, small, sizeof small, g_staging.data(), StagingUnits, nullptr, &edge));
        memcpy(model.data() + at, small, sizeof small);
    }
    assert(disk.readSizes.size() == 2 && edge.hits == 8);
    // A third unit evicts the least recently used one.
    assert(!CryptVolWriteSpan(disk, 60 * U + 8, small, 8, g_staging.data(), StagingUnits, nullptr, &edge));
    memcpy(model.data() + 60 * U + 8, small, 8);
    assert(edge.Holds(60) && edge.Holds(0) && !edge.Holds(50));
    assert(disk.Plain() == model);
}

void TestRandomEquivalence(CryptVolParallel* parallel = nullptr) {
    Disk disk;
    disk.parallel = parallel;
    std::vector<uint8_t> model(Units * U);
    std::mt19937_64 rng(12);
    for (auto& b : model) b = uint8_t(rng());
    disk.Load(model);
    std::vector<uint8_t> buf(3 << 20);
    std::vector<uint8_t> edgePlain(CryptVolEdgeCache::Slots * U);
    CryptVolEdgeCache edge{edgePlain.data()};
    for (int round = 0; round < 400; ++round) {
        const uint64_t offset = rng() % (Units * U);
        uint64_t len = (rng() % 4 == 0) ? rng() % (2 * 1024 * 1024) : rng() % (3 * U);
        if (len > Units * U - offset) len = Units * U - offset;
        const uint32_t staging = (rng() % 5 == 0) ? 1 + uint32_t(rng() % 8) : StagingUnits;
        disk.Clear();
        if (rng() & 1) {
            for (uint64_t i = 0; i < len; ++i) buf[i] = uint8_t(rng());
            assert(!CryptVolWriteSpan(disk, offset, buf.data(), len, g_staging.data(), staging, nullptr,
                                      (round & 2) ? &edge : nullptr));
            if (!(round & 2)) edge.Drop(); // a write that bypasses the cache must drop it
            memcpy(model.data() + offset, buf.data(), len);
            // Each staged pass reads at most its two edge units.
            assert(disk.readSizes.size() <= 2 * disk.writeSizes.size());
        } else {
            assert(!CryptVolReadSpan(disk, offset, buf.data(), len, g_staging.data(), staging));
            assert(!memcmp(buf.data(), model.data() + offset, len));
        }
    }
    assert(disk.Plain() == model);
}

// Helper threads for CryptVolParallel: one wake counter per helper.
struct Helpers {
    CryptVolParallel& par;
    std::mutex m;
    std::condition_variable cv;
    unsigned pending[CryptVolParallel::MaxHelpers]{};
    bool stop = false, sleepy = false;
    std::vector<std::thread> threads;
    static Helpers* self;
    explicit Helpers(CryptVolParallel& p, uint32_t n, bool slow) : par(p), sleepy(slow) {
        self = this;
        par.helpers = n;
        par.wake = [](uint32_t h) {
            std::lock_guard<std::mutex> lock(self->m);
            ++self->pending[h];
            self->cv.notify_all();
        };
        par.relax = [] { std::this_thread::yield(); };
        for (uint32_t h = 0; h < n; ++h)
            threads.emplace_back([this, h] {
                for (;;) {
                    {
                        std::unique_lock<std::mutex> lock(m);
                        cv.wait(lock, [&] { return stop || pending[h]; });
                        if (stop) return;
                        --pending[h];
                    }
                    if (sleepy) std::this_thread::sleep_for(std::chrono::microseconds(200));
                    par.Work(h);
                }
            });
    }
    ~Helpers() {
        { std::lock_guard<std::mutex> lock(m); stop = true; cv.notify_all(); }
        for (auto& t : threads) t.join();
    }
};
Helpers* Helpers::self;

// Parallel transform: byte-identical to the serial path whether the helpers
// run the parts, arrive late (the caller claims them) or never run at all.
void TestParallel() {
    {
        CryptVolParallel par;
        Helpers helpers(par, 3, false);
        TestRandomEquivalence(&par);
        assert(par.stats.spans && par.stats.helperUnits + par.stats.claimedUnits > 0);
        std::printf("parallel: spans %llu helperUnits %llu claimedUnits %llu inlineUnits %llu\n",
                    (unsigned long long)par.stats.spans, (unsigned long long)par.stats.helperUnits,
                    (unsigned long long)par.stats.claimedUnits, (unsigned long long)par.stats.inlineUnits);
    }
    {
        CryptVolParallel par;
        Helpers helpers(par, 2, true);
        TestRandomEquivalence(&par);
        assert(par.stats.spans && par.stats.helperUnits + par.stats.claimedUnits > 0);
    }
    {
        // Helpers announced but never woken: the caller claims every part.
        CryptVolParallel par;
        par.helpers = 3;
        par.wake = [](uint32_t) {};
        TestRandomEquivalence(&par);
        assert(par.stats.spans && !par.stats.helperUnits && par.stats.claimedUnits);
        for (auto& job : par.jobs) assert(job.state == CryptVolCipherJob::Idle);
    }
    {
        // Split geometry: 256 units over 4 parts of 64; 40 units stay inline.
        CryptVolParallel par;
        par.helpers = 3;
        par.wake = [](uint32_t) {};
        Disk disk;
        std::vector<uint8_t> a(256 * U), b(256 * U);
        for (size_t i = 0; i < a.size(); ++i) a[i] = b[i] = uint8_t(i * 13);
        par.Run(Disk::RunXts, &disk, 77, 256, a.data(), true);
        Disk::RunXts(&disk, 77, 256, b.data(), true);
        assert(a == b && par.stats.claimedUnits == 192);
        par.Run(Disk::RunXts, &disk, 5, 40, a.data(), false);
        assert(par.stats.inlineUnits == 40 && par.stats.spans == 1);
    }
}

void TestFailures() {
    Disk disk;
    std::vector<uint8_t> model(Units * U, 0x11);
    disk.Load(model);
    std::vector<uint8_t> secret(8 * U);
    for (size_t i = 0; i < secret.size(); ++i) secret[i] = uint8_t(0xc0 + (i % 61));

    // Lower write failure: error returned, no plaintext left in staging.
    disk.Clear();
    disk.failWriteAt = 0;
    std::fill(g_staging.begin(), g_staging.end(), 0);
    assert(CryptVolWriteSpan(disk, 3 * U + 5, secret.data(), secret.size(), g_staging.data(), StagingUnits) == -5);
    assert(!Contains(g_staging, secret.data() + 64, 64));
    assert(disk.Plain() == model);

    // Edge read failure before the write: nothing written, staging wiped.
    disk.Clear();
    disk.failReadAt = 1; // the tail edge
    assert(CryptVolWriteSpan(disk, 3 * U + 5, secret.data(), secret.size(), g_staging.data(), StagingUnits) == -5);
    assert(disk.writeSizes.empty());
    for (auto b : g_staging) assert(b == 0);

    // Partial-unit read failure wipes staging; a decrypted read never leaves
    // plaintext in staging either.
    disk.Clear();
    std::vector<uint8_t> out(4 * U);
    assert(!CryptVolReadSpan(disk, 100, out.data(), 2 * U, g_staging.data(), StagingUnits));
    for (auto b : g_staging) assert(b == 0);
    disk.Clear();
    disk.failReadAt = 0;
    assert(CryptVolReadSpan(disk, 100, out.data(), 2 * U, g_staging.data(), StagingUnits) == -5);
    for (auto b : g_staging) assert(b == 0);

    // Later failure in a multi-pass write: earlier passes are committed in
    // ascending order, as with the per-unit adapter.
    disk.Clear();
    std::vector<uint8_t> big(300 * U, 0x77);
    disk.failWriteAt = 1;
    assert(CryptVolWriteSpan(disk, 0, big.data(), big.size(), g_staging.data(), StagingUnits) == -5);
    auto plain = disk.Plain();
    assert(!memcmp(plain.data(), big.data(), 256 * U));
    assert(plain[256 * U] == 0x11);
}
} // namespace

int main() {
    TestBatching();
    TestEdgeCache();
    TestEdgeAlternation();
    TestRandomEquivalence();
    TestFailures();
    TestParallel();
    std::puts("test_cryptvol_io: ok");
    return 0;
}
