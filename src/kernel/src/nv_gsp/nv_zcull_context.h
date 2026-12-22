// Optional GR channel Zcull context-switch backing. A channel must remain
// unscheduled throughout admission. The caller owns all arena allocations;
// even an unsuccessful map attempt may have installed some PTEs.
#pragma once
#include <stdint.h>
#include "nvrm_r570_obj.h"
#include "nv_gsp_queue.h"

namespace brook::nvgsp {
namespace zcull {
constexpr uint64_t kPage = 4096;
// A conservative experiment budget per channel, not a guessed GPU geometry.
constexpr uint64_t kMaxBytes = 16ull << 20;

enum class Stage : uint8_t {
    Disabled, Geometry, ReadMode, Mode, Allocation, Map, Invalidate, Bind, Readback,
    Bound, Clear, Count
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
        case Stage::Clear: return "clear";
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

// The render RM transport is serialized by AUX. Readers of this gate may
// also be diagnostics or the completion path. Only terminal boot replaces it.
struct TransportGate {
    bool uncertain = false;
    void MarkUncertain() { __atomic_store_n(&uncertain, true, __ATOMIC_RELEASE); }
    bool MayIssue() const { return !__atomic_load_n(&uncertain, __ATOMIC_ACQUIRE); }
};

// The owning file serializes VAS lifetime. An unpublished failed channel
// is absent from its core channel table, so retention must also be recorded
// on the VAS itself to prevent final file close from releasing its backing.
struct VasLifetime {
    bool retained = false;
    void Retain() { retained = true; }
    bool MayCreate() const { return !retained; }
    template<class Close> bool CloseChecked(Close close) const {
        return !retained && close();
    }
};

struct Context {
    uint64_t pa = 0, va = 0, bytes = 0, cleared = 0;
    rm570::gr::GET_CTXSW_MODES_PARAMS before{};
    bool map_attempted = false;
    Stage stage = Stage::Disabled;
};

enum class BindingStatus { Unavailable, Stock, Bound };

// An own-file backend snapshot, gathered under AUX. A positive answer
// requires the same live channel and VAS, a healthy transport and GR,
// and the actual confirmed bind state.
struct ChannelLiveness {
    bool gr_up = false;
    bool rm_running = false;
    bool not_finalized = false;
    bool transport_certain = false;
    bool vas_live = false;
    bool vas_used = false;
    bool vas_not_retained = false;
    bool gart_retirement_certain = false;
    bool channel_live = false;
    bool channel_used = false;
    bool owner_matches = false;
    bool channel_not_dead = false;
    Stage stage = Stage::Disabled;

    BindingStatus Status() const {
        if (!gr_up || !rm_running || !not_finalized || !transport_certain ||
            !vas_live || !vas_used || !vas_not_retained || !gart_retirement_certain ||
            !channel_live || !channel_used || !owner_matches || !channel_not_dead)
            return BindingStatus::Unavailable;
        return stage == Stage::Bound ? BindingStatus::Bound : BindingStatus::Stock;
    }
};

// Only a previously bound channel needs this additional submission gate.
// If it loses availability, fail its submission and mark it dead, rather
// than allow execution with a lost context. Keep stock submission unchanged.
template <class Snapshot, class MarkDead>
inline bool AdmitSubmission(Stage stage, Snapshot snapshot, MarkDead mark_dead) {
    if (stage != Stage::Bound || snapshot().Status() == BindingStatus::Bound) return true;
    mark_dead();
    return false;
}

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

// Stock is safe only before changing the channel; a confirmed refusal
// differs from an uncertain transport outcome. No retry after uncertainty.
enum class Admission { Stock, Prepared, Bound, RetryStock, Failed, Uncertain };
enum class QueryResult { Ok, Refused, Uncertain };
inline QueryResult ControlResult(bool ok, QStatus transport, uint32_t status, uint32_t rpc_result) {
    if (ok) return QueryResult::Ok;
    if ((transport == QStatus::Ok && status != 0) ||
        (transport == QStatus::RpcError && rpc_result != 0)) return QueryResult::Refused;
    return QueryResult::Uncertain;
}
template <class Query, class Allocate>
inline Admission Prepare(Context& ctx, bool enabled, uint32_t size, uint32_t alignment,
                         uint64_t next, uint64_t end, Query query, Allocate allocate) {
    namespace g = rm570::gr;
    if (!enabled) return Admission::Stock;
    Layout layout;
    ctx.stage = Stage::Geometry;
    if (!Plan(size, alignment, next, end, layout)) return Admission::Stock;
    ctx.stage = Stage::ReadMode;
    const auto query_result = query(ctx.before);
    if (query_result == QueryResult::Refused) return Admission::Stock;
    if (query_result != QueryResult::Ok) return Admission::Uncertain;
    ctx.stage = Stage::Mode;
    // The public ABI allows GLOBAL only while all channels use that mode.
    if (ctx.before.zcullMode != g::ZCULL_MODE_NO_CTXSW) return Admission::Stock;
    ctx.stage = Stage::Allocation;
    if (!allocate(layout.bytes, layout.align, &ctx.pa)) return Admission::Stock;
    ctx.va = layout.va; ctx.bytes = layout.bytes;
    return Admission::Prepared;
}

// Each callback takes and releases the display-shared lock independently.
// The reserved slot and pinned arena owner survive between chunks. No PTE
// or RM bind may be published until every byte has been cleared.
constexpr uint64_t kClearChunk = 4 * kPage;
template <class ClearChunk>
inline bool Clear(Context& ctx, ClearChunk clear_chunk) {
    if (ctx.stage != Stage::Allocation || !ctx.bytes || ctx.map_attempted) return false;
    ctx.stage = Stage::Clear;
    while (ctx.cleared < ctx.bytes) {
        const uint64_t remaining = ctx.bytes - ctx.cleared;
        const uint64_t bytes = remaining < kClearChunk ? remaining : kClearChunk;
        if (!clear_chunk(ctx.pa + ctx.cleared, bytes)) return false;
        ctx.cleared += bytes;
    }
    return ctx.bytes != 0;
}

template <class Query, class Map, class Invalidate, class Bind>
inline Admission Finish(Context& ctx, Query query, Map map, Invalidate invalidate, Bind bind) {
    namespace g = rm570::gr;
    if (ctx.stage != Stage::Clear || !ctx.bytes || ctx.cleared != ctx.bytes || ctx.map_attempted)
        return Admission::Failed;
    ctx.stage = Stage::Map;
    ctx.map_attempted = true;
    if (!map(ctx.va, ctx.pa, ctx.bytes)) return Admission::RetryStock;
    ctx.stage = Stage::Invalidate;
    if (!invalidate()) return Admission::RetryStock;
    ctx.stage = Stage::Bind;
    const auto bind_result = bind(ctx.va);
    if (bind_result == QueryResult::Uncertain) return Admission::Uncertain;
    if (bind_result != QueryResult::Ok) return Admission::RetryStock;
    ctx.stage = Stage::Readback;
    g::GET_CTXSW_MODES_PARAMS after{};
    const auto query_result = query(after);
    if (query_result == QueryResult::Uncertain) return Admission::Uncertain;
    if (query_result != QueryResult::Ok || after.zcullMode != g::ZCULL_MODE_SEPARATE_BUFFER ||
        after.gfxpPreemptMode != ctx.before.gfxpPreemptMode ||
        after.cilpPreemptMode != ctx.before.cilpPreemptMode ||
        after.pmMode != ctx.before.pmMode || after.smpcMode != ctx.before.smpcMode)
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
