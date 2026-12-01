#pragma once

#include <stdint.h>

// Host copies of GMMU table pages that live in VRAM.
//
// The render VAS tables are written through PRAMIN (BAR0), one uncached MMIO
// access per 32-bit word. A VM_BIND of one 4 KiB page walks three directory
// levels, checks the 2 MiB entry and both leaf tables, and does it twice
// (reserve, then publish): about thirty MMIO reads for two MMIO writes, all
// under the nv-aux lock that the display and every other GPU client share.
//
// A shadow page holds what the device page holds because every writer goes
// through it. The rules that keep that true:
//   - A page gets a shadow only when a table allocation zeroes it (Zeroed).
//   - Every table write is applied to the device and then to the shadow.
//   - Any reallocation of the VRAM page drops the shadow first (Forget), so a
//     page reused for something else, or zeroed by a writer that does not
//     know the shadow, can never be read back stale.
//   - Pages another party may write (RM's reserved PDEs) are reloaded from
//     the device after that party has written them (Reload).
// A page without a shadow reads from the device, so a failed host allocation
// only costs speed.

namespace brook::nvgsp {

struct PtShadowHooks {
    void* ctx;
    void* (*page)(void* ctx);              // one zeroed-or-not 4 KiB host page, or nullptr
    void (*free)(void* ctx, void* page);
};

struct PtShadowStats {
    uint64_t hits = 0, misses = 0, writes = 0, reloads = 0, alloc_failures = 0;
    uint32_t pages = 0, peak_pages = 0;
};

class PtShadow {
public:
    static constexpr uint64_t kPage = 0x1000;

    // `slots` has one pointer per 4 KiB page of [lo, lo + count * 4 KiB), all null.
    void Init(uint64_t lo, uint64_t** slots, uint32_t count, const PtShadowHooks* hooks) {
        lo_ = lo; slot_ = slots; count_ = count; hooks_ = hooks;
    }
    bool ready() const { return slot_ && hooks_; }
    bool enabled = true;                   // off: reads fall through, pages are dropped as they are touched
    PtShadowStats stats;

    // The device page at `addr` was just zeroed for use as a table.
    void Zeroed(uint64_t addr) {
        uint64_t** s = Slot(addr);
        if (!s) return;
        if (!enabled) { Drop(s); return; }
        if (!*s) {
            *s = static_cast<uint64_t*>(hooks_->page(hooks_->ctx));
            if (!*s) { ++stats.alloc_failures; return; }
            if (++stats.pages > stats.peak_pages) stats.peak_pages = stats.pages;
        }
        for (uint32_t i = 0; i < kPage / 8; ++i) (*s)[i] = 0;
    }
    // The VRAM range is being handed out again (or released): its contents are no longer known.
    void Forget(uint64_t addr, uint64_t bytes = kPage) {
        for (uint64_t o = 0; o < bytes; o += kPage)
            if (uint64_t** s = Slot(addr + o)) Drop(s);
    }
    bool Read(uint64_t addr, uint64_t* value) {
        uint64_t** s = Slot(addr);
        if (!enabled || !s || !*s || (addr & 7)) { ++stats.misses; return false; }
        *value = (*s)[(addr & (kPage - 1)) / 8];
        ++stats.hits;
        return true;
    }
    // Call after the device write.
    void Write(uint64_t addr, uint64_t value) {
        uint64_t** s = Slot(addr);
        if (!s || !*s) return;
        if (!enabled || (addr & 7)) { Drop(s); return; }
        (*s)[(addr & (kPage - 1)) / 8] = value;
        ++stats.writes;
    }
    // Someone else wrote the device page: take its current contents. rd64(addr) reads the device.
    template <class Rd64> void Reload(uint64_t addr, Rd64 rd64) {
        uint64_t** s = Slot(addr);
        if (!s || !*s) return;
        if (!enabled) { Drop(s); return; }
        const uint64_t base = addr & ~(kPage - 1);
        for (uint32_t i = 0; i < kPage / 8; ++i) (*s)[i] = rd64(base + i * 8ull);
        ++stats.reloads;
    }
    // Compare up to `limit` shadow pages (from page index *cursor) with the device. Returns the
    // number of differing entries; the first one is reported through the out parameters.
    template <class Rd64>
    uint32_t Verify(Rd64 rd64, uint32_t* cursor, uint32_t limit, uint32_t* checked,
                    uint64_t* bad_addr, uint64_t* bad_shadow, uint64_t* bad_device) {
        uint32_t bad = 0;
        *checked = 0;
        uint32_t i = *cursor;
        for (; i < count_ && *checked < limit; ++i) {
            if (!slot_[i]) continue;
            ++*checked;
            for (uint32_t k = 0; k < kPage / 8; ++k) {
                const uint64_t a = lo_ + uint64_t(i) * kPage + k * 8ull, d = rd64(a);
                if (d == slot_[i][k]) continue;
                if (!bad++) { *bad_addr = a; *bad_shadow = slot_[i][k]; *bad_device = d; }
            }
        }
        *cursor = i;
        return bad;
    }
    void Clear() { for (uint32_t i = 0; slot_ && i < count_; ++i) Drop(&slot_[i]); }

private:
    uint64_t lo_ = 0;
    uint64_t** slot_ = nullptr;
    uint32_t count_ = 0;
    const PtShadowHooks* hooks_ = nullptr;

    uint64_t** Slot(uint64_t addr) {
        if (!ready() || addr < lo_) return nullptr;
        const uint64_t i = (addr - lo_) / kPage;
        return i < count_ ? &slot_[i] : nullptr;
    }
    void Drop(uint64_t** s) {
        if (!*s) return;
        hooks_->free(hooks_->ctx, *s);
        *s = nullptr;
        --stats.pages;
    }
};

} // namespace brook::nvgsp
