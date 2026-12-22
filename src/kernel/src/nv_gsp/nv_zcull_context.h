// Optional GR channel Zcull context-switch backing. A channel must remain
// unscheduled throughout admission. The caller owns all arena allocations;
// even an unsuccessful map attempt may have installed some PTEs.
#pragma once
#include <stdint.h>
#include "nvrm_r570_obj.h"

namespace brook::nvgsp {
namespace zcull {
constexpr uint64_t kPage = 4096;
// A conservative experiment budget per channel, not a guessed GPU geometry.
constexpr uint64_t kMaxBytes = 16ull << 20;

enum class Stage : uint8_t {
    Disabled, Geometry, ReadMode, Mode, Allocation, Map, Invalidate, Bind, Readback,
    Bound, Count
};
inline const char* StageName(Stage s) {
    switch (s) {
        case Stage::Disabled: return "disabled";
        case Stage::Geometry: return "geometry";
        case Stage::ReadMode: return "read-mode";
        case Stage::Mode: return "mode";
        case Stage::Allocation: return "allocation";
        case Stage::Map: return "map";
        case Stage::Invalidate: return "invalidate";
        case Stage::Bind: return "bind";
        case Stage::Readback: return "readback";
        case Stage::Bound: return "bound";
        default: return "unknown";
    }
}
// Every successful allocation pins the GR arena generation until checked
// retirement. Increment/decrement are serialized by the arena's owner lock;
// status may read the count without taking that lock.
struct Owners {
    uint64_t held = 0;
    void Acquire() { __atomic_add_fetch(&held, uint64_t(1), __ATOMIC_RELEASE); }
    void Retired() { __atomic_sub_fetch(&held, uint64_t(1), __ATOMIC_RELEASE); }
    uint64_t Count() const { return __atomic_load_n(&held, __ATOMIC_ACQUIRE); }
    bool MayReset(bool terminal) const { return terminal || Count() == 0; }
};

struct Context {
    uint64_t pa = 0, va = 0, bytes = 0;
    bool map_attempted = false;
    Stage stage = Stage::Disabled;
};

struct Layout { uint64_t va = 0, bytes = 0, align = 0; };
inline bool Plan(uint32_t size, uint32_t alignment, uint64_t next, uint64_t end, Layout& layout) {
    if (!size || size > kMaxBytes || !alignment || (alignment & (alignment - 1)) ||
        alignment > kMaxBytes || next > end) return false;
    const uint64_t align = alignment < kPage ? kPage : alignment;
    if (next > ~uint64_t{0} - (align - 1)) return false;
    const uint64_t va = (next + align - 1) & ~(align - 1);
    const uint64_t bytes = (uint64_t(size) + kPage - 1) & ~(kPage - 1);
    if (va > end || bytes > end - va) return false;
    layout = {va, bytes, align};
    return true;
}

// Stock only after an unmodified channel; RetryStock requires checked close
// and retirement of the new VA before the channel's backing may be reused.
enum class Admission { Stock, Bound, RetryStock };
template <class Query, class Allocate, class Map, class Invalidate, class Bind>
inline Admission Admit(Context& ctx, bool enabled, uint32_t size, uint32_t alignment,
                       uint64_t next, uint64_t end, Query query, Allocate allocate,
                       Map map, Invalidate invalidate, Bind bind) {
    namespace g = rm570::gr;
    if (!enabled) return Admission::Stock;
    Layout layout;
    ctx.stage = Stage::Geometry;
    if (!Plan(size, alignment, next, end, layout)) return Admission::Stock;
    ctx.stage = Stage::ReadMode;
    g::GET_CTXSW_MODES_PARAMS before{};
    if (!query(before)) return Admission::Stock;
    ctx.stage = Stage::Mode;
    // The public ABI allows GLOBAL only while *all* channels use that
    // mode. Do not change a channel whose reported default is GLOBAL or
    // unknown. No preemption control is needed by the documented bind.
    if (before.zcullMode != g::ZCULL_MODE_NO_CTXSW) return Admission::Stock;
    ctx.stage = Stage::Allocation;
    if (!allocate(layout.bytes, layout.align, &ctx.pa)) return Admission::Stock;
    ctx.va = layout.va; ctx.bytes = layout.bytes;
    ctx.stage = Stage::Map;
    ctx.map_attempted = true;
    if (!map(ctx.va, ctx.pa, ctx.bytes)) return Admission::RetryStock;
    ctx.stage = Stage::Invalidate;
    if (!invalidate()) return Admission::RetryStock;
    ctx.stage = Stage::Bind;
    if (!bind(ctx.va)) return Admission::RetryStock;
    ctx.stage = Stage::Readback;
    g::GET_CTXSW_MODES_PARAMS after{};
    if (!query(after) || after.zcullMode != g::ZCULL_MODE_SEPARATE_BUFFER ||
        after.gfxpPreemptMode != before.gfxpPreemptMode ||
        after.cilpPreemptMode != before.cilpPreemptMode ||
        after.pmMode != before.pmMode || after.smpcMode != before.smpcMode)
        return Admission::RetryStock;
    ctx.stage = Stage::Bound;
    return Admission::Bound;
}

// The channel's checked RM destruction is the lifetime fence. There is
// no documented independent unbind acknowledgement. Retire the attempted
// mapping only after the channel is gone, then invalidate before the owner
// can recycle its physical pages. Uncertain close or invalidate retains all
// of the owner's pages and its slot.
template <class Close, class Unmap, class Invalidate, class Release>
inline bool Retire(Context& ctx, Close close, Unmap unmap, Invalidate invalidate, Release release) {
    if (!close()) return false;
    if (ctx.map_attempted && (!unmap(ctx.va, ctx.bytes) || !invalidate())) return false;
    release();
    ctx = {};
    return true;
}
} // namespace zcull
} // namespace brook::nvgsp
