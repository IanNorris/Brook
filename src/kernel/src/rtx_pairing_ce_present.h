#pragma once

#include "nv_ce_present_api.h"

namespace brook {

#if defined(BROOK_RTX_PAIRING_RUNTIME)
namespace nvdisp {
struct PairingCleanRaster {
    uint64_t owner=0, generation=0, scene=0, route=0;
    uint32_t head=0;

    bool operator==(const PairingCleanRaster& other) const {
        return owner==other.owner && generation==other.generation && scene==other.scene &&
               route==other.route && head==other.head;
    }
};
}

struct RtxPairingCeTarget {
    nvdisp::PairingCleanRaster raster{};
    uint64_t channel=0, destination=0;
    uint32_t slot=0, pitch=0, width=0, height=0;

    bool operator==(const RtxPairingCeTarget& other) const {
        return raster==other.raster && channel==other.channel && destination==other.destination &&
               slot==other.slot && pitch==other.pitch &&
               width==other.width && height==other.height;
    }
};

// The controller owns the allocation for this reservation's whole lifetime.
// An uncertain DMA holds both the private raster and destination slot, even
// if the modal has expired. The normal renderer never supplies this backing.
class RtxPairingCePresent {
    enum class State { Idle, Reserved, Inflight, Uncertain };
    State state_=State::Idle;
    RtxPairingCeTarget target_{};
    NvCeJob job_{};
    uint32_t ticket_=0;
    bool opaque_=false;

public:
    static constexpr uint64_t MaxRasterBytes=8*1024*1024;

    bool Prepare(const NvCeJob& full,const RtxPairingCeTarget& target,bool connected,
                 uint64_t kernelRaster=0,uint64_t bytes=0,uint32_t stride=0,NvCeRect rect={}) {
        if(state_!=State::Idle || !connected || !target.raster.owner || !target.raster.generation ||
           !target.raster.scene || !target.raster.route || !target.channel ||
           target.raster.head>=2 || target.slot>=4 || !full.video_src || full.video_block_height ||
           full.readback_phys || full.src || full.n || full.layer_phys || full.layer_stride ||
           full.layer_dst.x0 || full.layer_dst.y0 || full.layer_dst.x1 || full.layer_dst.y1 ||
           full.pairing_opaque || !target.width || !target.height || target.width>8192 ||
           target.height>8192 || full.dst_vram!=target.destination || full.dst_pitch!=target.pitch ||
           full.width!=target.width || full.height!=target.height ||
           target.pitch<uint64_t(target.width)*4 || target.pitch%4) return false;
        NvCeJob candidate=full;
        if(kernelRaster) {
            if((kernelRaster|stride)&3 || !bytes || bytes>MaxRasterBytes || kernelRaster+bytes<kernelRaster ||
               rect.x0<0 || rect.y0<0 || rect.x1<=rect.x0 || rect.y1<=rect.y0 ||
               uint32_t(rect.x1)>target.width || uint32_t(rect.y1)>target.height) return false;
            const uint64_t row=uint64_t(rect.x1-rect.x0)*4;
            const uint64_t extent=uint64_t(rect.y1-rect.y0-1)*stride+row;
            if(stride<row || extent>bytes)return false;
            candidate.layer_phys=kernelRaster;
            candidate.layer_stride=stride;
            candidate.layer_dst=rect;
            candidate.pairing_opaque=true;
        } else if (bytes || stride || rect.x0 || rect.y0 || rect.x1 || rect.y1) return false;
        target_=target;
        job_=candidate;
        opaque_=kernelRaster!=0;
        state_=State::Reserved;
        return true;
    }

    const NvCeJob* ReservedJob() const { return state_==State::Reserved?&job_:nullptr; }

    // A refused preflight has no queued work. A negative kick is uncertain
    // even with no ticket, and retires only on independently confirmed reset.
    bool NoteKick(int result,uint32_t ticket) {
        if(state_!=State::Reserved)return false;
        if(!result && !ticket) { state_=State::Idle; return false; }
        ticket_=ticket;
        if(result!=1 || !ticket) { state_=State::Uncertain; return false; }
        state_=State::Inflight;
        return true;
    }

    // A clean proof is usable only for the exact still-owned target with a
    // completed no-layer job. It is a CE proof, never confirmation of a flip.
    bool Complete(const RtxPairingCeTarget& current,uint32_t ticket,int result,bool connected,
                  nvdisp::PairingCleanRaster& clean) {
        clean={};
        if(state_!=State::Inflight || !ticket || ticket!=ticket_)return false;
        if(result<0 || current.channel!=target_.channel) {
            state_=State::Uncertain;
            return false;
        }
        if(result!=1)return false;
        state_=State::Idle;
        if(!connected || !(current==target_))return false;
        if(!opaque_)clean=target_.raster;
        return true;
    }

    bool Held() const { return state_!=State::Idle; }
    bool ConfirmReset() {
        if(state_!=State::Uncertain)return false;
        state_=State::Idle;
        return true;
    }
};
#endif

} // namespace brook
