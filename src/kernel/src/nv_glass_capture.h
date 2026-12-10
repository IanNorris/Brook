#pragma once
#include <stdint.h>
#include "wm_capture_protection.h"

namespace brook {

struct NvGlassCaptureRoute {
    uint64_t flip = 0, owner = 0, display = 0;
    bool operator==(const NvGlassCaptureRoute& other) const {
        return flip == other.flip && owner == other.owner && display == other.display;
    }
};

// A head can lose and regain its route while capture waits for the copy.
struct NvGlassExactFrontLink {
    uint64_t epoch = 0, flip = 0, afterFlip = 0;

    bool Fresh() const { return flip > afterFlip; }
    bool Unchanged(NvGlassExactFrontLink current) const {
        return Fresh() && epoch == current.epoch && flip == current.flip &&
               afterFlip == current.afterFlip;
    }
};

struct NvGlassCaptureStamp {
    uint64_t order = 0, epoch = 0, tick = 0, session = 0;
    NvGlassCaptureRoute route{};
    bool privatePixels = false;
    bool Eligible(uint64_t currentSession, uint64_t protection, bool exact = false) const {
        return order && epoch && session == currentSession && !protection && (exact || !privatePixels);
    }
};

// A kernel-owned overlay is written only to a physical scanout slot. Its
// protection belongs to those bytes, not to the currently visible panel,
// renderer, flip or ordinary capture receipt.
struct NvGlassPrivateRegion {
    uint64_t vram = 0, generation = 0, scene = 0, route = 0;
    uint32_t width = 0, height = 0, pitch = 0;
    CaptureMaskRect rect{};
    bool completed = false;

    uint64_t Span() const { return uint64_t(pitch) * height; }
    bool Occupies(uint64_t offset, uint64_t bytes) const {
        if (!generation || !bytes) return false;
        return offset >= vram ? offset - vram < Span() : vram - offset < bytes;
    }
    bool SameLayout(uint64_t offset, uint32_t w, uint32_t h, uint32_t stride) const {
        return vram == offset && width == w && height == h && pitch == stride;
    }
    bool operator==(const NvGlassPrivateRegion& other) const {
        return SameLayout(other.vram, other.width, other.height, other.pitch) &&
               generation == other.generation && scene == other.scene && route == other.route &&
               completed == other.completed && rect == other.rect;
    }

    // Crops and multihead layouts supply head-local x/y and a destination
    // stride. Redact before the caller can export or reuse the destination.
    void Mask(uint32_t* pixels, uint32_t w, uint32_t h, uint32_t stride,
              uint32_t x = 0, uint32_t y = 0) const {
        if (!generation) return;
        CaptureMaskPixels(pixels, w, h, stride,
                          {rect.x - int32_t(x), rect.y - int32_t(y), rect.width, rect.height});
    }
};

// Serialize a provider's direct-scanout offer with CE reads. Keeping a
// PRIME ref alone would let the provider overwrite its released offer.
struct NvGlassDirectCaptureHold {
    uint32_t head = 0;
    int8_t slot = -1;
    bool quarantined = false;

    bool Holds(uint32_t output, int8_t candidate) const {
        return slot >= 0 && output == head && candidate == slot;
    }
    bool Begin(uint32_t output, int8_t candidate) {
        if (slot >= 0 || candidate < 0) return false;
        head=output;
        slot=candidate;
        return true;
    }
    void Retired(int result) {
        if (slot < 0 || quarantined || !result) return;
        if (result < 0) quarantined=true;
        else slot=-1;
    }
};

template <unsigned Slots>
struct NvGlassCaptureHistory {
    NvGlassCaptureStamp slots[Slots]{};
    NvGlassPrivateRegion privateRegions[Slots]{};

    bool CanReplacePrivate(unsigned slot, const NvGlassPrivateRegion& next) const {
        const auto& old = privateRegions[slot];
        return !old.generation || old.SameLayout(next.vram, next.width, next.height, next.pitch);
    }
    void CleanPrivate(unsigned slot, uint64_t vram, uint32_t width, uint32_t height, uint32_t pitch) {
        auto& old = privateRegions[slot];
        if (old.SameLayout(vram, width, height, pitch)) old = {};
    }
    uint64_t serial = 0;

    void Invalidate(unsigned slot) { slots[slot] = {}; }
    void Reset() { for (auto& slot : slots) slot = {}; }
    void Completed(unsigned slot, uint64_t epoch, uint64_t tick,
                   uint64_t session, uint64_t currentSession, uint64_t protection, NvGlassCaptureRoute route = {},
                   bool privatePixels = false) {
        if (session != currentSession || protection || !epoch || serial == ~uint64_t{0}) return;
        slots[slot] = {++serial, epoch, tick, session, route, privatePixels};
    }
    bool ExactFront(unsigned slot, uint64_t session, uint64_t protection, const NvGlassCaptureRoute& route,
                    uint64_t generation, uint64_t ordinaryEpoch,
                    const NvGlassPrivateRegion& region) const {
        if(slot>=Slots || !route.flip || !route.owner || !route.display || !generation)return false;
        const auto& stamp=slots[slot];
        if(!stamp.Eligible(session,protection,true) || !(stamp.route==route) ||
           stamp.privatePixels!=bool(region.generation))return false;
        return region.generation ? region.completed && region.generation==generation && region.route==route.flip
                                 : ordinaryEpoch==stamp.epoch;
    }
    int8_t Front(int8_t slot, unsigned count, uint64_t epoch,
                 uint64_t session, uint64_t protection) const {
        if (count > Slots || slot < 0 || unsigned(slot) >= count) return -1;
        const auto& stamp = slots[slot];
        return stamp.epoch == epoch && stamp.Eligible(session, protection) ? slot : -1;
    }
    int8_t Newest(unsigned count, uint64_t session, uint64_t protection) const {
        if (count > Slots) return -1;
        int8_t chosen = -1;
        for (unsigned i = 0; i < count; ++i) {
            const auto& slot = slots[i];
            if (slot.Eligible(session, protection) &&
                (chosen < 0 || slot.order > slots[chosen].order))
                chosen = static_cast<int8_t>(i);
        }
        return chosen;
    }
};

} // namespace brook
