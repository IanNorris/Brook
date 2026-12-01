#pragma once
// Read-only scanout and VRAM dumps (debug): the pure parts of `nv-disp dump` (nv_disp_live.cpp)
// and `nv-gsp vram dump` (nv_gsp_live.cpp). Argument parsing, row and range checks, the dump
// file's header line, a 64-bit FNV-1a hash, row packing from a pitched surface and the JSON
// status writer. No kernel dependencies (host test: src/tests/test_nv_vram_dump).
//
// Scanout dump file: one text header line, then rows y0..y1-1 of the slot, width*4 bytes each
// (XRGB8888 as scanned out, no pitch padding):
//   BROOKSCANOUT1 head=0 slot=1 vram=0x2200000 width=3840 height=2160 pitch=15360 y0=0 y1=2160
//   format=XRGB8888 ns=<monotonic> front=1 armed=-1 retired=0 torn=0 data=<bytes>\n   (one line)
// VRAM dump file: the raw bytes, nothing else.
#include <stdint.h>

namespace brook::nvdump {

constexpr uint32_t kHeads = 2, kSlots = 3;
constexpr uint32_t kMaxPath = 192;
constexpr uint64_t kVramDumpMax = 64ull << 20;   // per call
constexpr uint32_t kHeaderMax = 320;

// ------------------------------------------------------------------ hash
struct Fnv1a64 {
    uint64_t h = 0xcbf29ce484222325ull;
    void Add(const void* data, uint64_t n) {
        const auto* b = static_cast<const uint8_t*>(data);
        for (uint64_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ull; }
    }
};
inline uint64_t Fnv1a(const void* data, uint64_t n) { Fnv1a64 f; f.Add(data, n); return f.h; }

// ------------------------------------------------------------------ parsing
// Next space-separated token of `s` (at most cap-1 characters; longer = false).
inline bool Token(const char*& s, char* out, uint32_t cap) {
    while (*s == ' ') ++s;
    if (!*s) return false;
    uint32_t n = 0;
    while (*s && *s != ' ') { if (n + 1 >= cap) return false; out[n++] = *s++; }
    out[n] = 0;
    return true;
}
// Decimal or 0x hex, no overflow.
inline bool ParseU64(const char* t, uint64_t* v) {
    uint64_t r = 0; const char* p = t;
    const bool hex = p[0] == '0' && (p[1] == 'x' || p[1] == 'X');
    if (hex) p += 2;
    if (!*p) return false;
    for (; *p; ++p) {
        uint32_t d;
        if (*p >= '0' && *p <= '9') d = uint32_t(*p - '0');
        else if (hex && *p >= 'a' && *p <= 'f') d = uint32_t(*p - 'a' + 10);
        else if (hex && *p >= 'A' && *p <= 'F') d = uint32_t(*p - 'A' + 10);
        else return false;
        const uint64_t base = hex ? 16 : 10;
        if (r > (~0ull - d) / base) return false;
        r = r * base + d;
    }
    *v = r;
    return true;
}
inline bool ParseU32(const char* t, uint32_t* v) {
    uint64_t r; if (!ParseU64(t, &r) || r > 0xffffffffull) return false; *v = uint32_t(r); return true;
}
inline bool Same(const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return *a == *b; }
// An absolute path the JSON status can quote as is: printable, no quote or backslash.
inline bool PathOk(const char* p) {
    if (p[0] != '/' || !p[1]) return false;
    uint32_t n = 0;
    for (; p[n]; ++n) if (p[n] <= 0x20 || p[n] >= 0x7f || p[n] == '"' || p[n] == '\\' || n + 1 >= kMaxPath) return false;
    return true;
}
inline void CopyPath(char* dst, const char* src) { uint32_t i = 0; for (; src[i] && i + 1 < kMaxPath; ++i) dst[i] = src[i]; dst[i] = 0; }

// `<head> [front|slot <n>] [rows <y0> <y1>] <path>`; rows are [y0, y1).
struct ScanoutArgs {
    uint32_t head = 0;
    bool front = true; uint32_t slot = 0;
    bool rows = false; uint32_t y0 = 0, y1 = 0;
    char path[kMaxPath]{};
};
// nullptr = parsed; else the reason.
inline const char* ParseScanoutArgs(const char* s, ScanoutArgs* a) {
    char t[kMaxPath];
    if (!Token(s, t, sizeof(t)) || !ParseU32(t, &a->head)) return "expected <head>";
    if (a->head >= kHeads) return "head out of range (0..1)";
    bool havePath = false, haveSlot = false, haveRows = false;
    while (Token(s, t, sizeof(t))) {
        if (havePath) return "the path must be the last argument";
        if (Same(t, "front") || Same(t, "slot")) {
            if (haveSlot) return "front|slot given twice";
            haveSlot = true;
            if (Same(t, "front")) { a->front = true; continue; }
            if (!Token(s, t, sizeof(t)) || !ParseU32(t, &a->slot)) return "expected slot <n>";
            if (a->slot >= kSlots) return "slot out of range (0..2)";
            a->front = false;
        } else if (Same(t, "rows")) {
            if (haveRows) return "rows given twice";
            haveRows = true;
            if (!Token(s, t, sizeof(t)) || !ParseU32(t, &a->y0)) return "expected rows <y0> <y1>";
            if (!Token(s, t, sizeof(t)) || !ParseU32(t, &a->y1)) return "expected rows <y0> <y1>";
            a->rows = true;
        } else if (t[0] == '/') {
            if (!PathOk(t)) return "bad path (absolute, printable, no quotes, < 192 bytes)";
            CopyPath(a->path, t); havePath = true;
        } else return "unexpected argument";
    }
    if (*s) return "argument too long";
    if (!havePath) return "expected <path>";
    return nullptr;
}
// The rows to copy for a surface `height` rows tall.
inline const char* ResolveRows(const ScanoutArgs& a, uint32_t height, uint32_t* y0, uint32_t* y1) {
    if (!height) return "surface has no rows";
    if (!a.rows) { *y0 = 0; *y1 = height; return nullptr; }
    if (a.y0 >= a.y1 || a.y1 > height) return "rows out of range (need y0 < y1 <= height)";
    *y0 = a.y0; *y1 = a.y1;
    return nullptr;
}

// `<offset> <bytes> <path>`
struct VramArgs { uint64_t offset = 0, bytes = 0; char path[kMaxPath]{}; };
inline const char* ParseVramArgs(const char* s, VramArgs* a) {
    char t[kMaxPath];
    if (!Token(s, t, sizeof(t)) || !ParseU64(t, &a->offset)) return "expected <offset> <bytes> <path>";
    if (!Token(s, t, sizeof(t)) || !ParseU64(t, &a->bytes)) return "expected <offset> <bytes> <path>";
    if (!Token(s, t, sizeof(t))) return *s ? "argument too long" : "expected <path>";
    if (!PathOk(t)) return "bad path (absolute, printable, no quotes, < 192 bytes)";
    CopyPath(a->path, t);
    while (*s == ' ') ++s;
    if (*s) return "the path must be the last argument";
    if ((a->offset | a->bytes) & 3) return "offset and bytes must be 4-byte aligned";
    if (!a->bytes) return "bytes must be non-zero";
    if (a->bytes > kVramDumpMax) return "at most 64 MiB per call";
    return nullptr;
}
inline const char* CheckVramRange(uint64_t offset, uint64_t bytes, uint64_t vramBytes) {
    if (!vramBytes) return "VRAM size unknown";
    if (offset >= vramBytes || bytes > vramBytes - offset) return "range outside VRAM";
    return nullptr;
}

// ------------------------------------------------------------------ text
struct Text {
    char* t; uint32_t cap, n = 0; bool over = false;
    Text(char* buf, uint32_t c) : t(buf), cap(c) { if (cap) t[0] = 0; }
    void raw(const char* s) { while (*s) { if (n + 1 >= cap) { over = true; break; } t[n++] = *s++; } if (cap) t[n] = 0; }
    void dec(uint64_t v) { char b[21]; int i = 0; do { b[i++] = char('0' + v % 10); v /= 10; } while (v);
        char o[22]; int k = 0; while (i) o[k++] = b[--i]; o[k] = 0; raw(o); }
    void sdec(int64_t v) { if (v < 0) { raw("-"); dec(uint64_t(-(v + 1)) + 1); } else dec(uint64_t(v)); }
    void hex(uint64_t v) { char b[17]; int i = 0; do { b[i++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
        char o[20]; int k = 0; o[k++] = '0'; o[k++] = 'x'; while (i) o[k++] = b[--i]; o[k] = 0; raw(o); }
};
// One JSON object: Json j(buf,cap,"nv_disp","dump"); j.kd(...); j.End();
struct Json : Text {
    Json(char* buf, uint32_t c, const char* key, const char* value) : Text(buf, c) { raw("{\""); raw(key); raw("\":\""); raw(value); raw("\""); }
    void k(const char* key) { raw(",\""); raw(key); raw("\":"); }
    void kd(const char* key, uint64_t v) { k(key); dec(v); }
    void ki(const char* key, int64_t v) { k(key); sdec(v); }
    void kh(const char* key, uint64_t v) { k(key); raw("\""); hex(v); raw("\""); }
    void kb(const char* key, bool v) { k(key); raw(v ? "true" : "false"); }
    void ks(const char* key, const char* v) { k(key); raw("\""); raw(v); raw("\""); }   // v: no quotes/backslashes
    void End() { raw("}\n"); }
};

struct ScanoutHeader {
    uint32_t head = 0, slot = 0; uint64_t vram = 0;
    uint32_t width = 0, height = 0, pitch = 0, y0 = 0, y1 = 0;   // pitch in bytes
    uint64_t ns = 0; int32_t front = -1, armed = -1, retired = -1; bool torn = false;
    uint64_t DataBytes() const { return uint64_t(y1 - y0) * width * 4; }
};
// The header line, '\n' terminated; 0 if it does not fit.
inline uint32_t FormatHeader(char* out, uint32_t cap, const ScanoutHeader& h) {
    Text t(out, cap);
    t.raw("BROOKSCANOUT1 head="); t.dec(h.head); t.raw(" slot="); t.dec(h.slot); t.raw(" vram="); t.hex(h.vram);
    t.raw(" width="); t.dec(h.width); t.raw(" height="); t.dec(h.height); t.raw(" pitch="); t.dec(h.pitch);
    t.raw(" y0="); t.dec(h.y0); t.raw(" y1="); t.dec(h.y1); t.raw(" format=XRGB8888 ns="); t.dec(h.ns);
    t.raw(" front="); t.sdec(h.front); t.raw(" armed="); t.sdec(h.armed); t.raw(" retired="); t.sdec(h.retired);
    t.raw(" torn="); t.dec(h.torn ? 1 : 0); t.raw(" data="); t.dec(h.DataBytes()); t.raw("\n");
    return t.over ? 0 : t.n;
}

// ------------------------------------------------------------------ rows
// Reads of a BAR1 (UC/WC) mapping: each load is a PCIe round trip, so 8-byte loads where the
// source is 8-byte aligned. Reads only; `src` is never written.
typedef uint64_t __attribute__((may_alias)) AliasU64;
inline void PackRow(uint32_t* dst, const volatile uint32_t* src, uint32_t width) {
    uint32_t x = 0;
    if ((reinterpret_cast<uintptr_t>(src) & 7) && width) { dst[0] = src[0]; x = 1; }
    const volatile AliasU64* s = reinterpret_cast<const volatile AliasU64*>(src + x);
    for (; x + 2 <= width; x += 2) { const uint64_t v = *s++; dst[x] = uint32_t(v); dst[x + 1] = uint32_t(v >> 32); }
    if (x < width) dst[x] = src[x];
}
// Rows [y0, y1) of a surface `pitchPx` pixels apart into `dst`, `width` pixels per row.
inline void PackRows(uint32_t* dst, const volatile uint32_t* base, uint32_t pitchPx, uint32_t width, uint32_t y0, uint32_t y1) {
    for (uint32_t y = y0; y < y1; ++y) PackRow(dst + uint64_t(y - y0) * width, base + uint64_t(y) * pitchPx, width);
}

}  // namespace brook::nvdump
