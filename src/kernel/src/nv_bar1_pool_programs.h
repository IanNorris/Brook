#pragma once
#include <stdint.h>

namespace brook::nvdrm {

// Boot-time performance policy. Compare the allocating task's ELF basename
// on each request so descriptor sharing cannot borrow another task's policy.
struct Bar1PoolPrograms {
    static constexpr uint32_t Capacity = 512;
    static constexpr uint32_t MinBoKiB = 64, MaxBoKiB = 49152;
    char names[Capacity]{};
    uint32_t used = 0;
    uint32_t max_bo_kib = 0;

    bool Set(const char* text, uint32_t bytes) {
        if (bytes > Capacity) return false;
        if (bytes == 2 && text[0] == '1' && text[1] == '\n') bytes = 0;
        Bar1PoolPrograms parsed;
        constexpr char key[] = "max-bo-kib=";
        constexpr uint32_t keyBytes = sizeof(key) - 1;
        for (uint32_t start = 0; start < bytes;) {
            uint32_t end = start;
            while (end < bytes && text[end] != '\n') ++end;
            uint32_t limit = end;
            if (limit > start && text[limit - 1] == '\r') --limit;
            const uint32_t length = limit - start;
            bool capLine = length >= keyBytes;
            for (uint32_t i = 0; capLine && i < keyBytes; ++i)
                capLine = text[start + i] == key[i];
            if (capLine) {
                if (parsed.max_bo_kib || length == keyBytes) return false;
                uint32_t kib = 0;
                for (uint32_t i = start + keyBytes; i < limit; ++i) {
                    const char digit = text[i];
                    if (digit < '0' || digit > '9') return false;
                    kib = kib * 10 + uint32_t(digit - '0');
                    if (kib > MaxBoKiB) return false;
                }
                if (kib < MinBoKiB) return false;
                parsed.max_bo_kib = kib;
            } else if (length) {
                if (length >= Capacity - parsed.used) return false;
                for (uint32_t i = start; i < limit; ++i) {
                    const auto ch = static_cast<unsigned char>(text[i]);
                    if (ch < 32 || ch > 126 || ch == '/' || ch == '\\') return false;
                    parsed.names[parsed.used++] = text[i];
                }
                parsed.names[parsed.used++] = '\0';
            }
            start = end + 1;
        }
        *this = parsed;
        return true;
    }

    bool Oversize(uint64_t bytes) const {
        return max_bo_kib && bytes > uint64_t(max_bo_kib) * 1024;
    }

    bool Allows(const char* executable) const {
        if (!used) return true;
        if (!executable || !*executable) return false;
        const char* base = executable;
        for (const char* p = executable; *p; ++p)
            if (*p == '/') base = p + 1;
        for (uint32_t start = 0; start < used;) {
            uint32_t i = 0;
            while (names[start+i] && names[start+i] == base[i]) ++i;
            if (!names[start+i] && !base[i]) return true;
            while (names[start]) ++start;
            ++start;
        }
        return false;
    }
};

}
