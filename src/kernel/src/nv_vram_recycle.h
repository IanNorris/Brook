#pragma once
// Page ownership for the GR arena (nv_gsp_live.cpp nv-drm backend), so memory of a destroyed
// renderD130 VAS (its GMMU tables) or channel (instance block, USERD, context buffers) is reused
// instead of leaking until RM unload. 27 Nov: after a few Witcher 3 / vkd3d-proton runs (large
// sparse reservations, 4 KiB PTEs) VM_BIND failed with "table alloc": the 512 MiB bump arena
// was exhausted by tables of processes that had long exited.
#include <stdint.h>

namespace brook {
namespace nvdrm {

template <uint32_t Pages>
struct PageOwners {
    static constexpr uint64_t kPage = 0x1000;
    static constexpr uint8_t kUntracked = 0, kFree = 0xff;
    uint64_t lo = 0;
    uint8_t own[Pages] = {};   // kUntracked (bump-only / golden), kFree (reusable), else the owner id
    uint32_t free_pages = 0;
    void Init(uint64_t base) { lo = base; for (auto& o : own) o = kUntracked; free_pages = 0; }
    bool Index(uint64_t a, uint32_t* i) const {
        if (a < lo || (a - lo) / kPage >= Pages) return false;
        *i = uint32_t((a - lo) / kPage); return true;
    }
    void Note(uint8_t owner, uint64_t a, uint64_t bytes) {
        if (owner == kUntracked || owner == kFree) return;
        for (uint64_t o = 0; o < bytes; o += kPage) { uint32_t i; if (Index(a + o, &i)) own[i] = owner; }
    }
    // First run of free pages that fits `bytes` at `align` (power of two); marks it untracked
    // (the arena's note() then assigns the owner).
    bool Take(uint64_t bytes, uint64_t align, uint64_t* out) {
        if (!free_pages || !bytes) return false;
        const uint64_t n = (bytes + kPage - 1) / kPage;
        if (n > free_pages) return false;
        if (align < kPage) align = kPage;
        uint64_t i = 0;
        while (i + n <= Pages) {
            const uint64_t a = lo + i * kPage, aligned = (a + align - 1) & ~(align - 1);
            if (aligned != a) { i = (aligned - lo) / kPage; continue; }
            uint64_t k = 0;
            while (k < n && own[i + k] == kFree) ++k;
            if (k == n) {
                for (k = 0; k < n; ++k) own[i + k] = kUntracked;
                free_pages -= uint32_t(n); *out = a; return true;
            }
            i += k + 1;
        }
        return false;
    }
    uint32_t Release(uint8_t owner) {
        if (owner == kUntracked || owner == kFree) return 0;
        uint32_t n = 0;
        for (auto& o : own) if (o == owner) { o = kFree; ++n; }
        free_pages += n; return n;
    }
    uint32_t Count(uint8_t owner) const { uint32_t n = 0; for (auto o : own) n += o == owner; return n; }
};

}  // namespace nvdrm
}  // namespace brook
