#pragma once
// A small, fast PNG encoder for screenshots. Freestanding: no allocation and
// no kernel dependencies, so the kernel's snip worker and host tests share it.
//
// 8-bit RGB from 0x00RRGGBB pixels. Each row takes the PNG filter (None, Sub,
// Up or Paeth) with the smallest sum of absolute values; the filtered image is
// deflated with hash-chain LZ77 matching and per-block dynamic Huffman codes.
// Screenshots (flat chrome, text, gradients) compress well and a 4K frame
// encodes in a fraction of a second.
//
// The caller provides the encoder state (PngEncoder, about 0.5 MB: allocate
// it, don't put it on a stack), a buffer for the filtered image of
// PngFilteredBytes(w, h) and a sink that receives the file in pieces.
#include <stdint.h>
#include <stddef.h>

namespace brook {

struct PngSink {
    void* context;
    // Appends bytes to the file; false aborts the encode.
    bool (*write)(void* context, const uint8_t* data, uint32_t bytes);
};

inline uint64_t PngFilteredBytes(uint32_t width, uint32_t height) {
    return uint64_t(height) * (1 + uint64_t(width) * 3);
}

class PngEncoder {
public:
    // Returns false on a sink failure or bad dimensions.
    bool Encode(const uint32_t* pixels, uint32_t stride, uint32_t width, uint32_t height,
                uint8_t* filtered, PngSink sink) {
        if (!pixels || !filtered || !sink.write || !width || !height || stride < width ||
            width > 16384 || height > 16384) return false;
        Init(sink);
        static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
        if (!Raw(signature, 8)) return false;
        uint8_t ihdr[13];
        Be32(ihdr, width); Be32(ihdr + 4, height);
        ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
        if (!Chunk("IHDR", ihdr, 13)) return false;
        const uint64_t bytes = Filter(pixels, stride, width, height, filtered);
        // zlib stream: deflate, 32 KiB window, no dictionary.
        ZByte(0x78); ZByte(0x01);
        Deflate(filtered, bytes);
        const uint32_t adler = Adler32(filtered, bytes);
        uint8_t tail[4]; Be32(tail, adler);
        for (uint8_t b : tail) ZByte(b);
        if (!FlushIdat() || m_failed) return false;
        return Chunk("IEND", nullptr, 0);
    }

    // Statistics of the last encode.
    uint64_t literals = 0, matches = 0, blocks = 0, outputBytes = 0;

private:
    static constexpr uint32_t WindowSize = 32768, WindowMask = WindowSize - 1;
    static constexpr uint32_t HashBits = 15, HashSize = 1u << HashBits;
    static constexpr uint32_t Nil = 0xffffffffu;
    static constexpr uint32_t BlockSymbols = 49152;
    static constexpr uint32_t IdatBytes = 65536;
    static constexpr uint32_t MaxChain = 12, NiceLength = 96, InsertLimit = 24;

    // ---- output: IDAT chunks around a zlib byte stream -------------------
    void Init(PngSink sink) {
        // Every field is set here: the state may live in uninitialised memory.
        m_sink = sink; m_failed = false; m_idatUsed = 0; m_bits = 0; m_bitCount = 0; m_symbols = 0;
        m_curRow = m_rowA; m_prevRowPtr = m_rowB;
        literals = matches = blocks = outputBytes = 0;
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            m_crc[n] = c;
        }
        BuildLengthTables();
    }
    static void Be32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
    uint32_t Crc(uint32_t crc, const uint8_t* p, uint32_t n) const {
        for (uint32_t i = 0; i < n; ++i) crc = m_crc[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
        return crc;
    }
    bool Raw(const uint8_t* p, uint32_t n) {
        if (m_failed) return false;
        if (n && !m_sink.write(m_sink.context, p, n)) m_failed = true;
        outputBytes += n;
        return !m_failed;
    }
    bool Chunk(const char* type, const uint8_t* data, uint32_t n) {
        uint8_t head[8];
        Be32(head, n);
        for (int i = 0; i < 4; ++i) head[4 + i] = uint8_t(type[i]);
        uint32_t crc = Crc(0xffffffffu, head + 4, 4);
        crc = Crc(crc, data, n) ^ 0xffffffffu;
        uint8_t tail[4]; Be32(tail, crc);
        return Raw(head, 8) && Raw(data, n) && Raw(tail, 4);
    }
    bool FlushIdat() {
        if (!m_idatUsed) return !m_failed;
        const bool ok = Chunk("IDAT", m_idat, m_idatUsed);
        m_idatUsed = 0;
        return ok;
    }
    void ZByte(uint8_t b) {
        m_idat[m_idatUsed++] = b;
        if (m_idatUsed == IdatBytes) FlushIdat();
    }
    // LSB-first bit writer feeding the zlib stream.
    void Bits(uint32_t value, uint32_t count) {
        m_bits |= uint64_t(value) << m_bitCount;
        m_bitCount += count;
        while (m_bitCount >= 8) { ZByte(uint8_t(m_bits)); m_bits >>= 8; m_bitCount -= 8; }
    }
    void AlignByte() { if (m_bitCount) Bits(0, 8 - m_bitCount); }

    // ---- filtering --------------------------------------------------------
    static uint32_t Abs8(uint8_t v) { return v < 128 ? v : 256 - v; }
    static uint8_t Paeth(int a, int b, int c) {
        const int p = a + b - c;
        const int pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
        return uint8_t(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
    }
    uint64_t Filter(const uint32_t* pixels, uint32_t stride, uint32_t width, uint32_t height, uint8_t* out) {
        const uint32_t rowBytes = width * 3;
        // The unfiltered row is built in the output row's place (after its
        // filter byte), the previous unfiltered row lives in m_prevRow.
        uint8_t* prev = nullptr;
        for (uint32_t y = 0; y < height; ++y) {
            uint8_t* row = out + uint64_t(y) * (rowBytes + 1);
            uint8_t* cur = m_curRow;
            const uint32_t* src = pixels + uint64_t(y) * stride;
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t p = src[x];
                cur[3 * x] = uint8_t(p >> 16); cur[3 * x + 1] = uint8_t(p >> 8); cur[3 * x + 2] = uint8_t(p);
            }
            // Estimate each filter by its sum of absolute residuals.
            uint32_t sNone = 0, sSub = 0, sUp = 0, sPaeth = 0;
            for (uint32_t i = 0; i < rowBytes; ++i) {
                const uint8_t v = cur[i], a = i >= 3 ? cur[i - 3] : 0;
                const uint8_t b = prev ? prev[i] : 0, c = prev && i >= 3 ? prev[i - 3] : 0;
                sNone += Abs8(v);
                sSub += Abs8(uint8_t(v - a));
                sUp += Abs8(uint8_t(v - b));
                sPaeth += Abs8(uint8_t(v - Paeth(a, b, c)));
            }
            uint8_t type = 0; uint32_t best = sNone;
            if (sSub < best) { best = sSub; type = 1; }
            if (prev && sUp < best) { best = sUp; type = 2; }
            if (prev && sPaeth < best) { best = sPaeth; type = 4; }
            row[0] = type;
            uint8_t* f = row + 1;
            for (uint32_t i = 0; i < rowBytes; ++i) {
                const uint8_t v = cur[i], a = i >= 3 ? cur[i - 3] : 0;
                const uint8_t b = prev ? prev[i] : 0, c = prev && i >= 3 ? prev[i - 3] : 0;
                f[i] = type == 0 ? v : type == 1 ? uint8_t(v - a) : type == 2 ? uint8_t(v - b) : uint8_t(v - Paeth(a, b, c));
            }
            // Swap: this row becomes the previous one.
            uint8_t* t = m_curRow; m_curRow = m_prevRowPtr; m_prevRowPtr = t;
            prev = m_prevRowPtr;
        }
        m_curRow = m_rowA; m_prevRowPtr = m_rowB;
        return uint64_t(height) * (rowBytes + 1);
    }

    static uint32_t Adler32(const uint8_t* p, uint64_t n) {
        uint32_t a = 1, b = 0;
        while (n) {
            uint32_t chunk = n > 5552 ? 5552 : uint32_t(n);
            n -= chunk;
            while (chunk--) { a += *p++; b += a; }
            a %= 65521; b %= 65521;
        }
        return (b << 16) | a;
    }

    // ---- deflate ------------------------------------------------------------
    void BuildLengthTables() {
        static const uint16_t lengthBase[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
        static const uint8_t lengthExtra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
        static const uint16_t distBase[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
        static const uint8_t distExtra[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
        for (int c = 0; c < 29; ++c) {
            m_lengthBase[c] = lengthBase[c]; m_lengthExtra[c] = lengthExtra[c];
            const int end = c == 28 ? 259 : c == 27 ? 258 : lengthBase[c + 1];
            for (int l = lengthBase[c]; l < end; ++l) m_lengthCode[l] = uint8_t(c);
        }
        for (int c = 0; c < 30; ++c) { m_distBase[c] = distBase[c]; m_distExtra[c] = distExtra[c]; }
        // Distances 1..256 directly, larger ones by 128-wide buckets (zlib's
        // trick: codes above 15 cover whole multiples of 128).
        for (uint32_t d = 1, c = 0; d <= 256; ++d) { while (c < 29 && distBase[c + 1] <= d) ++c; m_distSmall[d] = uint8_t(c); }
        for (uint32_t b = 2, c = 0; b < 256; ++b) {
            const uint32_t d = b * 128 + 1;
            while (c < 29 && distBase[c + 1] <= d) ++c;
            m_distLarge[b] = uint8_t(c);
        }
    }
    uint32_t DistCode(uint32_t d) const { return d <= 256 ? m_distSmall[d] : m_distLarge[(d - 1) >> 7]; }
    void Deflate(const uint8_t* data, uint64_t n) {
        for (uint32_t i = 0; i < HashSize; ++i) m_head[i] = Nil;
        m_symbols = 0;
        uint64_t pos = 0;
        auto hashAt = [&](uint64_t p) {
            const uint32_t v = uint32_t(data[p]) | uint32_t(data[p + 1]) << 8 | uint32_t(data[p + 2]) << 16 | uint32_t(data[p + 3]) << 24;
            return (v * 2654435761u) >> (32 - HashBits);
        };
        auto insert = [&](uint64_t p) {
            const uint32_t h = hashAt(p);
            m_prev[p & WindowMask] = m_head[h];
            m_head[h] = uint32_t(p);
            return h;
        };
        // Positions are 32-bit: inputs are bounded by 16384 x 16384 x 3.
        while (pos < n) {
            uint32_t best = 0, bestDist = 0;
            if (pos + 4 <= n) {
                const uint32_t h = hashAt(pos);
                uint32_t cand = m_head[h];
                m_prev[pos & WindowMask] = cand;
                m_head[h] = uint32_t(pos);
                const uint32_t limit = n - pos > 258 ? 258 : uint32_t(n - pos);
                for (uint32_t chain = MaxChain; cand != Nil && chain; --chain) {
                    if (cand >= pos || pos - cand > WindowSize) break;
                    const uint8_t* a = data + cand;
                    const uint8_t* b = data + pos;
                    if (best >= limit) break;
                    if (a[best] == b[best] && a[0] == b[0]) {
                        uint32_t len = 0;
                        while (len < limit && a[len] == b[len]) ++len;
                        if (len > best) { best = len; bestDist = uint32_t(pos - cand); if (len >= NiceLength) break; }
                    }
                    const uint32_t next = m_prev[cand & WindowMask];
                    if (next == Nil || next >= cand) break;
                    cand = next;
                }
            }
            if (best >= 4) {
                m_symbolBuffer[m_symbols++] = 0x80000000u | (best << 16) | bestDist;
                ++matches;
                if (best <= InsertLimit)
                    for (uint64_t p = pos + 1; p < pos + best && p + 4 <= n; ++p) insert(p);
                pos += best;
            } else {
                m_symbolBuffer[m_symbols++] = data[pos];
                ++literals;
                ++pos;
            }
            if (m_symbols == BlockSymbols) FlushBlock(false);
        }
        FlushBlock(true);
        AlignByte();
    }

    // Huffman code lengths for freq[0..count), limited to maxBits.
    void BuildLengths(const uint32_t* freqIn, uint32_t count, uint32_t maxBits, uint8_t* lengths) {
        uint32_t freq[288];
        uint32_t used = 0;
        for (uint32_t i = 0; i < count; ++i) { freq[i] = freqIn[i]; lengths[i] = 0; if (freq[i]) ++used; }
        // At least two codes, so every code is complete.
        for (uint32_t i = 0; used < 2 && i < count; ++i) if (!freq[i]) { freq[i] = 1; ++used; }
        for (;;) {
            // Leaves sorted by frequency (insertion sort: at most 286).
            uint32_t leaves = 0;
            for (uint32_t i = 0; i < count; ++i) {
                if (!freq[i]) continue;
                uint32_t j = leaves++;
                while (j && freq[m_order[j - 1]] > freq[i]) { m_order[j] = m_order[j - 1]; --j; }
                m_order[j] = uint16_t(i);
            }
            // Two-queue Huffman: nodes 0..leaves-1 are leaves, then internal.
            for (uint32_t i = 0; i < leaves; ++i) m_weight[i] = freq[m_order[i]];
            uint32_t leaf = 0, inner = leaves, next = leaves;
            auto take = [&]() {
                if (leaf < leaves && (inner >= next || m_weight[leaf] <= m_weight[inner])) return leaf++;
                return inner++;
            };
            while (next < 2 * leaves - 1) {
                const uint32_t a = take(), b = take();
                m_weight[next] = m_weight[a] + m_weight[b];
                m_parent[a] = m_parent[b] = uint16_t(next);
                ++next;
            }
            // Depths from the root down (parents always have larger indices).
            m_depth[2 * leaves - 2] = 0;
            uint32_t deepest = 0;
            for (int i = int(2 * leaves) - 3; i >= 0; --i) {
                m_depth[i] = uint8_t(m_depth[m_parent[i]] + 1);
                if (uint32_t(i) < leaves && m_depth[i] > deepest) deepest = m_depth[i];
            }
            if (deepest <= maxBits) {
                for (uint32_t i = 0; i < leaves; ++i) lengths[m_order[i]] = m_depth[i];
                return;
            }
            // Too deep: flatten the distribution and retry.
            for (uint32_t i = 0; i < count; ++i) if (freq[i]) freq[i] = (freq[i] >> 1) | 1;
        }
    }
    static void BuildCodes(const uint8_t* lengths, uint32_t count, uint16_t* codes) {
        uint16_t blCount[16] = {}, next[16] = {};
        for (uint32_t i = 0; i < count; ++i) ++blCount[lengths[i]];
        blCount[0] = 0;
        uint32_t code = 0;
        for (int bits = 1; bits < 16; ++bits) { code = (code + blCount[bits - 1]) << 1; next[bits] = uint16_t(code); }
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t len = lengths[i];
            if (!len) { codes[i] = 0; continue; }
            uint32_t c = next[len]++, r = 0;
            for (uint32_t b = 0; b < len; ++b) { r = (r << 1) | (c & 1); c >>= 1; }
            codes[i] = uint16_t(r);
        }
    }

    void FlushBlock(bool last) {
        uint32_t litFreq[286] = {}, distFreq[30] = {};
        for (uint32_t i = 0; i < m_symbols; ++i) {
            const uint32_t s = m_symbolBuffer[i];
            if (s & 0x80000000u) {
                ++litFreq[257 + m_lengthCode[(s >> 16) & 0x1ff]];
                ++distFreq[DistCode(s & 0xffff)];
            } else ++litFreq[s];
        }
        litFreq[256] = 1;
        uint8_t lens[286 + 30];
        BuildLengths(litFreq, 286, 15, lens);
        BuildLengths(distFreq, 30, 15, lens + 286);
        uint32_t hlit = 286, hdist = 30;
        while (hlit > 257 && !lens[hlit - 1]) --hlit;
        while (hdist > 1 && !lens[286 + hdist - 1]) --hdist;
        // Run-length code the concatenated lengths (RFC 1951 3.2.7).
        uint8_t all[286 + 30];
        uint32_t total = 0;
        for (uint32_t i = 0; i < hlit; ++i) all[total++] = lens[i];
        for (uint32_t i = 0; i < hdist; ++i) all[total++] = lens[286 + i];
        uint16_t rle[316]; uint8_t rleExtra[316];
        uint32_t rleCount = 0, clFreq[19] = {};
        for (uint32_t i = 0; i < total;) {
            const uint8_t v = all[i];
            uint32_t run = 1;
            while (i + run < total && all[i + run] == v) ++run;
            uint32_t left = run;
            if (v == 0) {
                while (left >= 11) { const uint32_t r = left > 138 ? 138 : left; rle[rleCount] = 18; rleExtra[rleCount++] = uint8_t(r - 11); ++clFreq[18]; left -= r; }
                if (left >= 3) { rle[rleCount] = 17; rleExtra[rleCount++] = uint8_t(left - 3); ++clFreq[17]; left = 0; }
                while (left--) { rle[rleCount] = 0; rleExtra[rleCount++] = 0; ++clFreq[0]; }
            } else {
                rle[rleCount] = v; rleExtra[rleCount++] = 0; ++clFreq[v]; --left;
                while (left >= 3) { const uint32_t r = left > 6 ? 6 : left; rle[rleCount] = 16; rleExtra[rleCount++] = uint8_t(r - 3); ++clFreq[16]; left -= r; }
                while (left--) { rle[rleCount] = v; rleExtra[rleCount++] = 0; ++clFreq[v]; }
            }
            i += run;
        }
        uint8_t clLens[19];
        BuildLengths(clFreq, 19, 7, clLens);
        uint16_t clCodes[19];
        BuildCodes(clLens, 19, clCodes);
        static const uint8_t order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        uint32_t hclen = 19;
        while (hclen > 4 && !clLens[order[hclen - 1]]) --hclen;

        uint16_t litCodes[286], distCodes[30];
        BuildCodes(lens, 286, litCodes);
        BuildCodes(lens + 286, 30, distCodes);

        Bits(last ? 1 : 0, 1);
        Bits(2, 2); // dynamic Huffman
        Bits(hlit - 257, 5); Bits(hdist - 1, 5); Bits(hclen - 4, 4);
        for (uint32_t i = 0; i < hclen; ++i) Bits(clLens[order[i]], 3);
        for (uint32_t i = 0; i < rleCount; ++i) {
            const uint32_t s = rle[i];
            Bits(clCodes[s], clLens[s]);
            if (s == 16) Bits(rleExtra[i], 2);
            else if (s == 17) Bits(rleExtra[i], 3);
            else if (s == 18) Bits(rleExtra[i], 7);
        }
        for (uint32_t i = 0; i < m_symbols; ++i) {
            const uint32_t s = m_symbolBuffer[i];
            if (s & 0x80000000u) {
                const uint32_t len = (s >> 16) & 0x1ff, dist = s & 0xffff;
                const uint32_t lc = m_lengthCode[len];
                Bits(litCodes[257 + lc], lens[257 + lc]);
                if (m_lengthExtra[lc]) Bits(len - m_lengthBase[lc], m_lengthExtra[lc]);
                const uint32_t dc = DistCode(dist);
                Bits(distCodes[dc], lens[286 + dc]);
                if (m_distExtra[dc]) Bits(dist - m_distBase[dc], m_distExtra[dc]);
            } else Bits(litCodes[s], lens[s]);
        }
        Bits(litCodes[256], lens[256]);
        m_symbols = 0;
        ++blocks;
    }

    PngSink m_sink{};
    bool m_failed = false;
    uint32_t m_crc[256];
    uint8_t m_idat[IdatBytes];
    uint32_t m_idatUsed = 0;
    uint64_t m_bits = 0;
    uint32_t m_bitCount = 0;
    uint32_t m_head[HashSize];
    uint32_t m_prev[WindowSize];
    uint32_t m_symbolBuffer[BlockSymbols];
    uint32_t m_symbols = 0;
    uint8_t m_lengthCode[259];
    uint16_t m_lengthBase[29], m_distBase[30];
    uint8_t m_lengthExtra[29], m_distExtra[30];
    uint8_t m_distSmall[257], m_distLarge[256];
    uint16_t m_order[288], m_parent[576];
    uint32_t m_weight[576];
    uint8_t m_depth[576];
    uint8_t m_rowA[16384 * 3], m_rowB[16384 * 3];
    uint8_t* m_curRow = m_rowA;
    uint8_t* m_prevRowPtr = m_rowB;
};

} // namespace brook
