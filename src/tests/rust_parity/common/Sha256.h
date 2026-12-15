#pragma once
// SHA-256 (FIPS 180-4) for the parity harness: golden replay checks a golden's
// digest against the one recorded in goldens/rust/GoldenDigests.sha256, so a
// byte flipped inside a frozen golden cannot pass as a self-consistent record.
// Not for kernel use; test_parity_sha256 checks it against the FIPS vectors.
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

namespace brook::parity {

constexpr size_t Sha256DigestBytes = 32;
constexpr size_t Sha256BlockBytes = 64;
// The message ends with 0x80, zero padding and its bit length as a big-endian u64.
constexpr size_t Sha256LengthFieldBytes = 8;
constexpr unsigned BitsPerByte = 8;

namespace sha256_detail {

constexpr uint32_t RoundConstants[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr uint32_t InitialState[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

inline uint32_t RotateRight(uint32_t value, unsigned count) { return (value >> count) | (value << (32 - count)); }

inline void Compress(uint32_t state[8], const uint8_t* block) {
    uint32_t schedule[64];
    for (unsigned index = 0; index < 16; index++) {
        schedule[index] = uint32_t(block[4 * index]) << 24 | uint32_t(block[4 * index + 1]) << 16 |
                          uint32_t(block[4 * index + 2]) << 8 | uint32_t(block[4 * index + 3]);
    }
    for (unsigned index = 16; index < 64; index++) {
        const uint32_t early = RotateRight(schedule[index - 15], 7) ^ RotateRight(schedule[index - 15], 18) ^
                               (schedule[index - 15] >> 3);
        const uint32_t late = RotateRight(schedule[index - 2], 17) ^ RotateRight(schedule[index - 2], 19) ^
                              (schedule[index - 2] >> 10);
        schedule[index] = schedule[index - 16] + early + schedule[index - 7] + late;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (unsigned index = 0; index < 64; index++) {
        const uint32_t sigmaE = RotateRight(e, 6) ^ RotateRight(e, 11) ^ RotateRight(e, 25);
        const uint32_t choose = (e & f) ^ (~e & g);
        const uint32_t first = h + sigmaE + choose + RoundConstants[index] + schedule[index];
        const uint32_t sigmaA = RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t second = sigmaA + majority;
        h = g; g = f; f = e; e = d + first; d = c; c = b; b = a; a = first + second;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

}  // namespace sha256_detail

// Lower-case hex SHA-256 of data[0, size).
inline std::string Sha256Hex(const uint8_t* data, size_t size) {
    uint32_t state[8];
    for (unsigned index = 0; index < 8; index++) state[index] = sha256_detail::InitialState[index];
    size_t whole = size / Sha256BlockBytes * Sha256BlockBytes;
    for (size_t offset = 0; offset < whole; offset += Sha256BlockBytes) sha256_detail::Compress(state, data + offset);
    // The tail plus padding is one block, or two when the length field no longer fits.
    std::vector<uint8_t> tail(data + whole, data + size);
    tail.push_back(0x80);
    while (tail.size() % Sha256BlockBytes != Sha256BlockBytes - Sha256LengthFieldBytes) tail.push_back(0);
    const uint64_t bits = uint64_t(size) * BitsPerByte;
    for (unsigned index = 0; index < Sha256LengthFieldBytes; index++) {
        tail.push_back(uint8_t(bits >> (BitsPerByte * (Sha256LengthFieldBytes - 1 - index))));
    }
    for (size_t offset = 0; offset < tail.size(); offset += Sha256BlockBytes) {
        sha256_detail::Compress(state, tail.data() + offset);
    }
    std::string text;
    char cell[9];
    for (unsigned index = 0; index < 8; index++) {
        std::snprintf(cell, sizeof cell, "%08x", state[index]);
        text += cell;
    }
    return text;
}

}  // namespace brook::parity
