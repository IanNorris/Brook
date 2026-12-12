// AES-NI XTS must match the bitsliced brook_xts byte for byte (same tweak,
// same K1 || K2 layout), in both directions, for any unit number.
extern "C" {
#include "../../shared/crypt/crypt_prims.h"
#include "../../shared/crypt/xts_aesni.h"
}

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

int main() {
    if (!brook_aesni_available()) {
        std::puts("test_xts_aesni: host has no AES-NI; skipped");
        return 0;
    }
    std::mt19937_64 rng(2026);
    for (int round = 0; round < 64; ++round) {
        uint8_t key[64];
        for (auto& b : key) b = uint8_t(rng());
        brook_xts soft{};
        brook_xts_aesni hard{};
        assert(brook_xts_init(&soft, key) == 1);
        assert(brook_xts_aesni_init(&hard, key) == 1);
        const uint64_t unit = round < 4 ? uint64_t(round) : round == 4 ? ~uint64_t{0} : rng();
        const size_t len = round % 3 == 0 ? 4096 : 16 * (1 + rng() % 300);
        std::vector<uint8_t> plain(len), a, b;
        for (auto& x : plain) x = uint8_t(rng());
        a = plain;
        b = plain;
        brook_xts_encrypt(&soft, unit, a.data(), len);
        brook_xts_aesni_encrypt(&hard, unit, b.data(), len);
        assert(a == b && a != plain);
        brook_xts_aesni_decrypt(&hard, unit, b.data(), len);
        assert(b == plain);
        brook_xts_decrypt(&soft, unit, a.data(), len);
        assert(a == plain);
    }
    // K1 == K2 is refused like brook_xts_init.
    uint8_t same[64]{};
    brook_xts_aesni refused{};
    assert(brook_xts_aesni_init(&refused, same) == 0);

    // Throughput note for the log (not asserted).
    uint8_t key[64];
    for (int i = 0; i < 64; ++i) key[i] = uint8_t(i + 1);
    brook_xts soft{};
    brook_xts_aesni hard{};
    brook_xts_init(&soft, key);
    brook_xts_aesni_init(&hard, key);
    std::vector<uint8_t> buf(4096);
    auto rate = [&](auto fn, int units) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < units; ++i) fn(uint64_t(i));
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        return units * 4096.0 / s / 1e6;
    };
    const double sw = rate([&](uint64_t u) { brook_xts_decrypt(&soft, u, buf.data(), 4096); }, 2048);
    const double hw = rate([&](uint64_t u) { brook_xts_aesni_decrypt(&hard, u, buf.data(), 4096); }, 65536);
    std::printf("test_xts_aesni: ok (decrypt software %.0f MB/s, AES-NI %.0f MB/s)\n", sw, hw);
    return 0;
}
