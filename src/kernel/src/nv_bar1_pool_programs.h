#pragma once
#include <stdint.h>

namespace brook::nvdrm {

// Boot-time performance policy. Compare the allocating task's ELF basename
// on each request so descriptor sharing cannot borrow another task's policy.
struct Bar1PoolPrograms {
    static constexpr uint32_t Capacity = 512;
    char names[Capacity]{};
    uint32_t used = 0;

    bool Set(const char* text, uint32_t bytes) {
        if (bytes > Capacity) return false;
        if (bytes == 2 && text[0] == '1' && text[1] == '\n') bytes = 0;
        uint32_t stored = 0;
        for (uint32_t start = 0; start < bytes;) {
            uint32_t end = start;
            while (end < bytes && text[end] != '\n') ++end;
            uint32_t limit = end;
            if (limit > start && text[limit - 1] == '\r') --limit;
            if (limit != start) {
                if (limit - start >= Capacity - stored) return false;
                for (uint32_t i = start; i < limit; ++i) {
                    const auto ch = static_cast<unsigned char>(text[i]);
                    if (ch < 32 || ch > 126 || ch == '/' || ch == '\\') return false;
                    names[stored++] = text[i];
                }
                names[stored++] = '\0';
            }
            start = end + 1;
        }
        used = stored;
        return true;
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
