#pragma once

#include "../../shared/gpu_output_abi.h"
#include "compositor_present_lease.h"
#include "display_output.h"

namespace brook {
inline constexpr uint32_t NvGlassHeads=2;

struct NvGlassCrop {
    uint64_t offset=0, end=0;
};

// The frame occupies pitch bytes per row; its BO need only contain the
// visible pixels of the last row. The CE reads complete pixels in the crop.
inline bool NvGlassFrameCrop(uint32_t width,uint32_t height,uint32_t pitch,
                             const OutputRect& rect,NvGlassCrop& crop)
{
    if(!BrookGpuNvGlassFrameFits(width,height) || pitch<width*4 ||
       pitch>BROOK_GPU_NV_GLASS_MAX_WIDTH*4 || (pitch&3) ||
       rect.empty() || rect.x<0 || rect.y<0 ||
       rect.right()>width || rect.bottom()>height)return false;
    const uint64_t extent=uint64_t(height-1)*pitch+width*4;
    if(extent>BROOK_GPU_OUTPUT_MAX_BYTES)return false;
    crop.offset=uint64_t(rect.y)*pitch+uint32_t(rect.x)*4;
    crop.end=crop.offset+uint64_t(rect.h-1)*pitch+rect.w*4;
    return crop.end<=extent;
}

inline constexpr uint32_t NvGlassDamageRects=BROOK_GPU_NV_REGIONAL_MAX_RECTS;
// desktop plus more[0..extra): the frame's changed rectangles. Each head copies
// only the bounds of the rectangles that intersect it.
struct NvGlassDamageUpdate {
    uint64_t owner, display, serial, base;
    DamageRect desktop;
    DamageRect more[NvGlassDamageRects-1]{};
    uint32_t extra=0;
};
// Validated wire rectangles (desktop pixels, inside the frame) to an update.
inline bool NvGlassDamageFromRects(const BrookGpuNvRect* rects,uint32_t count,
                                   uint32_t width,uint32_t height,NvGlassDamageUpdate& out)
{
    if(!rects || !count || count>NvGlassDamageRects)return false;
    for(uint32_t i=0;i<count;++i){
        const auto& r=rects[i];
        if(!r.width || !r.height || uint64_t(r.x)+r.width>width || uint64_t(r.y)+r.height>height)return false;
        const DamageRect d{int32_t(r.x),int32_t(r.y),int32_t(r.x+r.width),int32_t(r.y+r.height)};
        if(i)out.more[i-1]=d;else out.desktop=d;
    }
    out.extra=count-1;
    return true;
}

// The caller serializes this with slot selection and CE completion. Repair
// only a writable slot, and publish its age only after scheduling its flip.
struct NvGlassRepairProof {
    uint64_t source=0, revision=0, material=0, route=0;
    uint32_t stride=0;
    bool Matches(const NvGlassRepairProof& other) const {
        return source && revision && material && route && stride && source==other.source &&
            revision==other.revision && material==other.material && route==other.route &&
            stride==other.stride;
    }
};

struct NvGlassDamageFrames {
    static constexpr uint32_t Slots=4;
    uint64_t owner=0, display=0, serial=0, source=0, submittedBase=0;
    uint32_t sourceStride=0;
    struct Slot { bool valid=false; DamageRect missing{}; };
    Slot slots[Slots]{};
    // Information for constructing the next slot. Acceptance says nothing
    // about which slot LOADV has made visible.
    NvGlassRepairProof proof{};

    void Reset() { *this={}; }
    bool SameStream(const NvGlassDamageUpdate& u) const {
        return serial && owner==u.owner && display==u.display;
    }
    bool Accepted(uint64_t renderer,uint64_t layout,uint64_t frame) const {
        return frame && owner==renderer && display==layout && serial==frame;
    }
    bool Continuous(const NvGlassDamageUpdate& u) const {
        return SameStream(u) && serial==u.base;
    }
    bool ContinuesProof(const NvGlassDamageUpdate& u,const NvGlassRepairProof& candidate) const {
        return Continuous(u) && serial<u.serial && proof.Matches(candidate);
    }
    bool Repeats(const NvGlassDamageUpdate& u,uint64_t prime,uint32_t stride) const {
        return SameStream(u) && serial==u.serial && prime && source==prime &&
            sourceStride==stride && submittedBase==u.base;
    }
    static DamageRect Full(const OutputRect& head) { return {0,0,int32_t(head.w),int32_t(head.h)}; }
    static DamageRect Clip(const DamageRect& d,const OutputRect& head) {
        const int32_t x0=d.x0>head.x?d.x0:head.x,y0=d.y0>head.y?d.y0:head.y;
        const int32_t x1=d.x1<head.right()?d.x1:int32_t(head.right());
        const int32_t y1=d.y1<head.bottom()?d.y1:int32_t(head.bottom());
        if(x1<=x0 || y1<=y0)return {};
        return {x0-head.x,y0-head.y,x1-head.x,y1-head.y};
    }
    static DamageRect Bounds(DamageRect a,DamageRect b) {
        if(a.empty())return b;
        if(b.empty())return a;
        return {a.x0<b.x0?a.x0:b.x0,a.y0<b.y0?a.y0:b.y0,
                a.x1>b.x1?a.x1:b.x1,a.y1>b.y1?a.y1:b.y1};
    }
    // The head-local bounds of the rectangles touching this head (empty: unchanged).
    DamageRect Changed(const NvGlassDamageUpdate& u,const OutputRect& head) const {
        if(!Continuous(u) || u.extra>=NvGlassDamageRects)return Full(head);
        DamageRect change=Clip(u.desktop,head);
        for(uint32_t i=0;i<u.extra;++i)change=Bounds(change,Clip(u.more[i],head));
        return change;
    }
    DamageRect Repair(const NvGlassDamageUpdate& u,const OutputRect& head,
                      uint32_t slot,DamageRect change) const {
        if(!Continuous(u) || slot>=Slots || !slots[slot].valid)return Full(head);
        return Bounds(slots[slot].missing,change);
    }
    void Commit(const NvGlassDamageUpdate& u,int32_t slot,DamageRect change,
                NvGlassRepairProof next={},uint64_t prime=0,uint32_t stride=0) {
        if(!Continuous(u))Reset();
        owner=u.owner;
        display=u.display;
        serial=u.serial;
        source=prime;
        sourceStride=stride;
        submittedBase=u.base;
        proof=next;
        for(auto& entry:slots)if(entry.valid)entry.missing=Bounds(entry.missing,change);
        if(slot>=0 && uint32_t(slot)<Slots)slots[slot]={true,{}};
    }
};

// A regional frame is the renderer's baseline only after every required
// head accepted that serial and still holds its display lease.
inline bool NvGlassRegionalFrameComplete(uint32_t expected,uint32_t accepted,uint32_t active){
    return expected && ((accepted & active) & expected)==expected;
}

// Protected by the scanout mapping lock. A transiently busy output retains
// its own lease until it presents again or expires. Other heads can progress.
struct NvGlassLeases {
    CompositorPresentLease heads[NvGlassHeads]{};
    uint64_t presentedAt[NvGlassHeads]{};
    uint64_t layout=0;

    bool Presented(uint32_t head,uint64_t owner,uint64_t now) {
        if(!heads[head].Acquire(owner,now,COMPOSITOR_PRESENT_LEASE_MS))return false;
        presentedAt[head]=now;
        return true;
    }
    bool KeepOnRetry(uint32_t head,uint64_t owner,uint64_t now) {
        const uint64_t last=presentedAt[head];
        if(now<last || now-last>=COMPOSITOR_PRESENT_LEASE_STALL_MS)return false;
        uint64_t keep=COMPOSITOR_PRESENT_LEASE_STALL_MS-(now-last);
        if(keep>COMPOSITOR_PRESENT_LEASE_MS)keep=COMPOSITOR_PRESENT_LEASE_MS;
        if(now>~uint64_t{0}-keep || heads[head].deadline>=now+keep)return false;
        return heads[head].Renew(owner,now,keep);
    }

    uint32_t ActiveMask(uint64_t generation,uint64_t now,uint64_t owner=0) const {
        uint32_t mask=0;
        if(layout==generation)
            for(uint32_t i=0;i<NvGlassHeads;++i)
                if(heads[i].Active(now) && (!owner || heads[i].owner==owner))mask|=1u<<i;
        return mask;
    }
    bool Reset(uint64_t generation) {
        if(layout==generation)return false;
        layout=generation;
        bool changed=false;
        for(auto& head:heads)changed|=head.Clear();
        return changed;
    }
    bool Expire(uint64_t now) {
        bool changed=false;
        for(auto& head:heads)changed|=head.Expire(now);
        return changed;
    }
    bool Release(uint64_t owner) {
        bool changed=false;
        for(auto& head:heads)changed|=head.Release(owner);
        return changed;
    }
};
}
