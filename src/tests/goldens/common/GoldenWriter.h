#pragma once
// Host-only helpers for capturing C++ behaviour as golden files that the Rust
// port must reproduce byte for byte. See docs/brook/RustGoldens.md for the format.
//
// File layout (all integers little-endian):
//   magic            8 bytes  "BRKGOLD1"
//   source sha256   32 bytes  of the C++ source the capture ran against (provenance only)
//   corpus seed      u64
//   record count     u64
//   records          u32 length, then that many bytes, repeated
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace brook::golden {

constexpr char GoldenMagic[8] = {'B', 'R', 'K', 'G', 'O', 'L', 'D', '1'};
constexpr size_t SourceDigestBytes = 32;

// Fixed-seed generator so a capture is reproducible across hosts and compilers.
// Never call it twice within one expression or argument list: evaluation order is
// unspecified, and clang and GCC differ. Draw each value in its own statement.
class SplitMix64 {
public:
    explicit SplitMix64(uint64_t seed) : state_(seed) {}
    uint64_t Next() {
        uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint32_t NextU32() { return static_cast<uint32_t>(Next() >> 32); }
    // Modulo bias is irrelevant for a test corpus.
    uint64_t NextBelow(uint64_t bound) { return Next() % bound; }
private:
    uint64_t state_;
};

// Values that tend to expose boundary bugs; every corpus should include them.
constexpr uint32_t EdgeU32[] = {
    0u, 1u, 2u, 3u, 0x7fu, 0x80u, 0xffu, 0x7fffu, 0x8000u, 0xffffu,
    0x7fffffffu, 0x80000000u, 0x80000001u, 0xfffffffeu, 0xffffffffu};
constexpr int64_t EdgeI64[] = {
    0, 1, -1, 2, -2, 0x7fffffffLL, 0x80000000LL, -0x80000000LL, -0x80000001LL,
    0xffffffffLL, 0x100000000LL, INT64_MAX, INT64_MIN};

// Builds one record's bytes with fixed-width little-endian fields.
class Record {
public:
    Record& U8(uint8_t v) { bytes_.push_back(v); return *this; }
    Record& Bool(bool v) { return U8(v ? 1 : 0); }
    Record& U32(uint32_t v) { for (int i = 0; i < 4; i++) U8(uint8_t(v >> (8 * i))); return *this; }
    Record& U64(uint64_t v) { for (int i = 0; i < 8; i++) U8(uint8_t(v >> (8 * i))); return *this; }
    Record& I64(int64_t v) { return U64(static_cast<uint64_t>(v)); }
    const std::vector<uint8_t>& Bytes() const { return bytes_; }
private:
    std::vector<uint8_t> bytes_;
};

class GoldenWriter {
public:
    // sourceSha256Hex is 64 hex characters, supplied by scripts/rust_golden.py.
    GoldenWriter(const std::string& sourceSha256Hex, uint64_t seed) : seed_(seed) {
        if (sourceSha256Hex.size() != SourceDigestBytes * 2) Fail("source sha256 must be 64 hex characters");
        for (size_t i = 0; i < SourceDigestBytes; i++) {
            digest_[i] = uint8_t(HexNibble(sourceSha256Hex[2 * i]) << 4 | HexNibble(sourceSha256Hex[2 * i + 1]));
        }
    }
    void Add(const Record& record) {
        const auto& b = record.Bytes();
        Put32(static_cast<uint32_t>(b.size()));
        out_.insert(out_.end(), b.begin(), b.end());
        count_++;
    }
    // Writes the finished file; the count is only known at the end.
    void WriteTo(const std::string& path) const {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) Fail("cannot open output file");
        std::vector<uint8_t> head(GoldenMagic, GoldenMagic + sizeof GoldenMagic);
        head.insert(head.end(), digest_, digest_ + SourceDigestBytes);
        for (int i = 0; i < 8; i++) head.push_back(uint8_t(seed_ >> (8 * i)));
        for (int i = 0; i < 8; i++) head.push_back(uint8_t(count_ >> (8 * i)));
        const bool ok = std::fwrite(head.data(), 1, head.size(), f) == head.size() &&
                        std::fwrite(out_.data(), 1, out_.size(), f) == out_.size();
        if (std::fclose(f) != 0 || !ok) Fail("short write");
    }
private:
    static void Fail(const char* why) { std::fprintf(stderr, "GoldenWriter: %s\n", why); std::exit(2); }
    static uint8_t HexNibble(char c) {
        if (c >= '0' && c <= '9') return uint8_t(c - '0');
        if (c >= 'a' && c <= 'f') return uint8_t(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return uint8_t(c - 'A' + 10);
        Fail("bad hex digit");
        return 0;
    }
    void Put32(uint32_t v) { for (int i = 0; i < 4; i++) out_.push_back(uint8_t(v >> (8 * i))); }
    uint64_t seed_;
    uint64_t count_ = 0;
    uint8_t digest_[SourceDigestBytes] = {};
    std::vector<uint8_t> out_;
};

}  // namespace brook::golden
