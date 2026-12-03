// PNG encoder: round trip through an independent inflate (a puff-style
// decoder written here from RFC 1951, not shared with the encoder), check
// CRCs and Adler-32, and time a 4K screenshot-like frame.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include "png_encode.h"
using namespace brook;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {
// ---- inflate (oracle) ----------------------------------------------------
struct Inflate {
    const uint8_t* in = nullptr; size_t n = 0, pos = 0; uint32_t bitbuf = 0, bitcnt = 0;
    std::vector<uint8_t> out;
    bool bad = false;
    uint32_t bits(uint32_t need) {
        uint32_t v = bitbuf;
        while (bitcnt < need) {
            if (pos >= n) { bad = true; return 0; }
            v |= uint32_t(in[pos++]) << bitcnt; bitcnt += 8;
        }
        bitbuf = v >> need; bitcnt -= need;
        return v & ((1u << need) - 1);
    }
    struct Huff { uint16_t count[16]; uint16_t symbol[320]; };
    bool construct(Huff& h, const uint16_t* length, int count) {
        for (auto& c : h.count) c = 0;
        for (int s = 0; s < count; ++s) h.count[length[s]]++;
        if (h.count[0] == count) return true;
        int left = 1;
        for (int len = 1; len < 16; ++len) { left <<= 1; left -= h.count[len]; if (left < 0) return false; }
        uint16_t offs[16]; offs[1] = 0;
        for (int len = 1; len < 15; ++len) offs[len + 1] = offs[len] + h.count[len];
        for (int s = 0; s < count; ++s) if (length[s]) h.symbol[offs[length[s]]++] = uint16_t(s);
        return true;
    }
    int decode(const Huff& h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            code |= int(bits(1));
            const int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count; first += count; first <<= 1; code <<= 1;
        }
        bad = true; return -1;
    }
    bool codes(const Huff& lencode, const Huff& distcode) {
        static const uint16_t lbase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
        static const uint16_t lext[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
        static const uint16_t dbase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
        static const uint16_t dext[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
        for (;;) {
            int sym = decode(lencode);
            if (bad || sym < 0) return false;
            if (sym < 256) { out.push_back(uint8_t(sym)); continue; }
            if (sym == 256) return true;
            sym -= 257;
            if (sym >= 29) return false;
            const uint32_t len = lbase[sym] + bits(lext[sym]);
            const int ds = decode(distcode);
            if (ds < 0 || ds >= 30) return false;
            const uint32_t dist = dbase[ds] + bits(dext[ds]);
            if (dist > out.size()) return false;
            for (uint32_t i = 0; i < len; ++i) out.push_back(out[out.size() - dist]);
        }
    }
    bool dynamic() {
        static const uint8_t order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        const int nlen = int(bits(5)) + 257, ndist = int(bits(5)) + 1, ncode = int(bits(4)) + 4;
        if (nlen > 286 || ndist > 30) return false;
        uint16_t lengths[320] = {};
        for (int i = 0; i < ncode; ++i) lengths[order[i]] = uint16_t(bits(3));
        Huff lencode{}, distcode{};
        if (!construct(lencode, lengths, 19)) return false;
        int index = 0;
        while (index < nlen + ndist) {
            int sym = decode(lencode);
            if (sym < 0) return false;
            if (sym < 16) { lengths[index++] = uint16_t(sym); continue; }
            uint16_t len = 0; int rep;
            if (sym == 16) { if (!index) return false; len = lengths[index - 1]; rep = 3 + int(bits(2)); }
            else if (sym == 17) rep = 3 + int(bits(3));
            else rep = 11 + int(bits(7));
            if (index + rep > nlen + ndist) return false;
            while (rep--) lengths[index++] = len;
        }
        if (!lengths[256]) return false;
        if (!construct(lencode, lengths, nlen) || !construct(distcode, lengths + nlen, ndist)) return false;
        return codes(lencode, distcode);
    }
    bool run() {
        int last;
        do {
            last = int(bits(1));
            const uint32_t type = bits(2);
            if (type != 2) return false; // the encoder only writes dynamic blocks
            if (!dynamic()) return false;
        } while (!last && !bad);
        return !bad;
    }
};

uint32_t Crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) { c ^= p[i]; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1; }
    return c ^ 0xffffffffu;
}
uint32_t Be(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

bool Append(void* context, const uint8_t* data, uint32_t bytes) {
    auto* v = static_cast<std::vector<uint8_t>*>(context);
    v->insert(v->end(), data, data + bytes);
    return true;
}

uint8_t Unpaeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return uint8_t(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

// Decodes our PNG (RGB8, no interlace) back to 0x00RRGGBB and compares.
void Verify(const std::vector<uint8_t>& png, const std::vector<uint32_t>& pixels, uint32_t w, uint32_t h, uint32_t stride) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    CHECK(png.size() > 8 && !std::memcmp(png.data(), sig, 8));
    std::vector<uint8_t> z;
    size_t p = 8; bool end = false, header = false;
    while (p + 12 <= png.size()) {
        const uint32_t len = Be(&png[p]);
        CHECK(p + 12 + len <= png.size());
        const uint8_t* type = &png[p + 4];
        CHECK(Crc32(type, 4 + len) == Be(&png[p + 8 + len]));
        if (!std::memcmp(type, "IHDR", 4)) {
            CHECK(len == 13 && Be(type + 4) == w && Be(type + 8) == h && type[12] == 8 && type[13] == 2);
            header = true;
        } else if (!std::memcmp(type, "IDAT", 4)) z.insert(z.end(), type + 4, type + 4 + len);
        else if (!std::memcmp(type, "IEND", 4)) { end = true; CHECK(p + 12 == png.size()); }
        p += 12 + len;
    }
    CHECK(header && end);
    CHECK(z.size() > 6 && z[0] == 0x78 && ((z[0] << 8) | z[1]) % 31 == 0);
    Inflate inf;
    inf.in = z.data() + 2; inf.n = z.size() - 6;
    CHECK(inf.run());
    const auto& raw = inf.out;
    const size_t rowBytes = size_t(w) * 3;
    CHECK(raw.size() == h * (rowBytes + 1));
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    CHECK(((b << 16) | a) == Be(&z[z.size() - 4]));
    std::vector<uint8_t> prev(rowBytes, 0), cur(rowBytes);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t type = raw[y * (rowBytes + 1)];
        const uint8_t* f = &raw[y * (rowBytes + 1) + 1];
        CHECK(type <= 4);
        for (size_t i = 0; i < rowBytes; ++i) {
            const uint8_t left = i >= 3 ? cur[i - 3] : 0, up = prev[i], ul = i >= 3 ? prev[i - 3] : 0;
            uint8_t v = f[i];
            if (type == 1) v = uint8_t(v + left);
            else if (type == 2) v = uint8_t(v + up);
            else if (type == 3) v = uint8_t(v + (left + up) / 2);
            else if (type == 4) v = uint8_t(v + Unpaeth(left, up, ul));
            cur[i] = v;
        }
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t want = pixels[size_t(y) * stride + x] & 0xffffffu;
            const uint32_t got = uint32_t(cur[3 * x]) << 16 | uint32_t(cur[3 * x + 1]) << 8 | cur[3 * x + 2];
            if (want != got) { std::fprintf(stderr, "pixel %u,%u: %06x != %06x\n", x, y, got, want); std::abort(); }
        }
        std::swap(prev, cur);
    }
}

// Screenshot-like content: a gradient wallpaper, flat panels, text-like noise.
void Synthetic(std::vector<uint32_t>& px, uint32_t w, uint32_t h, uint32_t stride, uint32_t seed) {
    px.assign(size_t(stride) * h, 0);
    uint32_t r = seed;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v = 0xff000000u | ((x * 255 / (w ? w : 1)) << 16) | ((y * 255 / (h ? h : 1)) << 8) | 0x40;
            if (x > w / 8 && x < w / 2 && y > h / 8 && y < h / 2) v = 0xff202428u;
            if (x > w / 2 && y > h / 2) {
                r = r * 1103515245u + 12345u;
                v = (r >> 16) & 1 ? 0xffe0e0e0u : 0xff101010u;
            }
            if (y % 97 == 3) { r = r * 1103515245u + 12345u; v = r; }
            px[size_t(y) * stride + x] = v;
        }
}

void RoundTrip(uint32_t w, uint32_t h, uint32_t stride, uint32_t seed, PngEncoder& enc) {
    std::vector<uint32_t> px;
    Synthetic(px, w, h, stride, seed);
    std::vector<uint8_t> filtered(PngFilteredBytes(w, h)), png;
    CHECK(enc.Encode(px.data(), stride, w, h, filtered.data(), {&png, Append}));
    CHECK(enc.outputBytes == png.size());
    Verify(png, px, w, h, stride);
}
} // namespace

int main() {
    auto enc = std::make_unique<PngEncoder>();
    // Edge sizes, odd strides and pure noise (no matches at all).
    RoundTrip(1, 1, 1, 1, *enc);
    RoundTrip(2, 3, 5, 2, *enc);
    RoundTrip(17, 9, 17, 3, *enc);
    RoundTrip(333, 211, 340, 4, *enc);
    {
        std::vector<uint32_t> noise(64 * 64);
        uint32_t r = 7;
        for (auto& v : noise) { r = r * 1664525u + 1013904223u; v = r; }
        std::vector<uint8_t> filtered(PngFilteredBytes(64, 64)), png;
        CHECK(enc->Encode(noise.data(), 64, 64, 64, filtered.data(), {&png, Append}));
        Verify(png, noise, 64, 64, 64);
        std::vector<uint32_t> flat(300 * 200, 0xff336699u);
        png.clear(); filtered.assign(PngFilteredBytes(300, 200), 0);
        CHECK(enc->Encode(flat.data(), 300, 300, 200, filtered.data(), {&png, Append}));
        Verify(png, flat, 300, 200, 300);
        CHECK(png.size() < 2000); // a flat frame is tiny
    }
    // A failing sink aborts.
    {
        std::vector<uint32_t> px(16 * 16, 0);
        std::vector<uint8_t> filtered(PngFilteredBytes(16, 16));
        CHECK(!enc->Encode(px.data(), 16, 16, 16, filtered.data(), {nullptr, [](void*, const uint8_t*, uint32_t) { return false; }}));
        CHECK(!enc->Encode(px.data(), 15, 16, 16, filtered.data(), {nullptr, Append})); // stride < width
    }
    // 4K: correctness, size and time (budget: well under 1 s with -O2).
    {
        const uint32_t w = 3840, h = 2160;
        std::vector<uint32_t> px;
        Synthetic(px, w, h, w, 11);
        std::vector<uint8_t> filtered(PngFilteredBytes(w, h)), png;
        png.reserve(16u << 20);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(enc->Encode(px.data(), w, w, h, filtered.data(), {&png, Append}));
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("4K synthetic: %zu bytes (%.1f%% of raw RGB), %lld ms, %llu blocks\n", png.size(),
                    100.0 * double(png.size()) / (double(w) * h * 3), (long long)ms, (unsigned long long)enc->blocks);
        Verify(png, px, w, h, w);
        CHECK(png.size() < size_t(w) * h * 3 / 3);
        CHECK(ms < 2000); // generous for a loaded host; the kernel target is < 1 s
    }
    std::puts("test_png_encode: ok");
    return 0;
}
